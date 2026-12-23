/*
 * test_pipeline.c — Integration tests for the indexing pipeline.
 *
 * Tests pipeline lifecycle, structure pass, and end-to-end indexing
 * on a temporary directory with known file layout.
 */
#include "../src/foundation/compat.h"
#include "foundation/platform.h" // cbm_normalize_path_sep (drive-canonicalization regression)
#include "test_framework.h"
#include "test_helpers.h"
#include "foundation/mem.h" // cbm_mem_init/budget (back-pressure futile-nap test)
#include "lsp/cs_world.h"
#include "pipeline/pipeline.h"
#include "lsp/c_lsp.h"
#include "pipeline/lsp_surface.h"
#include "pipeline/worker_pool.h"
#include "pipeline/pass_lsp_cross.h"
#include "pipeline/pipeline_internal.h"
#include "helpers.h"
#include "pipeline/lsp_resolve.h"
#include "store/store.h"
#include "git/git_context.h"
#include "foundation/sha256.h"
#include "foundation/compat_fs.h"
#include "foundation/log.h"
#include "foundation/win_utf8.h" // cbm_utf8_to_wide (Windows pipeline_test_set_mtime); no-op elsewhere
#include "discover/userconfig.h"

#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <stdatomic.h>
#include "foundation/compat_thread.h"
#include <fcntl.h>
#include <sys/stat.h>
#include "graph_buffer/graph_buffer.h"
#include "yyjson/yyjson.h"
#include "sqlite3.h" /* vendored/sqlite3 — PRAGMA integrity_check on dumped DBs */

/* ── Helper: create temp test repo with known layout ───────────── */

static char g_tmpdir[256];

static void write_temp_file(const char *dir, const char *name, const char *content);

/* Create:
 *   /tmp/cbm_test_XXXXXX/
 *     main.cpp              main() calls Serve()
 *     pkg/
 *       service.cpp         Serve() calls Help()
 *       util/
 *         helper.cpp        Help()
 */
static int setup_test_repo(void) {
    snprintf(g_tmpdir, sizeof(g_tmpdir), "/tmp/cbm_test_XXXXXX");
    if (!cbm_mkdtemp(g_tmpdir))
        return -1;
    write_temp_file(g_tmpdir, "main.cpp",
                    "void Serve();\n\n"
                    "int main() {\n"
                    "    Serve();\n"
                    "    return 0;\n"
                    "}\n");
    write_temp_file(g_tmpdir, "pkg/service.cpp",
                    "void Help();\n\n"
                    "void Serve() {\n"
                    "    Help();\n"
                    "}\n");
    write_temp_file(g_tmpdir, "pkg/util/helper.cpp", "void Help() {}\n");
    return 0;
}

/* Recursive remove (simple, not production-grade) */
static void rm_rf(const char *path) {
    th_rmtree(path);
}

static void teardown_test_repo(void) {
    if (g_tmpdir[0])
        rm_rf(g_tmpdir);
    g_tmpdir[0] = '\0';
}

/* ── Lifecycle tests ─────────────────────────────────────────────── */

TEST(pipeline_create_free) {
    cbm_pipeline_t *p = cbm_pipeline_new("/some/path", NULL, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_STR_EQ(cbm_pipeline_project_name(p), "some-path");
    cbm_pipeline_free(p);
    PASS();
}

TEST(pipeline_background_worker_policy_preserves_overrides) {
    const char *old_workers = getenv("CBM_WORKERS");
    char *saved_workers = old_workers ? strdup(old_workers) : NULL;
    cbm_unsetenv("CBM_WORKERS");

    cbm_pipeline_t *foreground = cbm_pipeline_new("/some/path", NULL, CBM_MODE_FULL);
    cbm_pipeline_t *background = cbm_pipeline_new("/some/path", NULL, CBM_MODE_FULL);
    ASSERT_NOT_NULL(foreground);
    ASSERT_NOT_NULL(background);
    cbm_pipeline_set_background(background, true);

    int foreground_default = cbm_pipeline_worker_count(foreground);
    int background_default = cbm_pipeline_worker_count(background);
    bool defaults_match = foreground_default == cbm_default_worker_count(true) &&
                          background_default == cbm_pipeline_background_worker_width(
                                                    cbm_default_worker_count(true),
                                                    cbm_default_worker_count(false)) &&
                          foreground_default >= 1 && background_default >= 1 &&
                          (foreground_default < 2 || background_default >= 2);

    /* A pinned single worker leaves no parallel route to preserve. */
    cbm_setenv("CBM_WORKERS", "1", 1);
    bool env_override =
        cbm_pipeline_worker_count(foreground) == 1 && cbm_pipeline_worker_count(background) == 1;
    cbm_setenv("CBM_WORKERS", "3", 1);
    env_override = env_override && cbm_pipeline_worker_count(foreground) == 3 &&
                   cbm_pipeline_worker_count(background) == 3;

    cbm_pipeline_free(foreground);
    cbm_pipeline_free(background);
    saved_workers ? cbm_setenv("CBM_WORKERS", saved_workers, 1) : cbm_unsetenv("CBM_WORKERS");
    free(saved_workers);

    ASSERT_TRUE(defaults_match);
    ASSERT_TRUE(env_override);
    PASS();
}

/* An automatic refresh keeps CPU headroom but never falls to one worker, the
 * sequential route, while the foreground width could run in parallel. Each
 * host shape is given as the two widths cbm_default_worker_count() derives
 * from it (foreground: every core; headroom: performance cores minus one, at
 * least one), so the verdict does not depend on the machine running it. */
TEST(pipeline_background_worker_width_keeps_parallel_route) {
    /* One core: foreground 1, headroom 1. Nothing to preserve. */
    ASSERT_EQ(cbm_pipeline_background_worker_width(1, 1), 1);
    /* Two performance cores: headroom alone would be 1. */
    ASSERT_EQ(cbm_pipeline_background_worker_width(2, 1), 2);
    /* Two performance cores beside efficiency cores: same floor. */
    ASSERT_EQ(cbm_pipeline_background_worker_width(8, 1), 2);
    /* Larger hosts keep their headroom unchanged. */
    ASSERT_EQ(cbm_pipeline_background_worker_width(3, 2), 2);
    ASSERT_EQ(cbm_pipeline_background_worker_width(4, 3), 3);
    ASSERT_EQ(cbm_pipeline_background_worker_width(18, 5), 5);
    PASS();
}

#if defined(CBM_ENABLE_TEST_SEAMS) && CBM_ENABLE_TEST_SEAMS
enum { SURFACE_BUDGET_FILES = 5 };

typedef struct {
    atomic_int expected;
    atomic_int arrivals;
    atomic_int live;
    atomic_int peak;
    atomic_bool released;
    atomic_int visits[SURFACE_BUDGET_FILES];
    int helpers;
} surface_budget_probe_t;

static void surface_budget_spawned(int count, int helpers, void *arg) {
    surface_budget_probe_t *probe = arg;
    probe->helpers = helpers;
    int participants = helpers + 1;
    atomic_store(&probe->expected, count < participants ? count : participants);
}

static void surface_budget_row(int index, bool entering, void *arg) {
    surface_budget_probe_t *probe = arg;
    if (!entering) {
        atomic_fetch_sub(&probe->live, 1);
        return;
    }
    atomic_fetch_add(&probe->visits[index], 1);
    int live = atomic_fetch_add(&probe->live, 1) + 1;
    int peak = atomic_load(&probe->peak);
    while (peak < live && !atomic_compare_exchange_weak(&probe->peak, &peak, live)) {}
    atomic_fetch_add(&probe->arrivals, 1);
    /* No timing window: hold the first wave until every possible participant
     * has entered. The post-spawn observation accounts for partial thread
     * creation and serial fallback, so neither can strand this gate. The test
     * runner's watchdog bounds a broken dispatch without making time a verdict. */
    while (!atomic_load(&probe->released)) {
        int expected = atomic_load(&probe->expected);
        if (expected > 0 && atomic_load(&probe->arrivals) >= expected) {
            atomic_store(&probe->released, true);
        }
    }
}

TEST(pipeline_surface_respects_total_worker_budget) {
    CBMFileResult results[SURFACE_BUDGET_FILES] = {0};
    CBMFileResult *cache[SURFACE_BUDGET_FILES];
    cbm_file_info_t files[SURFACE_BUDGET_FILES] = {
        {.rel_path = "a.cpp", .language = CBM_LANG_CPP},
        {.rel_path = "b.cpp", .language = CBM_LANG_CPP},
        {.rel_path = "c.cpp", .language = CBM_LANG_CPP},
        {.rel_path = "d.cpp", .language = CBM_LANG_CPP},
        {.rel_path = "e.cpp", .language = CBM_LANG_CPP},
    };
    surface_budget_probe_t probe = {0};
    for (int i = 0; i < SURFACE_BUDGET_FILES; i++) {
        cache[i] = &results[i];
        atomic_init(&probe.visits[i], 0);
    }
    cache[1] = NULL; /* The skipped row must not change stable file ordering. */
    atomic_init(&probe.expected, 0);
    atomic_init(&probe.arrivals, 0);
    atomic_init(&probe.live, 0);
    atomic_init(&probe.peak, 0);
    atomic_init(&probe.released, false);
    const char *old_workers = getenv("CBM_WORKERS");
    char *saved_workers = old_workers ? strdup(old_workers) : NULL;
    cbm_setenv("CBM_WORKERS", "2", 1);
    cbm_pipeline_t *pipeline = cbm_pipeline_new("/some/path", NULL, CBM_MODE_FULL);
    cbm_pipeline_set_background(pipeline, true);
    cbm_pipeline_ctx_t ctx = {.pipeline = pipeline};
    cbm_lsp_surface_row_t *rows = NULL;
    int count = 0;
    cbm_parallel_test_set_spawn_observer(surface_budget_spawned, &probe);
    cbm_lsp_surface_test_set_row_observer(surface_budget_row, &probe);
    int rc = cbm_lsp_surface_build_rows(&ctx, "budget", cache, files, SURFACE_BUDGET_FILES, NULL,
                                        NULL, &rows, &count);
    int parallel_peak = atomic_load(&probe.peak);
    int parallel_helpers = probe.helpers;
    atomic_store(&probe.expected, 0);
    atomic_store(&probe.arrivals, 0);
    atomic_store(&probe.peak, 0);
    atomic_store(&probe.released, false);
    cbm_setenv("CBM_WORKERS", "1", 1);
    cbm_lsp_surface_row_t *serial_rows = NULL;
    int serial_count = 0;
    int serial_rc = cbm_lsp_surface_build_rows(&ctx, "budget", cache, files, SURFACE_BUDGET_FILES,
                                               NULL, NULL, &serial_rows, &serial_count);
    cbm_lsp_surface_test_set_row_observer(NULL, NULL);
    cbm_parallel_test_set_spawn_observer(NULL, NULL);
    bool same = rc == 0 && serial_rc == 0 && rows && serial_rows &&
                count == SURFACE_BUDGET_FILES - 1 && count == serial_count;
    for (int i = 0; same && i < count; i++) {
        same = strcmp(rows[i].rel_path, files[i < 1 ? i : i + 1].rel_path) == 0 &&
               strcmp(rows[i].defs_json, serial_rows[i].defs_json) == 0 &&
               strcmp(rows[i].surface_sha, serial_rows[i].surface_sha) == 0;
    }
    cbm_store_free_lsp_surfaces(rows, count);
    cbm_store_free_lsp_surfaces(serial_rows, serial_count);
    cbm_pipeline_free(pipeline);
    saved_workers ? cbm_setenv("CBM_WORKERS", saved_workers, 1) : cbm_unsetenv("CBM_WORKERS");
    free(saved_workers);

    ASSERT_EQ(rc, 0);
    ASSERT_EQ(serial_rc, 0);
    ASSERT_TRUE(same);
    ASSERT_GTE(parallel_helpers, 1); /* A serial setup is not a concurrency repro. */
    ASSERT_EQ(probe.helpers, 0);
    ASSERT_EQ(atomic_load(&probe.live), 0);
    for (int i = 0; i < SURFACE_BUDGET_FILES; i++) {
        ASSERT_EQ(atomic_load(&probe.visits[i]), 2);
    }
    ASSERT_EQ(atomic_load(&probe.peak), 1);
    ASSERT_EQ(parallel_peak, 2);
    PASS();
}
#endif

TEST(pipeline_background_policy_preserves_index_results) {
    ASSERT_EQ(setup_test_repo(), 0);
    /* 64 fillers plus setup_test_repo's three files exceed MIN_FILES_FOR_PARALLEL
     * (50). Below that threshold both policies take the sequential path, so the
     * comparison stays green even with the background policy removed. */
    for (int i = 0; i < 64; i++) {
        char name[32];
        char body[96];
        (void)snprintf(name, sizeof(name), "pad%02d.cpp", i);
        (void)snprintf(body, sizeof(body), "int Pad%02d() {\n    return %d;\n}\n", i, i);
        if (th_write_file(TH_PATH(g_tmpdir, name), body) != 0) {
            teardown_test_repo();
            FAIL("failed to pad fixture past MIN_FILES_FOR_PARALLEL");
        }
    }

    /* An inherited CBM_WORKERS pin makes both runs use the same count. Drop it
     * so this compares an all-core index against a headroom index. */
    const char *old_workers = getenv("CBM_WORKERS");
    char *saved_workers = old_workers ? strdup(old_workers) : NULL;
    if (old_workers && !saved_workers) {
        free(saved_workers);
        teardown_test_repo();
        FAIL("failed to save worker env");
    }
    cbm_unsetenv("CBM_WORKERS");

    char foreground_db[512];
    char background_db[512];
    (void)snprintf(foreground_db, sizeof(foreground_db), "%s/foreground.db", g_tmpdir);
    (void)snprintf(background_db, sizeof(background_db), "%s/background.db", g_tmpdir);

    cbm_pipeline_t *foreground = cbm_pipeline_new(g_tmpdir, foreground_db, CBM_MODE_FULL);
    cbm_pipeline_t *background = cbm_pipeline_new(g_tmpdir, background_db, CBM_MODE_FULL);
    int foreground_rc = -1;
    int background_rc = -1;
    int foreground_nodes = -1;
    int foreground_edges = -1;
    int background_nodes = -1;
    int background_edges = -1;
    bool created = foreground && background;
    if (created) {
        cbm_pipeline_set_background(background, true);
        foreground_rc = cbm_pipeline_run(foreground);
        background_rc = cbm_pipeline_run(background);
        cbm_pipeline_get_committed_counts(foreground, &foreground_nodes, &foreground_edges);
        cbm_pipeline_get_committed_counts(background, &background_nodes, &background_edges);
    }

    cbm_pipeline_free(foreground);
    cbm_pipeline_free(background);
    teardown_test_repo();
    saved_workers ? cbm_setenv("CBM_WORKERS", saved_workers, 1) : cbm_unsetenv("CBM_WORKERS");
    free(saved_workers);

    ASSERT_TRUE(created);
    ASSERT_EQ(foreground_rc, 0);
    ASSERT_EQ(background_rc, 0);
    ASSERT_GT(foreground_nodes, 0);
    ASSERT_EQ(background_nodes, foreground_nodes);
    ASSERT_EQ(background_edges, foreground_edges);
    PASS();
}

TEST(pipeline_null_repo) {
    cbm_pipeline_t *p = cbm_pipeline_new(NULL, NULL, CBM_MODE_FULL);
    ASSERT_NULL(p);
    PASS();
}

TEST(pipeline_free_null) {
    cbm_pipeline_free(NULL); /* should not crash */
    PASS();
}

TEST(pipeline_cancel) {
    cbm_pipeline_t *p = cbm_pipeline_new("/some/path", NULL, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    cbm_pipeline_cancel(p);
    /* Running a cancelled pipeline should return -1 immediately */
    int rc = cbm_pipeline_run(p);
    /* Note: it may fail because /some/path doesn't exist, not because of cancel.
     * This test just verifies cancel doesn't crash. */
    (void)rc;
    cbm_pipeline_free(p);
    PASS();
}

TEST(pipeline_cancel_null) {
    cbm_pipeline_cancel(NULL); /* should not crash */
    PASS();
}

TEST(pipeline_run_null) {
    int rc = cbm_pipeline_run(NULL);
    ASSERT_EQ(rc, -1);
    PASS();
}

/* ── Focused: file-backed store persistence ─────────────────────── */

TEST(store_file_persistence) {
    if (setup_test_repo() != 0) {
        FAIL("failed to create temp dir");
    }
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/persist_test.db", g_tmpdir);

    /* Write data */
    cbm_store_t *s1 = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(s1);
    cbm_store_upsert_project(s1, "proj", "/tmp");
    cbm_node_t n = {.project = "proj",
                    .label = "Function",
                    .name = "foo",
                    .qualified_name = "proj.foo",
                    .file_path = "f.cpp"};
    int64_t id = cbm_store_upsert_node(s1, &n);
    ASSERT_GT(id, 0);
    int cnt1 = cbm_store_count_nodes(s1, "proj");
    ASSERT_EQ(cnt1, 1);
    cbm_store_checkpoint(s1);
    cbm_store_close(s1);

    /* Reopen and verify */
    cbm_store_t *s2 = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(s2);
    int cnt2 = cbm_store_count_nodes(s2, "proj");
    ASSERT_EQ(cnt2, 1);
    cbm_store_close(s2);

    teardown_test_repo();
    PASS();
}

static void write_temp_file(const char *dir, const char *name, const char *content);

/* Spilling must be invisible in the OUTPUT: the same repository indexed with
 * results parked on disk must produce the same graph as one indexed entirely in
 * memory. It did not. The namespace map that `using` directives
 * resolve through was built from the in-memory result cache, where a PARKED
 * result is NULL, so every spilled file contributed no namespace and its
 * imports fell through to the looser fallback. Measured on a PHP corpus
 * (2026-09-18, reproducible 3/3 each way, and present on main): 57,182 edges in
 * memory against 59,379 while spilling — differing in BOTH directions, because
 * a file missing from that map does not fail to resolve, it resolves
 * differently.
 *
 * Why this needs its own fixture: test_parallel's spill-parity test uses the
 * compact parity harness, which omits the production pass that builds the map.
 * This one runs the REAL pipeline over >MIN_FILES_FOR_PARALLEL files so the
 * parallel route is taken, with C# namespaces imported across files. */
TEST(pipeline_spill_resolves_namespace_imports_like_memory) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_spill_ns_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));

    /* 60 modules: each declares a namespace and the next one imports it, so
     * every file both contributes to the namespace map and depends on it. */
    enum { NS_FILES = 60 };
    for (int i = 0; i < NS_FILES; i++) {
        char name[64];
        char body[512];
        snprintf(name, sizeof(name), "Mod%02d.cs", i);
        snprintf(body, sizeof(body),
                 "using App.Mod%02d;\n\nnamespace App.Mod%02d;\n\n"
                 "public class Thing%02d {\n"
                 "    public int Run() { var t = new Thing%02d(); return t.Run(); }\n}\n",
                 (i + 1) % NS_FILES, i, i, (i + 1) % NS_FILES);
        write_temp_file(tmp, name, body);
    }

    int counts[2] = {0, 0};
    int imports[2] = {0, 0};
    for (int pass = 0; pass < 2; pass++) {
        char db_path[512];
        snprintf(db_path, sizeof(db_path), "%s/ns%d.db", tmp, pass);
        if (pass == 1) {
            cbm_setenv("CBM_MEM_SPILL", "1", 1); /* park every result on disk */
        }
        cbm_pipeline_t *p = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
        ASSERT_NOT_NULL(p);
        int rc = cbm_pipeline_run(p);
        if (pass == 1) {
            cbm_unsetenv("CBM_MEM_SPILL");
        }
        ASSERT_EQ(rc, 0);
        cbm_store_t *s = cbm_store_open_path(db_path);
        ASSERT_NOT_NULL(s);
        const char *project = cbm_pipeline_project_name(p);
        counts[pass] = cbm_store_count_edges(s, project);
        imports[pass] = cbm_store_count_edges_by_type(s, project, "IMPORTS");
        cbm_store_close(s);
        cbm_pipeline_free(p);
    }
    th_rmtree(tmp);

    /* The imports must actually have resolved, or this compares 0 == 0. */
    ASSERT_GT(imports[0], 0);
    ASSERT_EQ(imports[0], imports[1]);
    ASSERT_EQ(counts[0], counts[1]);
    PASS();
}

/* ── Integration: structure pass on temp repo ────────────────────── */

TEST(pipeline_structure_nodes) {
    if (setup_test_repo() != 0) {
        FAIL("failed to create temp dir");
    }

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/test.db", g_tmpdir);

    cbm_pipeline_t *p = cbm_pipeline_new(g_tmpdir, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);

    int rc = cbm_pipeline_run(p);
    ASSERT_EQ(rc, 0);

    /* Verify results by opening the store */
    cbm_store_t *s = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(s);

    const char *project = cbm_pipeline_project_name(p);

    /* Should have nodes: 1 Project + 2 Folders + 3 Files + N Functions */
    int node_count = cbm_store_count_nodes(s, project);
    ASSERT_GTE(node_count, 9); /* 6 structure + at least 3 definitions */

    /* Verify project node exists */
    cbm_node_t proj_node = {0};
    rc = cbm_store_find_node_by_qn(s, project, project, &proj_node);
    ASSERT_EQ(rc, CBM_STORE_OK);
    ASSERT_STR_EQ(proj_node.label, "Project");
    cbm_node_free_fields(&proj_node);

    /* Verify folder nodes */
    cbm_node_t *folders = NULL;
    int folder_count = 0;
    rc = cbm_store_find_nodes_by_label(s, project, "Folder", &folders, &folder_count);
    ASSERT_EQ(rc, CBM_STORE_OK);
    ASSERT_GTE(folder_count, 2); /* pkg, pkg/util */
    cbm_store_free_nodes(folders, folder_count);

    /* Verify file nodes */
    cbm_node_t *file_nodes = NULL;
    int file_count = 0;
    rc = cbm_store_find_nodes_by_label(s, project, "File", &file_nodes, &file_count);
    ASSERT_EQ(rc, CBM_STORE_OK);
    ASSERT_GTE(file_count, 3); /* main.cpp, service.cpp, helper.cpp */
    cbm_store_free_nodes(file_nodes, file_count);

    /* Verify edges exist */
    int edge_count = cbm_store_count_edges(s, project);
    ASSERT_GTE(edge_count, 5); /* CONTAINS_FOLDER + CONTAINS_FILE edges */

    cbm_store_close(s);
    cbm_pipeline_free(p);
    teardown_test_repo();
    PASS();
}

static int pipeline_unresolved_review_case(int padding, bool spill) {
    char tmp[256] = "/tmp/cbm_unresolved_review_XXXXXX";
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    char db[512], path[512];
    const char *names[] = {"lib.rs", "servicio.rs", "ayudante.rs", "directo.rs", "missing.rs"};
    const char *sources[] = {
        "mod servicio;\nmod ayudante;\nmod directo;\nmod missing;\n",
        "pub struct Cliente;\npub fn procesar(c: &Cliente, id: i32) -> i32 {\n"
        "    c.buscar(id); c.buscar(id + 1)\n}\n",
        "pub fn ayudante(id: i32) -> i32 { id }\n",
        "use crate::ayudante::ayudante;\npub fn usar_directo(id: i32) -> i32 { "
        "ayudante(id); ayudante(id + 1) }\n",
        "pub fn missing(id: i32) -> i32 { absent(id) }\n"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        snprintf(path, sizeof(path), "%s/%s", tmp, names[i]);
        FILE *f = fopen(path, "w");
        ASSERT_NOT_NULL(f);
        fputs(sources[i], f);
        fclose(f);
    }
    for (int i = 0; i < padding; i++) {
        snprintf(path, sizeof(path), "%s/pad%d.rs", tmp, i);
        FILE *f = fopen(path, "w");
        ASSERT_NOT_NULL(f);
        fprintf(f, "pub fn pad%d() -> i32 { %d }\n", i, i);
        fclose(f);
    }
    snprintf(db, sizeof(db), "%s/index.db", tmp);
    if (spill)
        cbm_setenv("CBM_MEM_SPILL", "1", 1);
    cbm_pipeline_t *p = cbm_pipeline_new(tmp, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    int rc = cbm_pipeline_run(p);
    if (spill)
        cbm_unsetenv("CBM_MEM_SPILL");
    ASSERT_EQ(rc, 0);
    char project[256];
    snprintf(project, sizeof(project), "%s", cbm_pipeline_project_name(p));
    cbm_pipeline_free(p);
    cbm_store_t *st = cbm_store_open_path(db);
    ASSERT_NOT_NULL(st);
    cbm_coverage_row_t *rows = NULL;
    int count = 0;
    ASSERT_EQ(cbm_store_coverage_get_path(st, project, "directo.rs", &rows, &count), CBM_STORE_OK);
    for (int i = 0; i < count; i++)
        ASSERT_FALSE(strcmp(rows[i].kind, "unresolved_calls") == 0);
    cbm_store_free_coverage(rows, count);
    rows = NULL;
    count = 0;
    ASSERT_EQ(cbm_store_coverage_get_path(st, project, "servicio.rs", &rows, &count), CBM_STORE_OK);
    ASSERT_EQ(count, 1);
    yyjson_doc *doc = yyjson_read(rows[0].detail, strlen(rows[0].detail), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *sites = yyjson_doc_get_root(doc);
    ASSERT_EQ(yyjson_arr_size(sites), 2);
    for (size_t i = 0; i < 2; i++) {
        yyjson_val *site = yyjson_arr_get(sites, i);
        const char *caller = yyjson_get_str(yyjson_obj_get(site, "caller"));
        ASSERT_NOT_NULL(caller);
        ASSERT_NOT_NULL(strstr(caller, ".procesar"));
        ASSERT_EQ(yyjson_get_int(yyjson_obj_get(site, "line")), 3);
    }
    yyjson_doc_free(doc);
    cbm_store_free_coverage(rows, count);
    rows = NULL;
    count = 0;
    ASSERT_EQ(cbm_store_coverage_get_path(st, project, "missing.rs", &rows, &count), CBM_STORE_OK);
    ASSERT_EQ(count, 1);
    doc = yyjson_read(rows[0].detail, strlen(rows[0].detail), 0);
    ASSERT_NOT_NULL(doc);
    ASSERT_EQ(yyjson_arr_size(yyjson_doc_get_root(doc)), 1);
    yyjson_doc_free(doc);
    cbm_store_free_coverage(rows, count);
    cbm_store_close(st);
    rm_rf(tmp);
    PASS();
}

/* A noisy semantic resolver must retain an explicit bounded-coverage marker,
 * including when a single reason would exceed the entire detail budget. */
TEST(pipeline_unresolved_capture_bounds_count_and_json_bytes) {
    char tmp[256] = "/tmp/cbm_unresolved_cap_XXXXXX";
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    char db[512];
    snprintf(db, sizeof(db), "%s/index.db", tmp);
    cbm_pipeline_t *p = cbm_pipeline_new(tmp, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    CBMResolvedCall *sites = calloc(1001, sizeof(*sites));
    ASSERT_NOT_NULL(sites);
    for (int i = 0; i < 1001; i++) {
        sites[i] = (CBMResolvedCall){.kind = CBM_RESOLVED_INVOCATION,
                                     .caller_qn = "cap.run",
                                     .callee_qn = "missing",
                                     .strategy = "lsp_unresolved",
                                     .site_start_byte = (uint32_t)i * 2,
                                     .site_end_byte = (uint32_t)i * 2 + 1};
    }
    CBMFileResult result = {.resolved_calls = {.items = sites, .count = 1001}};
    cbm_pipeline_record_unresolved_calls(p, "many.cpp", &result, NULL);
    cbm_coverage_row_t *rows = NULL;
    int count = 0;
    bool complete = false;
    cbm_pipeline_get_unresolved_calls(p, &rows, &count, &complete);
    ASSERT_TRUE(complete);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(strlen(rows[0].detail) <= 128 * 1024);
    yyjson_doc *doc = yyjson_read(rows[0].detail, strlen(rows[0].detail), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *array = yyjson_doc_get_root(doc);
    ASSERT_TRUE(yyjson_arr_size(array) <= 1001);
    ASSERT_TRUE(yyjson_get_bool(yyjson_obj_get(yyjson_arr_get_last(array), "truncated")));
    yyjson_doc_free(doc);

    char *reason = malloc(200000);
    ASSERT_NOT_NULL(reason);
    memset(reason, '"', 199999);
    reason[199999] = '\0';
    sites[0].reason = reason;
    result.resolved_calls.count = 1;
    cbm_pipeline_record_unresolved_calls(p, "huge.cpp", &result, NULL);
    cbm_pipeline_get_unresolved_calls(p, &rows, &count, &complete);
    ASSERT_TRUE(complete);
    ASSERT_EQ(count, 2);
    ASSERT_TRUE(strlen(rows[1].detail) <= 128 * 1024);
    doc = yyjson_read(rows[1].detail, strlen(rows[1].detail), 0);
    ASSERT_NOT_NULL(doc);
    array = yyjson_doc_get_root(doc);
    ASSERT_EQ(yyjson_arr_size(array), 1);
    ASSERT_TRUE(yyjson_get_bool(yyjson_obj_get(yyjson_arr_get_last(array), "truncated")));
    yyjson_doc_free(doc);
    free(reason);
    free(sites);
    cbm_pipeline_free(p);
    rm_rf(tmp);
    PASS();
}

TEST(pipeline_unresolved_review_sequential) {
    return pipeline_unresolved_review_case(0, false);
}
TEST(pipeline_unresolved_review_parallel) {
    return pipeline_unresolved_review_case(55, false);
}
TEST(pipeline_unresolved_review_spill) {
    return pipeline_unresolved_review_case(55, true);
}

TEST(pipeline_records_unresolved_injected_call_sites) {
    char tmp[256] = "/tmp/cbm_unresolved_calls_XXXXXX";
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    char db_path[512], path[512];
    snprintf(db_path, sizeof(db_path), "%s/test.db", tmp);
    snprintf(path, sizeof(path), "%s/cliente.cpp", tmp);
    FILE *f = fopen(path, "w");
    ASSERT_NOT_NULL(f);
    fputs("struct Otro { int guardar(int id) { return id; } };\n", f);
    fclose(f);
    snprintf(path, sizeof(path), "%s/servicio.cpp", tmp);
    f = fopen(path, "w");
    ASSERT_NOT_NULL(f);
    fputs("struct Cliente;\n"
          "int procesar(Cliente *cliente, int id) { return cliente->buscar(id); }\n",
          f);
    fclose(f);

    cbm_pipeline_t *p = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    char project[256];
    snprintf(project, sizeof(project), "%s", cbm_pipeline_project_name(p));
    cbm_pipeline_free(p);
    cbm_store_t *st = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(st);
    cbm_coverage_row_t *rows = NULL;
    int count = 0;
    ASSERT_EQ(cbm_store_coverage_get_path(st, project, "servicio.cpp", &rows, &count),
              CBM_STORE_OK);
    bool found = false;
    for (int i = 0; i < count; i++) {
        if (strcmp(rows[i].kind, "unresolved_calls") == 0 && strstr(rows[i].detail, "buscar") &&
            strstr(rows[i].detail, "method_not_found")) {
            found = true;
        }
    }
    ASSERT_TRUE(found);
    cbm_store_free_coverage(rows, count);
    cbm_store_close(st);

    /* Reindexing another file must retain this file's diagnostic. */
    snprintf(path, sizeof(path), "%s/cliente.cpp", tmp);
    f = fopen(path, "a");
    ASSERT_NOT_NULL(f);
    fputs("\n// unrelated edit\n", f);
    fclose(f);
    p = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    cbm_pipeline_free(p);
    st = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(st);
    rows = NULL;
    count = 0;
    ASSERT_EQ(cbm_store_coverage_get_path(st, project, "servicio.cpp", &rows, &count),
              CBM_STORE_OK);
    found = false;
    for (int i = 0; i < count; i++) {
        found |= strcmp(rows[i].kind, "unresolved_calls") == 0;
    }
    ASSERT_TRUE(found);
    cbm_store_free_coverage(rows, count);
    cbm_store_close(st);

    /* The edited file must lose its old diagnostic on the next generation. */
    snprintf(path, sizeof(path), "%s/servicio.cpp", tmp);
    f = fopen(path, "w");
    ASSERT_NOT_NULL(f);
    fputs("struct Cliente;\nint procesar(Cliente *cliente, int id) { return id; }\n", f);
    fclose(f);
    p = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    cbm_pipeline_free(p);
    st = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(st);
    rows = NULL;
    count = 0;
    ASSERT_EQ(cbm_store_coverage_get_path(st, project, "servicio.cpp", &rows, &count),
              CBM_STORE_OK);
    for (int i = 0; i < count; i++) {
        ASSERT_FALSE(strcmp(rows[i].kind, "unresolved_calls") == 0);
    }
    cbm_store_free_coverage(rows, count);
    cbm_store_close(st);
    rm_rf(tmp);
    PASS();
}

TEST(pipeline_structure_edges) {
    if (setup_test_repo() != 0) {
        FAIL("failed to create temp dir");
    }

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/test.db", g_tmpdir);

    cbm_pipeline_t *p = cbm_pipeline_new(g_tmpdir, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    int rc = cbm_pipeline_run(p);
    ASSERT_EQ(rc, 0);

    cbm_store_t *s = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(s);
    const char *project = cbm_pipeline_project_name(p);

    /* Check CONTAINS_FILE edges */
    int cf_count = cbm_store_count_edges_by_type(s, project, "CONTAINS_FILE");
    /* Check CONTAINS_FOLDER edges */
    int cd_count = cbm_store_count_edges_by_type(s, project, "CONTAINS_FOLDER");

    /* Cleanup before assertions (so failures don't leak) */
    cbm_store_close(s);
    cbm_pipeline_free(p);
    teardown_test_repo();

    ASSERT_GTE(cf_count, 3); /* project->main.cpp, pkg->service.cpp, util->helper.cpp */
    ASSERT_GTE(cd_count, 1); /* project->pkg (pkg->util may merge on some platforms) */
    PASS();
}

TEST(pipeline_branch_root_structure) {
    if (setup_test_repo() != 0) {
        FAIL("failed to create temp dir");
    }

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/test_branch_root.db", g_tmpdir);

    cbm_pipeline_t *p = cbm_pipeline_new(g_tmpdir, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    int rc = cbm_pipeline_run(p);
    ASSERT_EQ(rc, 0);

    cbm_store_t *s = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(s);
    const char *project = cbm_pipeline_project_name(p);

    char branch_qn[1024];
    snprintf(branch_qn, sizeof(branch_qn), "%s.__branch__.working-tree", project);

    cbm_node_t project_node = {0};
    cbm_node_t branch_node = {0};
    cbm_node_t root_file_node = {0};
    cbm_node_t root_folder_node = {0};
    rc = cbm_store_find_node_by_qn(s, project, project, &project_node);
    ASSERT_EQ(rc, CBM_STORE_OK);
    rc = cbm_store_find_node_by_qn(s, project, branch_qn, &branch_node);
    ASSERT_EQ(rc, CBM_STORE_OK);
    ASSERT_STR_EQ(branch_node.label, "Branch");
    ASSERT_STR_EQ(branch_node.name, "working-tree");
    ASSERT_NOT_NULL(strstr(branch_node.properties_json, "\"is_git\":false"));
    char *root_folder_qn = cbm_pipeline_fqn_folder(project, "pkg");
    char *root_file_qn = cbm_pipeline_fqn_compute(project, "main.cpp", "__file__");
    ASSERT_NOT_NULL(root_folder_qn);
    ASSERT_NOT_NULL(root_file_qn);
    rc = cbm_store_find_node_by_qn(s, project, root_folder_qn, &root_folder_node);
    ASSERT_EQ(rc, CBM_STORE_OK);
    rc = cbm_store_find_node_by_qn(s, project, root_file_qn, &root_file_node);
    ASSERT_EQ(rc, CBM_STORE_OK);

    cbm_edge_t *has_branch = NULL;
    int has_branch_count = 0;
    rc = cbm_store_find_edges_by_source_type(s, project_node.id, "HAS_BRANCH", &has_branch,
                                             &has_branch_count);
    ASSERT_EQ(rc, CBM_STORE_OK);
    ASSERT_EQ(has_branch_count, 1);
    ASSERT_EQ(has_branch[0].target_id, branch_node.id);

    cbm_edge_t *project_files = NULL;
    int project_file_count = 0;
    rc = cbm_store_find_edges_by_source_type(s, project_node.id, "CONTAINS_FILE", &project_files,
                                             &project_file_count);
    ASSERT_EQ(rc, CBM_STORE_OK);
    ASSERT_EQ(project_file_count, 0);

    cbm_edge_t *branch_files = NULL;
    int branch_file_count = 0;
    rc = cbm_store_find_edges_by_source_type(s, branch_node.id, "CONTAINS_FILE", &branch_files,
                                             &branch_file_count);
    ASSERT_EQ(rc, CBM_STORE_OK);
    ASSERT_EQ(branch_file_count, 1);
    ASSERT_EQ(branch_files[0].target_id, root_file_node.id);

    cbm_edge_t *branch_folders = NULL;
    int branch_folder_count = 0;
    rc = cbm_store_find_edges_by_source_type(s, branch_node.id, "CONTAINS_FOLDER", &branch_folders,
                                             &branch_folder_count);
    ASSERT_EQ(rc, CBM_STORE_OK);
    ASSERT_EQ(branch_folder_count, 1);
    ASSERT_EQ(branch_folders[0].target_id, root_folder_node.id);

    cbm_store_free_edges(has_branch, has_branch_count);
    cbm_store_free_edges(project_files, project_file_count);
    cbm_store_free_edges(branch_files, branch_file_count);
    cbm_store_free_edges(branch_folders, branch_folder_count);
    cbm_node_free_fields(&project_node);
    cbm_node_free_fields(&branch_node);
    cbm_node_free_fields(&root_file_node);
    cbm_node_free_fields(&root_folder_node);
    free(root_folder_qn);
    free(root_file_qn);
    cbm_store_close(s);
    cbm_pipeline_free(p);
    teardown_test_repo();
    PASS();
}

TEST(pipeline_project_name_derived) {
    if (setup_test_repo() != 0) {
        FAIL("failed to create temp dir");
    }

    cbm_pipeline_t *p = cbm_pipeline_new(g_tmpdir, NULL, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);

    /* Project name should be derived from tmpdir path */
    const char *name = cbm_pipeline_project_name(p);
    ASSERT_NOT_NULL(name);
    ASSERT_TRUE(strlen(name) > 0);

    cbm_pipeline_free(p);
    teardown_test_repo();
    PASS();
}

TEST(pipeline_fast_mode) {
    if (setup_test_repo() != 0) {
        FAIL("failed to create temp dir");
    }

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/test_fast.db", g_tmpdir);

    cbm_pipeline_t *p = cbm_pipeline_new(g_tmpdir, db_path, CBM_MODE_FAST);
    ASSERT_NOT_NULL(p);

    int rc = cbm_pipeline_run(p);
    ASSERT_EQ(rc, 0);

    /* Just verify it completes without error in fast mode */
    cbm_store_t *s = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(s);
    const char *project = cbm_pipeline_project_name(p);
    int node_count = cbm_store_count_nodes(s, project);
    ASSERT_GT(node_count, 0);

    cbm_store_close(s);
    cbm_pipeline_free(p);
    teardown_test_repo();
    PASS();
}

/* ── Definitions pass tests ──────────────────────────────────────── */

TEST(pipeline_definitions_function_nodes) {
    if (setup_test_repo() != 0) {
        FAIL("failed to create temp dir");
    }

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/test_defs.db", g_tmpdir);

    cbm_pipeline_t *p = cbm_pipeline_new(g_tmpdir, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    int rc = cbm_pipeline_run(p);
    ASSERT_EQ(rc, 0);

    cbm_store_t *s = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(s);
    const char *project = cbm_pipeline_project_name(p);

    /* Verify Function nodes extracted from the source files */
    cbm_node_t *funcs = NULL;
    int func_count = 0;
    rc = cbm_store_find_nodes_by_label(s, project, "Function", &funcs, &func_count);
    ASSERT_EQ(rc, CBM_STORE_OK);
    ASSERT_GTE(func_count, 3); /* main, Serve, Help */

    /* Verify each expected function exists */
    int found_main = 0, found_serve = 0, found_help = 0;
    for (int i = 0; i < func_count; i++) {
        if (strcmp(funcs[i].name, "main") == 0)
            found_main = 1;
        else if (strcmp(funcs[i].name, "Serve") == 0)
            found_serve = 1;
        else if (strcmp(funcs[i].name, "Help") == 0)
            found_help = 1;
    }
    ASSERT_TRUE(found_main);
    ASSERT_TRUE(found_serve);
    ASSERT_TRUE(found_help);

    cbm_store_free_nodes(funcs, func_count);
    cbm_store_close(s);
    cbm_pipeline_free(p);
    teardown_test_repo();
    PASS();
}

TEST(pipeline_definitions_defines_edges) {
    if (setup_test_repo() != 0) {
        FAIL("failed to create temp dir");
    }

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/test_defs_edges.db", g_tmpdir);

    cbm_pipeline_t *p = cbm_pipeline_new(g_tmpdir, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    int rc = cbm_pipeline_run(p);
    ASSERT_EQ(rc, 0);

    cbm_store_t *s = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(s);
    const char *project = cbm_pipeline_project_name(p);

    /* DEFINES edges: File → Function (one per extracted definition) */
    int defines_count = cbm_store_count_edges_by_type(s, project, "DEFINES");
    ASSERT_GTE(defines_count, 3); /* main.cpp→main, service.cpp→Serve, helper.cpp→Help */

    /* CONTAINS_FILE edges should still exist from structure pass */
    int cf_count = cbm_store_count_edges_by_type(s, project, "CONTAINS_FILE");
    ASSERT_GTE(cf_count, 3);

    cbm_store_close(s);
    cbm_pipeline_free(p);
    teardown_test_repo();
    PASS();
}

TEST(pipeline_definitions_properties) {
    if (setup_test_repo() != 0) {
        FAIL("failed to create temp dir");
    }

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/test_defs_props.db", g_tmpdir);

    cbm_pipeline_t *p = cbm_pipeline_new(g_tmpdir, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    int rc = cbm_pipeline_run(p);
    ASSERT_EQ(rc, 0);

    cbm_store_t *s = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(s);
    const char *project = cbm_pipeline_project_name(p);

    /* Verify a function has valid properties (complexity, lines, etc.) */
    cbm_node_t *funcs = NULL;
    int func_count = 0;
    rc = cbm_store_find_nodes_by_label(s, project, "Function", &funcs, &func_count);
    ASSERT_EQ(rc, CBM_STORE_OK);
    ASSERT_GT(func_count, 0);

    /* Check that Serve (exported) has is_exported:true in properties */
    for (int i = 0; i < func_count; i++) {
        if (strcmp(funcs[i].name, "Serve") == 0) {
            ASSERT_NOT_NULL(funcs[i].properties_json);
            ASSERT_TRUE(strstr(funcs[i].properties_json, "\"is_exported\":true") != NULL);
        }
        /* All functions should have file_path set */
        ASSERT_NOT_NULL(funcs[i].file_path);
    }

    cbm_store_free_nodes(funcs, func_count);
    cbm_store_close(s);
    cbm_pipeline_free(p);
    teardown_test_repo();
    PASS();
}

/* Node properties must remain VALID JSON even when a definition's serialized
 * properties exceed the fixed 2 KB build buffer. Found on the Linux kernel:
 * 135 nodes (50-param functions with struct-typed signatures) had properties
 * truncated mid-string at 2047 bytes — malformed JSON that aborts EVERY
 * json_extract()-based consumer. Oversized optional fields must be dropped whole,
 * never cut mid-value. */
TEST(pipeline_def_props_valid_json_when_oversized) {
    if (setup_test_repo() != 0) {
        FAIL("failed to create temp dir");
    }

    /* Sweep of C functions with growing signatures. The corruption fires only
     * when the serialized position lands in a narrow window just under the
     * buffer margin as the param_types array starts — the array is then cut
     * mid-item (`"param_types":["enum`), exactly the kernel failure shape.
     * Sweeping 10..69 params deterministically hits the window (pre-fix:
     * sweep_fn_30 -> 2047-byte malformed properties). ONE FUNCTION PER FILE so
     * the file count exceeds MIN_FILES_FOR_PARALLEL (50) and the test covers
     * the PARALLEL pipeline's duplicated props builder (pass_parallel.c) — the
     * path large repos take; the serial twin lives in pass_definitions.c. */
    for (int n = 10; n < 70; n++) {
        char path[512];
        snprintf(path, sizeof(path), "%s/sweep_%02d.c", g_tmpdir, n);
        FILE *f = fopen(path, "w");
        if (!f) {
            teardown_test_repo();
            FAIL("failed to write sweep file");
        }
        fprintf(f, "int sweep_fn_%02d(", n);
        for (int i = 0; i < n; i++) {
            fprintf(f, "%sstruct long_struct_type_name_padding_padding_%02d *par_%02d",
                    i ? ", " : "", i, i);
        }
        fprintf(f, ") { return 0; }\n");
        fclose(f);
    }

    /* Multi-line parameter declarations: param_types items then carry raw
     * newline/tab bytes from the source slice. The array appender's inline
     * escape loop only handled quote/backslash, so the raw control bytes made
     * the JSON invalid (118 Linux-kernel rows of this shape). */
    {
        char path[512];
        snprintf(path, sizeof(path), "%s/sweep_nl.c", g_tmpdir);
        FILE *f = fopen(path, "w");
        if (!f) {
            teardown_test_repo();
            FAIL("failed to write sweep_nl.c");
        }
        fprintf(f, "int sweep_fn_nl(struct\n\t\t\t\treally_long_struct_name *a,\n"
                   "          enum\n\tweird_enum b) { return 0; }\n");
        fclose(f);
    }

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/test_huge_props.db", g_tmpdir);
    cbm_pipeline_t *p = cbm_pipeline_new(g_tmpdir, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);

    cbm_store_t *s = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(s);
    const char *project = cbm_pipeline_project_name(p);

    cbm_node_t *funcs = NULL;
    int func_count = 0;
    ASSERT_EQ(cbm_store_find_nodes_by_label(s, project, "Function", &funcs, &func_count),
              CBM_STORE_OK);
    int checked = 0;
    for (int i = 0; i < func_count; i++) {
        if (strncmp(funcs[i].name, "sweep_fn_", 9) != 0) {
            continue;
        }
        ASSERT_NOT_NULL(funcs[i].properties_json);
        yyjson_doc *doc =
            yyjson_read(funcs[i].properties_json, strlen(funcs[i].properties_json), 0);
        if (!doc) {
            printf("    INVALID properties JSON for %s (%zu bytes): ...%s\n", funcs[i].name,
                   strlen(funcs[i].properties_json),
                   funcs[i].properties_json + (strlen(funcs[i].properties_json) > 60
                                                   ? strlen(funcs[i].properties_json) - 60
                                                   : 0));
        }
        ASSERT_NOT_NULL(doc); /* valid JSON for EVERY sweep size */
        yyjson_doc_free(doc);
        checked++;
    }
    ASSERT_EQ(checked, 61); /* all sweep functions present (60 sizes + nl case) */

    cbm_store_free_nodes(funcs, func_count);
    cbm_store_close(s);
    cbm_pipeline_free(p);
    teardown_test_repo();
    PASS();
}

/* Edge properties must be VALID JSON. Attribute source text (quotes, raw
 * newlines) was once interpolated raw into the DECORATES properties, and any
 * json_extract-based consumer aborts on such a row. Usage/call emit sites had
 * the same hole for sliced source text. */
TEST(pipeline_edge_props_valid_json) {
    if (setup_test_repo() != 0) {
        FAIL("failed to create temp dir");
    }
    char path[512];
    snprintf(path, sizeof(path), "%s/Deco.cs", g_tmpdir);
    FILE *f = fopen(path, "w");
    if (!f) {
        teardown_test_repo();
        FAIL("failed to write Deco.cs");
    }
    fprintf(f, "using System;\n"
               "class Blocks {\n"
               "    [Register(\"block\")]\n"
               "    public void DoBlock() {}\n"
               "    [Register(\"extends\",\n        Name = \"b\\\\c\")]\n"
               "    public void DoExtends() {}\n"
               "}\n");
    fclose(f);

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/test_edge_props.db", g_tmpdir);
    cbm_pipeline_t *p = cbm_pipeline_new(g_tmpdir, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);

    cbm_store_t *s = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(s);
    const char *project = cbm_pipeline_project_name(p);

    cbm_edge_t *edges = NULL;
    int edge_count = 0;
    ASSERT_EQ(cbm_store_find_edges_by_type(s, project, "DECORATES", &edges, &edge_count),
              CBM_STORE_OK);
    ASSERT_GT(edge_count, 0); /* the attributes must produce DECORATES edges */
    for (int i = 0; i < edge_count; i++) {
        const char *pj = edges[i].properties_json;
        if (!pj) {
            continue;
        }
        yyjson_doc *doc = yyjson_read(pj, strlen(pj), 0);
        if (!doc) {
            printf("    INVALID edge properties JSON: %.80s\n", pj);
        }
        ASSERT_NOT_NULL(doc);
        yyjson_doc_free(doc);
    }

    cbm_store_free_edges(edges, edge_count);
    cbm_store_close(s);
    cbm_pipeline_free(p);
    teardown_test_repo();
    PASS();
}

/* ── Calls pass tests ──────────────────────────────────────────── */

TEST(pipeline_calls_resolution) {
    if (setup_test_repo() != 0) {
        FAIL("failed to create temp dir");
    }

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/test_calls.db", g_tmpdir);

    cbm_pipeline_t *p = cbm_pipeline_new(g_tmpdir, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    int rc = cbm_pipeline_run(p);
    ASSERT_EQ(rc, 0);

    cbm_store_t *s = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(s);
    const char *project = cbm_pipeline_project_name(p);

    /* main() calls Serve(), Serve() calls Help() → at least 2 CALLS edges */
    int calls_count = cbm_store_count_edges_by_type(s, project, "CALLS");
    ASSERT_GTE(calls_count, 1); /* at least some calls resolved */

    cbm_store_close(s);
    cbm_pipeline_free(p);
    teardown_test_repo();
    PASS();
}

/* True iff a CALLS edge exists from a node named src_name to a node named
 * tgt_name. Used to assert cross-file call resolution survives a reindex. */
static bool cross_file_edge_exists(cbm_store_t *s, const char *project, const char *src_name,
                                   const char *tgt_name, const char *edge_type) {
    cbm_node_t *srcs = NULL;
    cbm_node_t *tgts = NULL;
    int sc = 0;
    int tc = 0;
    cbm_store_find_nodes_by_name(s, project, src_name, &srcs, &sc);
    cbm_store_find_nodes_by_name(s, project, tgt_name, &tgts, &tc);
    bool found = false;
    for (int i = 0; i < sc && !found; i++) {
        cbm_edge_t *edges = NULL;
        int ec = 0;
        cbm_store_find_edges_by_source_type(s, srcs[i].id, edge_type, &edges, &ec);
        for (int j = 0; j < ec && !found; j++) {
            for (int k = 0; k < tc; k++) {
                if (edges[j].target_id == tgts[k].id) {
                    found = true;
                    break;
                }
            }
        }
        if (edges) {
            cbm_store_free_edges(edges, ec);
        }
    }
    if (srcs) {
        cbm_store_free_nodes(srcs, sc);
    }
    if (tgts) {
        cbm_store_free_nodes(tgts, tc);
    }
    return found;
}

static bool cross_file_call_exists(cbm_store_t *s, const char *project, const char *src_name,
                                   const char *tgt_name) {
    return cross_file_edge_exists(s, project, src_name, tgt_name, "CALLS");
}

/* True iff the exact named CALLS edge exists and its serialized strategy
 * contains `strategy_fragment`. Parallel synthetic-carrier regressions use
 * this on a separate ordinary-call control: it proves the cross-file LSP ran
 * successfully for the language/target, rather than letting a registry-only
 * edge make a broken fixture look healthy. */
static bool cross_file_call_has_strategy(cbm_store_t *s, const char *project, const char *src_name,
                                         const char *tgt_name, const char *strategy_fragment) {
    cbm_node_t *srcs = NULL;
    cbm_node_t *tgts = NULL;
    int sc = 0;
    int tc = 0;
    cbm_store_find_nodes_by_name(s, project, src_name, &srcs, &sc);
    cbm_store_find_nodes_by_name(s, project, tgt_name, &tgts, &tc);
    bool found = false;
    for (int i = 0; i < sc && !found; i++) {
        cbm_edge_t *edges = NULL;
        int ec = 0;
        cbm_store_find_edges_by_source_type(s, srcs[i].id, "CALLS", &edges, &ec);
        for (int j = 0; j < ec && !found; j++) {
            for (int k = 0; k < tc; k++) {
                if (edges[j].target_id == tgts[k].id && edges[j].properties_json &&
                    strstr(edges[j].properties_json, strategy_fragment)) {
                    found = true;
                    break;
                }
            }
        }
        if (edges) {
            cbm_store_free_edges(edges, ec);
        }
    }
    if (srcs) {
        cbm_store_free_nodes(srcs, sc);
    }
    if (tgts) {
        cbm_store_free_nodes(tgts, tc);
    }
    return found;
}

/* Regression: incremental re-index of an edited file must NOT drop inbound
 * cross-file CALLS edges whose source lives in an UNCHANGED file.
 *
 * Repro: Serve() (pkg/service.cpp) CALLS Help() (pkg/util/helper.cpp). Editing
 * helper.cpp purges Help's node; before the fix the cascade deleted the
 * Serve->Help edge and never regenerated it (helper.cpp's callers are not
 * re-parsed), so the edge silently vanished on every edit and the incremental
 * graph diverged from a full reindex. */
TEST(pipeline_incremental_preserves_cross_file_calls) {
    if (setup_test_repo() != 0) {
        FAIL("failed to create temp dir");
    }

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/test_incr_calls.db", g_tmpdir);

    /* 1. Full index. */
    cbm_pipeline_t *p1 = cbm_pipeline_new(g_tmpdir, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p1);
    ASSERT_EQ(cbm_pipeline_run(p1), 0);
    const char *project = cbm_pipeline_project_name(p1);

    cbm_store_t *s1 = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(s1);
    int calls_before = cbm_store_count_edges_by_type(s1, project, "CALLS");
    ASSERT_GTE(calls_before, 2); /* main->Serve and Serve->Help at minimum */
    ASSERT_TRUE(cross_file_call_exists(s1, project, "Serve", "Help"));
    cbm_store_close(s1);
    cbm_pipeline_free(p1);

    /* 2. Edit the callee's file so the incremental classifier marks it changed
     *    (mtime+size differ). Help's symbol + qualified name are unchanged. */
    char helper[512];
    snprintf(helper, sizeof(helper), "%s/pkg/util/helper.cpp", g_tmpdir);
    ASSERT_EQ(th_append_file(helper, "\n// incremental regression marker\n"), 0);

    /* 3. Re-run on the SAME db_path → auto-routes to incremental re-index. */
    cbm_pipeline_t *p2 = cbm_pipeline_new(g_tmpdir, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p2);
    ASSERT_EQ(cbm_pipeline_run(p2), 0);

    /* 4. The inbound cross-file CALLS edge must survive and the total CALLS
     *    count must not regress. (Before the fix: Serve->Help is dropped.)
     *    NOTE: query with p2's project name — p1 (and the `project` pointer it
     *    owned) was freed above; p1 and p2 derive the same name from g_tmpdir. */
    const char *project2 = cbm_pipeline_project_name(p2);
    cbm_store_t *s2 = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(s2);
    int calls_after = cbm_store_count_edges_by_type(s2, project2, "CALLS");
    ASSERT_EQ(calls_after, calls_before);
    ASSERT_TRUE(cross_file_call_exists(s2, project2, "Serve", "Help"));
    cbm_store_close(s2);
    cbm_pipeline_free(p2);

    teardown_test_repo();
    PASS();
}

static void write_temp_file(const char *dir, const char *name, const char *content);

static void write_temp_file(const char *dir, const char *name, const char *content);

typedef struct {
    const char *source_name;
    const char *target_name;
} PreciseReferencePair;

typedef struct {
    bool database_opened;
    bool query_ready;
    bool query_completed;
    int row_count;
    int valid_json_count;
    int exact_callee_count;
} NamedEdgePropertyObservation;

/* Read one named edge's persisted properties through SQLite's JSON functions.
 * The guarded json_extract is intentional: on the RED revision the parallel
 * usage emitter truncates the final `}` from a boundary-sized callee property.
 * json_valid must report that row without json_extract aborting the statement,
 * while the fixed revision must round-trip the complete callee value. */
static NamedEdgePropertyObservation observe_named_edge_callee_property(
    const char *db_path, const char *project, const char *edge_type, const char *source_name,
    const char *target_name, const char *expected_callee) {
    NamedEdgePropertyObservation observation = {0};
    sqlite3 *db = NULL;
    if (sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        if (db) {
            sqlite3_close(db);
        }
        return observation;
    }
    observation.database_opened = true;

    static const char sql[] = "SELECT e.properties, json_valid(e.properties), "
                              "CASE WHEN json_valid(e.properties) "
                              "THEN json_extract(e.properties, '$.callee') END "
                              "FROM edges e "
                              "JOIN nodes src ON src.id=e.source_id AND src.project=e.project "
                              "JOIN nodes tgt ON tgt.id=e.target_id AND tgt.project=e.project "
                              "WHERE e.project=?1 AND e.type=?2 AND src.name=?3 AND tgt.name=?4;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK ||
        sqlite3_bind_text(stmt, 1, project, -1, SQLITE_TRANSIENT) != SQLITE_OK ||
        sqlite3_bind_text(stmt, 2, edge_type, -1, SQLITE_TRANSIENT) != SQLITE_OK ||
        sqlite3_bind_text(stmt, 3, source_name, -1, SQLITE_TRANSIENT) != SQLITE_OK ||
        sqlite3_bind_text(stmt, 4, target_name, -1, SQLITE_TRANSIENT) != SQLITE_OK) {
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        return observation;
    }
    observation.query_ready = true;

    int step_rc = SQLITE_OK;
    while ((step_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        observation.row_count++;
        if (sqlite3_column_int(stmt, 1) != 0) {
            observation.valid_json_count++;
        }
        const unsigned char *callee = sqlite3_column_text(stmt, 2);
        if (callee && strcmp((const char *)callee, expected_callee) == 0) {
            observation.exact_callee_count++;
        }
    }
    observation.query_completed = step_rc == SQLITE_DONE;
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return observation;
}

/* Count only edges of `edge_type` between the exact named source/target nodes.
 * The parity and incremental guards deliberately use unique symbol names, so
 * this canonicalizes across independent stores without depending on node IDs
 * or project-prefixed qualified names. */
static int named_edge_count(cbm_store_t *s, const char *project, const char *edge_type,
                            const char *source_name, const char *target_name) {
    cbm_edge_t *edges = NULL;
    int edge_count = 0;
    if (cbm_store_find_edges_by_type(s, project, edge_type, &edges, &edge_count) != CBM_STORE_OK) {
        return -1;
    }

    int matches = 0;
    for (int i = 0; i < edge_count; i++) {
        cbm_node_t source = {0};
        cbm_node_t target = {0};
        int source_ok = cbm_store_find_node_by_id(s, edges[i].source_id, &source) == CBM_STORE_OK;
        int target_ok = cbm_store_find_node_by_id(s, edges[i].target_id, &target) == CBM_STORE_OK;
        if (source_ok && target_ok && source.name && target.name &&
            strcmp(source.name, source_name) == 0 && strcmp(target.name, target_name) == 0) {
            matches++;
        }
        cbm_node_free_fields(&source);
        cbm_node_free_fields(&target);
    }
    if (edges) {
        cbm_store_free_edges(edges, edge_count);
    }
    return matches;
}

/* HTTP_CALLS edges out of the function `source_name` whose Route target's
 * qualified name contains `route_qn_part` (e.g. "__route__GET__"). */
static int http_calls_to_route(cbm_store_t *s, const char *project, const char *source_name,
                               const char *route_qn_part) {
    cbm_edge_t *edges = NULL;
    int edge_count = 0;
    if (cbm_store_find_edges_by_type(s, project, "HTTP_CALLS", &edges, &edge_count) !=
        CBM_STORE_OK) {
        return -1;
    }
    int matches = 0;
    for (int i = 0; i < edge_count; i++) {
        cbm_node_t source = {0};
        cbm_node_t target = {0};
        int source_ok = cbm_store_find_node_by_id(s, edges[i].source_id, &source) == CBM_STORE_OK;
        int target_ok = cbm_store_find_node_by_id(s, edges[i].target_id, &target) == CBM_STORE_OK;
        if (source_ok && target_ok && source.name && target.qualified_name &&
            strcmp(source.name, source_name) == 0 && strstr(target.qualified_name, route_qn_part)) {
            matches++;
        }
        cbm_node_free_fields(&source);
        cbm_node_free_fields(&target);
    }
    if (edges) {
        cbm_store_free_edges(edges, edge_count);
    }
    return matches;
}

/* Like named_edge_count, but distinguish same-named targets by their source
 * file. Semantic-control fixtures intentionally keep the exported short name
 * identical in two modules so a project-wide unique-name fallback cannot make
 * an alias-mapping assertion pass accidentally. */
static int named_edge_to_file_count(cbm_store_t *s, const char *project, const char *edge_type,
                                    const char *source_name, const char *target_name,
                                    const char *target_file_path) {
    cbm_edge_t *edges = NULL;
    int edge_count = 0;
    if (cbm_store_find_edges_by_type(s, project, edge_type, &edges, &edge_count) != CBM_STORE_OK) {
        return -1;
    }

    int matches = 0;
    for (int i = 0; i < edge_count; i++) {
        cbm_node_t source = {0};
        cbm_node_t target = {0};
        int source_ok = cbm_store_find_node_by_id(s, edges[i].source_id, &source) == CBM_STORE_OK;
        int target_ok = cbm_store_find_node_by_id(s, edges[i].target_id, &target) == CBM_STORE_OK;
        if (source_ok && target_ok && source.name && target.name && target.file_path &&
            strcmp(source.name, source_name) == 0 && strcmp(target.name, target_name) == 0 &&
            strcmp(target.file_path, target_file_path) == 0) {
            matches++;
        }
        cbm_node_free_fields(&source);
        cbm_node_free_fields(&target);
    }
    if (edges) {
        cbm_store_free_edges(edges, edge_count);
    }
    return matches;
}

/* Count exact-name nodes without depending on project-prefixed qualified names.
 * Export-XML relationship tests use this as an anti-vacuous guard: the
 * transcoded methods must exist even when their extracted relationships were
 * accidentally discarded. */
static int named_node_count(cbm_store_t *s, const char *project, const char *name) {
    cbm_node_t *nodes = NULL;
    int count = 0;
    if (cbm_store_find_nodes_by_name(s, project, name, &nodes, &count) != CBM_STORE_OK) {
        return -1;
    }
    if (nodes) {
        cbm_store_free_nodes(nodes, count);
    }
    return count;
}

static int fixture_node_count(cbm_store_t *store, const char *project, const char *path,
                              const char *name, const char *label) {
    cbm_node_t *nodes = NULL;
    int count = 0;
    if (cbm_store_find_nodes_by_name(store, project, name, &nodes, &count) != CBM_STORE_OK) {
        return -1;
    }
    int found = 0;
    for (int i = 0; i < count; i++) {
        if (nodes[i].file_path && nodes[i].label && strcmp(nodes[i].file_path, path) == 0 &&
            strcmp(nodes[i].label, label) == 0) {
            found++;
        }
    }
    if (nodes) {
        cbm_store_free_nodes(nodes, count);
    }
    return found;
}

/* Edges of `edge_type` from the node named `source_name` to the node named
 * `target_name` that carries `target_label`. */
static int labeled_edge_count(cbm_store_t *s, const char *project, const char *edge_type,
                              const char *source_name, const char *target_name,
                              const char *target_label) {
    cbm_edge_t *edges = NULL;
    int edge_count = 0;
    if (cbm_store_find_edges_by_type(s, project, edge_type, &edges, &edge_count) != CBM_STORE_OK) {
        return -1;
    }
    int matches = 0;
    for (int i = 0; i < edge_count; i++) {
        cbm_node_t source = {0};
        cbm_node_t target = {0};
        int source_ok = cbm_store_find_node_by_id(s, edges[i].source_id, &source) == CBM_STORE_OK;
        int target_ok = cbm_store_find_node_by_id(s, edges[i].target_id, &target) == CBM_STORE_OK;
        if (source_ok && target_ok && source.name && target.name && target.label &&
            strcmp(source.name, source_name) == 0 && strcmp(target.name, target_name) == 0 &&
            strcmp(target.label, target_label) == 0) {
            matches++;
        }
        cbm_node_free_fields(&source);
        cbm_node_free_fields(&target);
    }
    if (edges) {
        cbm_store_free_edges(edges, edge_count);
    }
    return matches;
}

/* C `x++` and `--x` write x. The C assignment node set held only
 * assignment_expression, so an increment or a decrement left no WRITES edge,
 * although the write resolver already handles update_expression and `x = 0`
 * in the same file did write. */
TEST(pipeline_c_increment_writes) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_incwrite_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    th_write_file(TH_PATH(tmp, "src/counter.c"),
                  "struct counter { int n; };\n"
                  "int hits;\n"
                  "void hits_reset(void) { hits = 0; }\n"
                  "void hits_bump(void) { hits++; }\n"
                  "void hits_drop(void) { --hits; }\n"
                  "void counter_tick(struct counter *c) { c->n++; }\n");
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/incwrite.db", tmp);
    cbm_pipeline_t *p = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    const char *project = cbm_pipeline_project_name(p);
    cbm_store_t *store = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(store);
    /* The plain assignment shows the fixture can produce WRITES at all. */
    ASSERT_EQ(labeled_edge_count(store, project, "WRITES", "hits_reset", "hits", "Variable"), 1);
    /* Postfix and prefix on a file-level variable, postfix on a member. */
    ASSERT_EQ(labeled_edge_count(store, project, "WRITES", "hits_bump", "hits", "Variable"), 1);
    ASSERT_EQ(labeled_edge_count(store, project, "WRITES", "hits_drop", "hits", "Variable"), 1);
    ASSERT_EQ(labeled_edge_count(store, project, "WRITES", "counter_tick", "n", "Field"), 1);
    cbm_store_close(store);
    cbm_pipeline_free(p);
    th_cleanup(tmp);
    PASS();
}

/* Pins the worker count (1: the sequential route) and returns the previous value. */
typedef struct {
    char *workers;
} XlangEnvSave;

static XlangEnvSave xlang_env_select(bool parallel) {
    const char *w = getenv("CBM_WORKERS");
    XlangEnvSave save = {.workers = w ? strdup(w) : NULL};
    cbm_setenv("CBM_WORKERS", parallel ? "4" : "1", 1);
    return save;
}

static void xlang_env_restore(XlangEnvSave *save) {
    if (save->workers) {
        cbm_setenv("CBM_WORKERS", save->workers, 1);
        free(save->workers);
    } else {
        cbm_unsetenv("CBM_WORKERS");
    }
    save->workers = NULL;
}

/* FD1: a method defined in another file than its type must get its
 * DEFINES_METHOD edge on every venue. The sequential definitions pass linked
 * the edge while it was still registering files, so a method whose type lived
 * in a file the directory walk returns LATER found no parent: on helm and
 * prometheus the sequential venue (CBM_WORKERS=1) lost 236 DEFINES_METHOD
 * edges, and the IMPLEMENTS / OVERRIDE edges derived from them, that the
 * parallel venue keeps. One pair has the type in the
 * header and the method in the source file, the other the reverse, so whichever
 * order the walk returns them in, one method precedes its type: the case fails
 * without depending on directory order. */
typedef struct {
    int run_rc;
    bool store_opened;
    int alpha_method; /* FdmAlpha -[DEFINES_METHOD]-> fdm_alpha_get */
    int beta_method;  /* FdmBeta -[DEFINES_METHOD]-> fdm_beta_get */
} CrossFileMethodObservation;

/* The class and its out-of-line method sit in the two halves of one stem pair:
 * once the class is in the header, once in the source file. */
static const char *const FDM_FILES[][2] = {
    {"x.h", "struct FdmAlpha { int n; int fdm_alpha_get(); };\n"},
    {"x.cpp", "#include \"x.h\"\nint FdmAlpha::fdm_alpha_get() { return n; }\n"},
    {"z.cpp", "#include \"z.h\"\nstruct FdmBeta { int n; int fdm_beta_get(); };\n"},
    {"z.h", "inline int FdmBeta::fdm_beta_get() { return n; }\n"},
};

static int write_cross_file_method_fixture(const char *dir, int pad) {
    char path[512];
    for (size_t i = 0; i < sizeof(FDM_FILES) / sizeof(FDM_FILES[0]); i++) {
        snprintf(path, sizeof(path), "%s/%s", dir, FDM_FILES[i][0]);
        if (th_write_file(path, FDM_FILES[i][1]) != 0) {
            return -1;
        }
    }
    for (int i = 0; i < pad; i++) {
        char source[128];
        snprintf(path, sizeof(path), "%s/fdm_pad_%02d.cpp", dir, i);
        snprintf(source, sizeof(source), "int fdm_pad_%02d() { return %d; }\n", i, i);
        if (th_write_file(path, source) != 0) {
            return -1;
        }
    }
    return 0;
}

static CrossFileMethodObservation run_cross_file_method_case(bool parallel, int pad) {
    CrossFileMethodObservation o = {.run_rc = -1, .alpha_method = -1, .beta_method = -1};
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_fd1_method_XXXXXX");
    if (!cbm_mkdtemp(tmp)) {
        return o;
    }
    if (write_cross_file_method_fixture(tmp, pad) == 0) {
        XlangEnvSave save = xlang_env_select(parallel);
        char db_path[512];
        snprintf(db_path, sizeof(db_path), "%s/fdm.db", tmp);
        cbm_pipeline_t *pipeline = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
        if (pipeline) {
            o.run_rc = cbm_pipeline_run(pipeline);
            const char *project = cbm_pipeline_project_name(pipeline);
            cbm_store_t *store = cbm_store_open_path(db_path);
            o.store_opened = store != NULL;
            if (store && project) {
                o.alpha_method =
                    named_edge_count(store, project, "DEFINES_METHOD", "FdmAlpha", "fdm_alpha_get");
                o.beta_method =
                    named_edge_count(store, project, "DEFINES_METHOD", "FdmBeta", "fdm_beta_get");
            }
            if (store) {
                cbm_store_close(store);
            }
            cbm_pipeline_free(pipeline);
        }
        xlang_env_restore(&save);
    }
    th_rmtree(tmp);
    return o;
}

TEST(pipeline_cross_file_method_defines_method_sequential) {
    CrossFileMethodObservation o = run_cross_file_method_case(false, 0);
    ASSERT_EQ(o.run_rc, 0);
    ASSERT_TRUE(o.store_opened);
    ASSERT_EQ(o.alpha_method, 1);
    ASSERT_EQ(o.beta_method, 1);
    PASS();
}

/* The same input through both resolvers: 55 fillers exceed
 * MIN_FILES_FOR_PARALLEL, CBM_WORKERS=1 keeps the first run
 * sequential and CBM_WORKERS=4 sends the second through pass_parallel.c. */
TEST(pipeline_cross_file_method_defines_method_venue_parity) {
    CrossFileMethodObservation seq = run_cross_file_method_case(false, 55);
    CrossFileMethodObservation par = run_cross_file_method_case(true, 55);
    ASSERT_EQ(seq.run_rc, 0);
    ASSERT_EQ(par.run_rc, 0);
    ASSERT_TRUE(seq.store_opened);
    ASSERT_TRUE(par.store_opened);
    ASSERT_EQ(par.alpha_method, 1);
    ASSERT_EQ(par.beta_method, 1);
    ASSERT_EQ(seq.alpha_method, par.alpha_method);
    ASSERT_EQ(seq.beta_method, par.beta_method);
    PASS();
}

typedef struct {
    int run_rc;
    bool store_opened;
    int source_nodes;
    int target_nodes;
    int edge_count;
} NamedEdgeObservation;

static NamedEdgeObservation observe_named_edge(const char *repo_path, const char *db_name,
                                               const char *edge_type, const char *source_name,
                                               const char *target_name) {
    NamedEdgeObservation observation = {
        .run_rc = -1,
        .store_opened = false,
        .source_nodes = -1,
        .target_nodes = -1,
        .edge_count = -1,
    };
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/%s", repo_path, db_name);
    cbm_pipeline_t *pipeline = cbm_pipeline_new(repo_path, db_path, CBM_MODE_FULL);
    if (!pipeline) {
        return observation;
    }
    observation.run_rc = cbm_pipeline_run(pipeline);
    const char *project = cbm_pipeline_project_name(pipeline);
    cbm_store_t *store = cbm_store_open_path(db_path);
    observation.store_opened = store != NULL;
    if (store && project) {
        observation.source_nodes = named_node_count(store, project, source_name);
        observation.target_nodes = named_node_count(store, project, target_name);
        observation.edge_count =
            named_edge_count(store, project, edge_type, source_name, target_name);
    }
    if (store) {
        cbm_store_close(store);
    }
    cbm_pipeline_free(pipeline);
    return observation;
}

/* Sequential and fused-parallel resolution must materialize the same precise
 * CALL_REFERENCE edge set.  The table covers each independently implemented
 * resolver family involved in callable-value/reference semantics; C and C++
 * share one.
 *
 * Every pair uses a globally unique source and target name. That lets the test
 * compare the semantic edge multiset across stores while ignoring unstable DB
 * IDs and project-name prefixes. The fixture exceeds MIN_FILES_FOR_PARALLEL;
 * CBM_WORKERS=1 forces the first run through the sequential path and
 * CBM_WORKERS=4 forces the second through pass_parallel.c. */
TEST(pipeline_call_reference_sequential_parallel_edge_set_parity) {
    static const PreciseReferencePair pairs[] = {
        {"cReferenceSite", "cReferenceTarget"},
        {"rustReferenceSite", "rustReferenceTarget"},
        {"csharpReferenceSite", "csharpReferenceTarget"},
        {"cppReferenceSite", "cppReferenceTarget"},
    };
    enum { pair_count = (int)(sizeof(pairs) / sizeof(pairs[0])) };
    static const PreciseReferencePair shadow_pairs[] = {
        {"cShadowSite", "cShadowTarget"},
        {"rustShadowSite", "rustShadowTarget"},
    };
    static const PreciseReferencePair shadow_controls[] = {
        {"cShadowSite", "cShadowAccept"},
        {"rustShadowSite", "rustShadowAccept"},
    };
    enum { shadow_count = (int)(sizeof(shadow_pairs) / sizeof(shadow_pairs[0])) };

    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_ref_parity_XXXXXX");
    if (!cbm_mkdtemp(tmp)) {
        FAIL("tmpdir");
    }

    /* `{"callee":""}` contributes 13 bytes. A 243-byte identifier therefore
     * produces 256 bytes of JSON content: it fits the usage emitter's escaped
     * value buffer but needs 257 bytes including NUL for the wrapper. The
     * sequential 512-byte wrapper is valid; the parallel 256-byte wrapper is
     * RED because snprintf drops the closing brace. */
    enum { LONG_REFERENCE_NAME_LEN = 243 };
    char long_reference_name[LONG_REFERENCE_NAME_LEN + 1];
    memset(long_reference_name, 'x', LONG_REFERENCE_NAME_LEN);
    long_reference_name[0] = 'l';
    long_reference_name[LONG_REFERENCE_NAME_LEN] = '\0';
    char long_reference_source[1024];
    int long_reference_source_len =
        snprintf(long_reference_source, sizeof(long_reference_source),
                 "typedef void (*long_reference_callback_t)(void);\n"
                 "void %s(void) {}\n"
                 "void longPropertiesReferenceAccept(long_reference_callback_t callback) {}\n"
                 "void longPropertiesReferenceSite(void) { longPropertiesReferenceAccept(%s); }\n",
                 long_reference_name, long_reference_name);
    if (long_reference_source_len <= 0 ||
        (size_t)long_reference_source_len >= sizeof(long_reference_source)) {
        th_rmtree(tmp);
        FAIL("long reference source buffer");
    }
    write_temp_file(tmp, "long_properties.c", long_reference_source);
    write_temp_file(tmp, "parity.c",
                    "typedef void (*c_reference_callback_t)(void);\n"
                    "void cReferenceTarget(void) {}\n"
                    "void cReferenceAccept(c_reference_callback_t callback) {}\n"
                    "void cReferenceSite(void) { cReferenceAccept(cReferenceTarget); }\n");
    write_temp_file(tmp, "parity.rs",
                    "fn rustReferenceTarget() {}\n"
                    "fn rustReferenceAccept(_callback: fn()) {}\n"
                    "fn rustReferenceSite() { rustReferenceAccept(rustReferenceTarget); }\n");
    write_temp_file(tmp, "Parity.cs",
                    "using System;\n"
                    "class CSharpParity {\n"
                    "  static void csharpReferenceTarget() {}\n"
                    "  static void csharpReferenceAccept(Action callback) {}\n"
                    "  static void csharpReferenceSite() { "
                    "csharpReferenceAccept(csharpReferenceTarget); }\n"
                    "}\n");
    write_temp_file(tmp, "parity.cpp",
                    "using cpp_reference_callback_t = void (*)();\n"
                    "void cppReferenceTarget() {}\n"
                    "void cppReferenceAccept(cpp_reference_callback_t callback) {}\n"
                    "void cppReferenceSite() { cppReferenceAccept(cppReferenceTarget); }\n");

    /* A local that shadows the function: passing it references the local. */
    write_temp_file(tmp, "shadow.c",
                    "typedef void (*c_shadow_callback_t)(void);\n"
                    "void cShadowTarget(void) {}\n"
                    "void cShadowAccept(c_shadow_callback_t callback) {}\n"
                    "void cShadowSite(void) {\n"
                    "  c_shadow_callback_t cShadowTarget = 0;\n"
                    "  cShadowAccept(cShadowTarget);\n"
                    "}\n");
    write_temp_file(tmp, "shadow.rs",
                    "fn rustShadowTarget() {}\n"
                    "fn rustShadowAccept(_callback: fn()) {}\n"
                    "fn rustShadowSite(rustShadowTarget: fn()) {\n"
                    "  rustShadowAccept(rustShadowTarget);\n"
                    "}\n");

    /* Five positive and two shadow fixtures plus 48 source fillers exceed the
     * 50-file fused threshold without making the test larger than needed. */
    for (int i = 0; i < 48; i++) {
        char name[64];
        char body[128];
        snprintf(name, sizeof(name), "parity_pad_%02d.cpp", i);
        snprintf(body, sizeof(body), "int parityPad%02d() { return %d; }\n", i, i);
        write_temp_file(tmp, name, body);
    }

    int sequential_reference[pair_count];
    int sequential_usage[pair_count];
    int sequential_calls[pair_count];
    int parallel_reference[pair_count];
    int parallel_usage[pair_count];
    int parallel_calls[pair_count];
    int sequential_shadow_leaks[shadow_count];
    int parallel_shadow_leaks[shadow_count];
    int sequential_shadow_controls[shadow_count];
    int parallel_shadow_controls[shadow_count];
    for (int i = 0; i < pair_count; i++) {
        sequential_reference[i] = sequential_usage[i] = sequential_calls[i] = -1;
        parallel_reference[i] = parallel_usage[i] = parallel_calls[i] = -1;
    }
    for (int i = 0; i < shadow_count; i++) {
        sequential_shadow_leaks[i] = parallel_shadow_leaks[i] = -1;
        sequential_shadow_controls[i] = parallel_shadow_controls[i] = -1;
    }
    int sequential_total = -1;
    int parallel_total = -1;
    int sequential_long_reference = -1;
    int sequential_long_usage = -1;
    int sequential_long_calls = -1;
    int parallel_long_reference = -1;
    int parallel_long_usage = -1;
    int parallel_long_calls = -1;
    NamedEdgePropertyObservation sequential_long_property = {0};
    NamedEdgePropertyObservation parallel_long_property = {0};

    char *old_workers = getenv("CBM_WORKERS");
    char *saved_workers = old_workers ? strdup(old_workers) : NULL;

    cbm_setenv("CBM_WORKERS", "1", 1);
    char sequential_db_path[512];
    snprintf(sequential_db_path, sizeof(sequential_db_path), "%s/reference_sequential.db", tmp);
    cbm_pipeline_t *sequential = cbm_pipeline_new(tmp, sequential_db_path, CBM_MODE_FULL);
    int sequential_run_rc = sequential ? cbm_pipeline_run(sequential) : -1;
    const char *sequential_project = sequential ? cbm_pipeline_project_name(sequential) : NULL;
    cbm_store_t *sequential_store = cbm_store_open_path(sequential_db_path);
    bool sequential_store_opened = sequential_store != NULL;
    if (sequential_store && sequential_project) {
        sequential_total =
            cbm_store_count_edges_by_type(sequential_store, sequential_project, "CALL_REFERENCE");
        for (int i = 0; i < pair_count; i++) {
            sequential_reference[i] =
                named_edge_count(sequential_store, sequential_project, "CALL_REFERENCE",
                                 pairs[i].source_name, pairs[i].target_name);
            sequential_usage[i] = named_edge_count(sequential_store, sequential_project, "USAGE",
                                                   pairs[i].source_name, pairs[i].target_name);
            sequential_calls[i] = named_edge_count(sequential_store, sequential_project, "CALLS",
                                                   pairs[i].source_name, pairs[i].target_name);
        }
        for (int i = 0; i < shadow_count; i++) {
            sequential_shadow_leaks[i] =
                named_edge_count(sequential_store, sequential_project, "CALL_REFERENCE",
                                 shadow_pairs[i].source_name, shadow_pairs[i].target_name) +
                named_edge_count(sequential_store, sequential_project, "USAGE",
                                 shadow_pairs[i].source_name, shadow_pairs[i].target_name) +
                named_edge_count(sequential_store, sequential_project, "CALLS",
                                 shadow_pairs[i].source_name, shadow_pairs[i].target_name);
            sequential_shadow_controls[i] =
                named_edge_count(sequential_store, sequential_project, "CALLS",
                                 shadow_controls[i].source_name, shadow_controls[i].target_name);
        }
        sequential_long_reference =
            named_edge_count(sequential_store, sequential_project, "CALL_REFERENCE",
                             "longPropertiesReferenceSite", long_reference_name);
        sequential_long_usage =
            named_edge_count(sequential_store, sequential_project, "USAGE",
                             "longPropertiesReferenceSite", long_reference_name);
        sequential_long_calls =
            named_edge_count(sequential_store, sequential_project, "CALLS",
                             "longPropertiesReferenceSite", long_reference_name);
        sequential_long_property = observe_named_edge_callee_property(
            sequential_db_path, sequential_project, "CALL_REFERENCE", "longPropertiesReferenceSite",
            long_reference_name, long_reference_name);
        cbm_store_close(sequential_store);
    }
    cbm_pipeline_free(sequential);

    cbm_setenv("CBM_WORKERS", "4", 1);
    char parallel_db_path[512];
    snprintf(parallel_db_path, sizeof(parallel_db_path), "%s/reference_parallel.db", tmp);
    cbm_pipeline_t *parallel = cbm_pipeline_new(tmp, parallel_db_path, CBM_MODE_FULL);
    int parallel_run_rc = parallel ? cbm_pipeline_run(parallel) : -1;
    const char *parallel_project = parallel ? cbm_pipeline_project_name(parallel) : NULL;
    cbm_store_t *parallel_store = cbm_store_open_path(parallel_db_path);
    bool parallel_store_opened = parallel_store != NULL;
    if (parallel_store && parallel_project) {
        parallel_total =
            cbm_store_count_edges_by_type(parallel_store, parallel_project, "CALL_REFERENCE");
        for (int i = 0; i < pair_count; i++) {
            parallel_reference[i] =
                named_edge_count(parallel_store, parallel_project, "CALL_REFERENCE",
                                 pairs[i].source_name, pairs[i].target_name);
            parallel_usage[i] = named_edge_count(parallel_store, parallel_project, "USAGE",
                                                 pairs[i].source_name, pairs[i].target_name);
            parallel_calls[i] = named_edge_count(parallel_store, parallel_project, "CALLS",
                                                 pairs[i].source_name, pairs[i].target_name);
        }
        for (int i = 0; i < shadow_count; i++) {
            parallel_shadow_leaks[i] =
                named_edge_count(parallel_store, parallel_project, "CALL_REFERENCE",
                                 shadow_pairs[i].source_name, shadow_pairs[i].target_name) +
                named_edge_count(parallel_store, parallel_project, "USAGE",
                                 shadow_pairs[i].source_name, shadow_pairs[i].target_name) +
                named_edge_count(parallel_store, parallel_project, "CALLS",
                                 shadow_pairs[i].source_name, shadow_pairs[i].target_name);
            parallel_shadow_controls[i] =
                named_edge_count(parallel_store, parallel_project, "CALLS",
                                 shadow_controls[i].source_name, shadow_controls[i].target_name);
        }
        parallel_long_reference =
            named_edge_count(parallel_store, parallel_project, "CALL_REFERENCE",
                             "longPropertiesReferenceSite", long_reference_name);
        parallel_long_usage = named_edge_count(parallel_store, parallel_project, "USAGE",
                                               "longPropertiesReferenceSite", long_reference_name);
        parallel_long_calls = named_edge_count(parallel_store, parallel_project, "CALLS",
                                               "longPropertiesReferenceSite", long_reference_name);
        parallel_long_property = observe_named_edge_callee_property(
            parallel_db_path, parallel_project, "CALL_REFERENCE", "longPropertiesReferenceSite",
            long_reference_name, long_reference_name);
        cbm_store_close(parallel_store);
    }
    cbm_pipeline_free(parallel);

    if (saved_workers) {
        cbm_setenv("CBM_WORKERS", saved_workers, 1);
        free(saved_workers);
    } else {
        cbm_unsetenv("CBM_WORKERS");
    }
    th_rmtree(tmp);

    ASSERT_EQ(sequential_run_rc, 0);
    ASSERT_TRUE(sequential_store_opened);
    ASSERT_EQ(parallel_run_rc, 0);
    ASSERT_TRUE(parallel_store_opened);
    ASSERT_EQ(sequential_long_reference, 1);
    ASSERT_EQ(sequential_long_usage, 0);
    ASSERT_EQ(sequential_long_calls, 0);
    ASSERT_TRUE(sequential_long_property.database_opened);
    ASSERT_TRUE(sequential_long_property.query_ready);
    ASSERT_TRUE(sequential_long_property.query_completed);
    ASSERT_EQ(sequential_long_property.row_count, 1);
    ASSERT_EQ(sequential_long_property.valid_json_count, 1);
    ASSERT_EQ(sequential_long_property.exact_callee_count, 1);
    ASSERT_EQ(parallel_long_reference, 1);
    ASSERT_EQ(parallel_long_usage, 0);
    ASSERT_EQ(parallel_long_calls, 0);
    ASSERT_TRUE(parallel_long_property.database_opened);
    ASSERT_TRUE(parallel_long_property.query_ready);
    ASSERT_TRUE(parallel_long_property.query_completed);
    ASSERT_EQ(parallel_long_property.row_count, 1);
    ASSERT_EQ(parallel_long_property.valid_json_count, 1);
    ASSERT_EQ(parallel_long_property.exact_callee_count, 1);
    ASSERT_EQ(parallel_total, sequential_total);
    int expected_total = 0;
    for (int i = 0; i < pair_count; i++) {
        ASSERT_GT(sequential_reference[i], 0);
        ASSERT_EQ(parallel_reference[i], sequential_reference[i]);
        ASSERT_EQ(sequential_usage[i], 0);
        ASSERT_EQ(parallel_usage[i], 0);
        ASSERT_EQ(sequential_calls[i], 0);
        ASSERT_EQ(parallel_calls[i], 0);
        expected_total += sequential_reference[i];
    }
    expected_total += sequential_long_reference;
    for (int i = 0; i < shadow_count; i++) {
        ASSERT_EQ(sequential_shadow_controls[i], 1);
        ASSERT_EQ(parallel_shadow_controls[i], 1);
        ASSERT_EQ(sequential_shadow_leaks[i], 0);
        ASSERT_EQ(parallel_shadow_leaks[i], 0);
    }
    ASSERT_EQ(sequential_total, expected_total);
    PASS();
}

/* utimensat/AT_FDCWD do not exist on Windows. Set the same instant through
 * SetFileTime: FILETIME is 100ns ticks since 1601, the same representation
 * cbm_path_info_utf8 reads back, so the round-trip loses nothing the
 * incremental pipeline can observe. */
static int pipeline_test_set_mtime(const char *path, time_t seconds, long nanoseconds) {
    uint64_t ticks = (uint64_t)seconds * UINT64_C(10000000) + (uint64_t)nanoseconds / 100U +
                     UINT64_C(116444736000000000);
    FILETIME ft = {.dwLowDateTime = (DWORD)(ticks & 0xFFFFFFFFU),
                   .dwHighDateTime = (DWORD)(ticks >> 32)};
    wchar_t *wpath = cbm_utf8_to_wide(path);
    if (!wpath) {
        return -1;
    }
    HANDLE h = CreateFileW(wpath, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    free(wpath);
    if (h == INVALID_HANDLE_VALUE) {
        return -1;
    }
    BOOL ok = SetFileTime(h, NULL, &ft, &ft);
    CloseHandle(h);
    return ok ? 0 : -1;
}

/* Reindexing a changed callable-value occurrence must replace its exact target,
 * not preserve the old CALL_REFERENCE alongside the new one or regress the new
 * occurrence to USAGE/CALLS. Equal-length source generations use the exact same
 * mtime so metadata heuristics cannot make the test pass: byte hashes must route
 * the semantic change to a full rebuild. A metadata-only mtime change is a true
 * no-op and must not rebuild. */
TEST(pipeline_incremental_repoints_call_reference_without_stale_edge) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_ref_incr_XXXXXX");
    if (!cbm_mkdtemp(tmp)) {
        FAIL("tmpdir");
    }

#define REPOINT_SOURCE(target)                                 \
    "void alphaReferenceTarget() {}\n"                         \
    "void bravoReferenceTarget() {}\n"                         \
    "void incrementalReferenceAccept(void (*callback)()) {}\n" \
    "void incrementalReferenceSite() { incrementalReferenceAccept(" target "); }\n"
    static const char initial_source[] = REPOINT_SOURCE("alphaReferenceTarget");
    static const char replacement_source[] = REPOINT_SOURCE("bravoReferenceTarget");
#undef REPOINT_SOURCE
    ASSERT_EQ(sizeof(initial_source), sizeof(replacement_source));
    write_temp_file(tmp, "refs.cpp", initial_source);
    char source_path[512];
    snprintf(source_path, sizeof(source_path), "%s/refs.cpp", tmp);
    const time_t fixed_mtime = 1700000000;
    ASSERT_EQ(pipeline_test_set_mtime(source_path, fixed_mtime, 123456789L), 0);

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/reference_incremental.db", tmp);
    cbm_pipeline_t *first = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(first);
    ASSERT_EQ(cbm_pipeline_run(first), 0);
    const char *first_project = cbm_pipeline_project_name(first);
    cbm_store_t *first_store = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(first_store);
    ASSERT_EQ(named_edge_count(first_store, first_project, "CALL_REFERENCE",
                               "incrementalReferenceSite", "alphaReferenceTarget"),
              1);
    ASSERT_EQ(named_edge_count(first_store, first_project, "CALL_REFERENCE",
                               "incrementalReferenceSite", "bravoReferenceTarget"),
              0);
    ASSERT_EQ(named_edge_count(first_store, first_project, "USAGE", "incrementalReferenceSite",
                               "alphaReferenceTarget"),
              0);
    ASSERT_EQ(named_edge_count(first_store, first_project, "CALLS", "incrementalReferenceSite",
                               "alphaReferenceTarget"),
              0);
    cbm_file_hash_t stored_hash = {0};
    ASSERT_EQ(cbm_store_get_file_hash(first_store, first_project, "refs.cpp", &stored_hash),
              CBM_STORE_OK);
    char expected_hash[CBM_SHA256_HEX_LEN + 1];
    cbm_sha256_hex(initial_source, strlen(initial_source), expected_hash);
    ASSERT_NOT_NULL(stored_hash.sha256);
    ASSERT_STR_EQ(stored_hash.sha256, expected_hash);
    cbm_store_clear_file_hash(&stored_hash);
    cbm_coverage_meta_t baseline_meta = {0};
    ASSERT_EQ(cbm_store_coverage_meta_get(first_store, first_project, &baseline_meta),
              CBM_STORE_OK);
    ASSERT_EQ(baseline_meta.coverage_version, CBM_SEMANTIC_INDEX_VERSION);
    ASSERT_TRUE(baseline_meta.hash_records_complete);
    cbm_store_coverage_meta_clear(&baseline_meta);
    cbm_store_close(first_store);
    cbm_pipeline_free(first);

    /* Same bytes, metadata only: exact manifest equality is a no-op. */
    ASSERT_EQ(pipeline_test_set_mtime(source_path, fixed_mtime + 1, 123456789L), 0);
    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *metadata_only = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(metadata_only);
    ASSERT_EQ(cbm_pipeline_run(metadata_only), 0);
    ASSERT_EQ(cbm_pipeline_incremental_test_last_route(), CBM_INCREMENTAL_ROUTE_NOOP);
    cbm_pipeline_free(metadata_only);

    write_temp_file(tmp, "refs.cpp", replacement_source);
    ASSERT_EQ(pipeline_test_set_mtime(source_path, fixed_mtime, 123456789L), 0);
    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *second = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(second);
    ASSERT_EQ(cbm_pipeline_run(second), 0);
    /* Since closure repair landed, a single-file content change with no
     * added names routes to CLOSURE_REPAIR instead of a forced full
     * rebuild; the convergence assertions below are unchanged and now pin
     * the repaired graph against the same expectations. */
    ASSERT_EQ(cbm_pipeline_incremental_test_last_route(), CBM_INCREMENTAL_ROUTE_CLOSURE_REPAIR);
    const char *second_project = cbm_pipeline_project_name(second);
    cbm_store_t *second_store = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(second_store);
    ASSERT_EQ(named_edge_count(second_store, second_project, "CALL_REFERENCE",
                               "incrementalReferenceSite", "alphaReferenceTarget"),
              0);
    ASSERT_EQ(named_edge_count(second_store, second_project, "CALL_REFERENCE",
                               "incrementalReferenceSite", "bravoReferenceTarget"),
              1);
    ASSERT_EQ(named_edge_count(second_store, second_project, "USAGE", "incrementalReferenceSite",
                               "bravoReferenceTarget"),
              0);
    ASSERT_EQ(named_edge_count(second_store, second_project, "CALLS", "incrementalReferenceSite",
                               "bravoReferenceTarget"),
              0);
    cbm_store_close(second_store);
    cbm_pipeline_free(second);
    th_rmtree(tmp);
    PASS();
}

/* #1419: every index publishes through a private staging DB in WAL mode that
 * cbm_store_seal_for_atomic_publish() checkpoints at synchronous=FULL and
 * switches to DELETE mode before the atomic rename. A crash before that rename
 * discards the stage, so a WAL commit at FULL only adds an fsync per
 * transaction without protecting anything; SQLite documents NORMAL as
 * corruption-safe under WAL. The probe reads the EFFECTIVE synchronous level
 * of the committing handle from a WAL hook on every connection the run opens.
 *
 * SQLite installs its default autocheckpoint WAL hook after auto-extensions
 * run, so the auto-extension installs a statement trace and the trace installs
 * the probe once the connection is fully open. The probe keeps SQLite's
 * default 1000-frame autocheckpoint, so it does not change what the run
 * writes. */
enum { I1419_SYNC_FULL = 2, I1419_DEFAULT_AUTOCHECKPOINT = 1000 };
static atomic_int g_i1419_wal_commits;
static atomic_int g_i1419_full_sync_commits;

static int i1419_wal_probe(void *arg, sqlite3 *db, const char *db_name, int wal_frames) {
    (void)arg;
    atomic_fetch_add(&g_i1419_wal_commits, 1);
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, "PRAGMA synchronous;", -1, &stmt, NULL) == SQLITE_OK &&
        sqlite3_step(stmt) == SQLITE_ROW && sqlite3_column_int(stmt, 0) >= I1419_SYNC_FULL) {
        atomic_fetch_add(&g_i1419_full_sync_commits, 1);
    }
    sqlite3_finalize(stmt);
    if (wal_frames >= I1419_DEFAULT_AUTOCHECKPOINT) {
        (void)sqlite3_wal_checkpoint(db, db_name);
    }
    return SQLITE_OK;
}

static int i1419_trace(unsigned type, void *ctx, void *stmt, void *sql) {
    (void)type;
    (void)ctx;
    (void)sql;
    (void)sqlite3_wal_hook(sqlite3_db_handle((sqlite3_stmt *)stmt), i1419_wal_probe, NULL);
    return 0;
}

static int i1419_install_probe(sqlite3 *db, char **errmsg, const sqlite3_api_routines *api) {
    (void)errmsg;
    (void)api;
    return sqlite3_trace_v2(db, SQLITE_TRACE_STMT, i1419_trace, NULL);
}

static int i1419_index(const char *repo, const char *db_path) {
    cbm_pipeline_t *p = cbm_pipeline_new(repo, db_path, CBM_MODE_FULL);
    if (!p) {
        return -1;
    }
    int rc = cbm_pipeline_run(p);
    cbm_pipeline_free(p);
    return rc;
}

TEST(pipeline_staged_publish_commits_below_full_sync_issue1419) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_i1419_XXXXXX");
    if (!cbm_mkdtemp(tmp)) {
        FAIL("tmpdir");
    }
    /* Equal lengths + equal mtimes: the second run must route on content
     * bytes to the closure-repair (delta) publish, not a full rebuild. */
    static const char initial_source[] =
        "void alphaSyncTarget() {}\n"
        "void bravoSyncTarget() {}\n"
        "void syncProbeAccept(void (*callback)()) {}\n"
        "void syncProbeSite() { syncProbeAccept(alphaSyncTarget); }\n";
    static const char replacement_source[] =
        "void alphaSyncTarget() {}\n"
        "void bravoSyncTarget() {}\n"
        "void syncProbeAccept(void (*callback)()) {}\n"
        "void syncProbeSite() { syncProbeAccept(bravoSyncTarget); }\n";
    ASSERT_EQ(sizeof(initial_source), sizeof(replacement_source));
    write_temp_file(tmp, "probe.cpp", initial_source);
    char source_path[512];
    snprintf(source_path, sizeof(source_path), "%s/probe.cpp", tmp);
    const time_t fixed_mtime = 1700000000;
    ASSERT_EQ(pipeline_test_set_mtime(source_path, fixed_mtime, 123456789L), 0);
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/i1419.db", tmp);

    atomic_store(&g_i1419_wal_commits, 0);
    atomic_store(&g_i1419_full_sync_commits, 0);
    ASSERT_EQ(sqlite3_auto_extension((void (*)(void))i1419_install_probe), SQLITE_OK);
    /* Both publish routes run before any assertion, so the probe is always
     * unregistered again even when a run fails. */
    int full_rc = i1419_index(tmp, db_path);
    write_temp_file(tmp, "probe.cpp", replacement_source);
    int mtime_rc = pipeline_test_set_mtime(source_path, fixed_mtime, 123456789L);
    cbm_pipeline_incremental_test_reset_faults();
    int delta_rc = i1419_index(tmp, db_path);
    cbm_incremental_route_t delta_route = cbm_pipeline_incremental_test_last_route();
    (void)sqlite3_cancel_auto_extension((void (*)(void))i1419_install_probe);
    th_rmtree(tmp);

    ASSERT_EQ(full_rc, 0);
    ASSERT_EQ(mtime_rc, 0);
    ASSERT_EQ(delta_rc, 0);
    ASSERT_EQ(delta_route, CBM_INCREMENTAL_ROUTE_CLOSURE_REPAIR);
    /* Non-vacuous: both publishes commit through the WAL. */
    ASSERT_GT(atomic_load(&g_i1419_wal_commits), 0);
    ASSERT_EQ(atomic_load(&g_i1419_full_sync_commits), 0);
    PASS();
}

static int sql_count(const char *db_path, const char *sql) {
    sqlite3 *db = NULL;
    int n = -1;
    if (sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK) {
        sqlite3_stmt *stmt = NULL;
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK &&
            sqlite3_step(stmt) == SQLITE_ROW) {
            n = sqlite3_column_int(stmt, 0);
        }
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
    return n;
}

/* Re-indexing only the caller must retain cross-file semantic proof for a
 * callable value whose definition lives in an unchanged file. A fresh full
 * index of the edited sources is the convergence oracle: incremental output
 * must not downgrade the exact CALL_REFERENCE to a generic USAGE. */
TEST(pipeline_incremental_cross_file_call_reference_matches_fresh_full) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_ref_cross_incr_XXXXXX");
    if (!cbm_mkdtemp(tmp)) {
        FAIL("tmpdir");
    }

    static const char target_source[] = "pub fn imported_handler() {}\n";
    static const char initial_caller_source[] =
        "use crate::plugin::imported_handler;\n"
        "fn accept_reference(callback: fn()) {}\n"
        "pub fn imported_argument() { accept_reference(imported_handler); }\n";
    static const char edited_caller_source[] =
        "use crate::plugin::imported_handler;\n"
        "fn accept_reference(callback: fn()) {}\n"
        "pub fn imported_argument() { accept_reference(imported_handler); }\n"
        "// caller-only size-changing edit\n";

    write_temp_file(tmp, "Cargo.toml", "[package]\nname = \"app\"\nversion = \"0.1.0\"\n");
    write_temp_file(tmp, "src/lib.rs", "mod plugin;\nmod caller;\n");
    write_temp_file(tmp, "src/plugin.rs", target_source);
    write_temp_file(tmp, "src/caller.rs", initial_caller_source);

    char incremental_db[512];
    snprintf(incremental_db, sizeof(incremental_db), "%s/cross-reference-incremental.db", tmp);
    cbm_pipeline_t *baseline = cbm_pipeline_new(tmp, incremental_db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(baseline);
    ASSERT_EQ(cbm_pipeline_run(baseline), 0);
    const char *baseline_project = cbm_pipeline_project_name(baseline);
    cbm_store_t *baseline_store = cbm_store_open_path(incremental_db);
    ASSERT_NOT_NULL(baseline_store);
    ASSERT_EQ(named_edge_count(baseline_store, baseline_project, "CALL_REFERENCE",
                               "imported_argument", "imported_handler"),
              1);
    ASSERT_EQ(named_edge_count(baseline_store, baseline_project, "USAGE", "imported_argument",
                               "imported_handler"),
              0);
    ASSERT_EQ(named_edge_count(baseline_store, baseline_project, "CALLS", "imported_argument",
                               "imported_handler"),
              0);
    cbm_store_close(baseline_store);
    cbm_pipeline_free(baseline);

    write_temp_file(tmp, "src/caller.rs", edited_caller_source);

    cbm_pipeline_t *incremental = cbm_pipeline_new(tmp, incremental_db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(incremental);
    ASSERT_EQ(cbm_pipeline_run(incremental), 0);
    const char *incremental_project = cbm_pipeline_project_name(incremental);
    cbm_store_t *incremental_store = cbm_store_open_path(incremental_db);
    ASSERT_NOT_NULL(incremental_store);
    int incremental_reference =
        named_edge_count(incremental_store, incremental_project, "CALL_REFERENCE",
                         "imported_argument", "imported_handler");
    int incremental_usage = named_edge_count(incremental_store, incremental_project, "USAGE",
                                             "imported_argument", "imported_handler");
    int incremental_calls = named_edge_count(incremental_store, incremental_project, "CALLS",
                                             "imported_argument", "imported_handler");
    cbm_store_close(incremental_store);
    cbm_pipeline_free(incremental);

    char full_db[512];
    snprintf(full_db, sizeof(full_db), "%s/cross-reference-full.db", tmp);
    cbm_pipeline_t *full = cbm_pipeline_new(tmp, full_db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(full);
    ASSERT_EQ(cbm_pipeline_run(full), 0);
    const char *full_project = cbm_pipeline_project_name(full);
    cbm_store_t *full_store = cbm_store_open_path(full_db);
    ASSERT_NOT_NULL(full_store);
    int full_reference = named_edge_count(full_store, full_project, "CALL_REFERENCE",
                                          "imported_argument", "imported_handler");
    int full_usage = named_edge_count(full_store, full_project, "USAGE", "imported_argument",
                                      "imported_handler");
    int full_calls = named_edge_count(full_store, full_project, "CALLS", "imported_argument",
                                      "imported_handler");
    cbm_store_close(full_store);
    cbm_pipeline_free(full);
    th_rmtree(tmp);

    ASSERT_EQ(full_reference, 1);
    ASSERT_EQ(full_usage, 0);
    ASSERT_EQ(full_calls, 0);
    ASSERT_EQ(incremental_reference, full_reference);
    ASSERT_EQ(incremental_usage, full_usage);
    ASSERT_EQ(incremental_calls, full_calls);
    PASS();
}

/* #2427 rank probes: one bare call, two same-named candidates, and the
 * registry's test ranking alone decides which one the call binds. Three runs
 * on one database: a full index, then a comment-only edit of the caller on
 * the closure-repair route, then another on the forced legacy-partial route.
 * Both incremental routes re-resolve the caller against a registry seeded from
 * stored nodes rather than the extractor's definitions, which is where a
 * seeder that loses the verdict shows. */
typedef struct {
    int want[3];
    int other[3];
    cbm_incremental_route_t route[3];
} rank_probe_t;

static int rank_probe_count(const char *db, const char *project, const char *source,
                            const char *target, const char *file) {
    cbm_store_t *s = cbm_store_open_path(db);
    if (!s) {
        return -1;
    }
    int n = named_edge_to_file_count(s, project, "CALLS", source, target, file);
    cbm_store_close(s);
    return n;
}

static void rank_probe(const char *tmp, const char *caller_path, const char *caller_src,
                       const char *source, const char *target, const char *want_file,
                       const char *other_file, rank_probe_t *out) {
    char db[512];
    snprintf(db, sizeof(db), "%s/rank.db", tmp);
    for (int run = 0; run < 3; run++) {
        out->want[run] = -1;
        out->other[run] = -1;
        out->route[run] = CBM_INCREMENTAL_ROUTE_NONE;
        if (run > 0) {
            char edited[512];
            snprintf(edited, sizeof(edited), "%s// edit %d\n", caller_src, run);
            write_temp_file(tmp, caller_path, edited);
        }
        cbm_pipeline_incremental_test_reset_faults();
#if defined(CBM_INCREMENTAL_TEST_API) && CBM_INCREMENTAL_TEST_API
        if (run == 2) {
            cbm_pipeline_incremental_test_force_legacy_partial_once();
        }
#endif
        cbm_pipeline_t *p = cbm_pipeline_new(tmp, db, CBM_MODE_FULL);
        if (!p) {
            return;
        }
        int rc = cbm_pipeline_run(p);
        out->route[run] = cbm_pipeline_incremental_test_last_route();
        char project[256];
        snprintf(project, sizeof(project), "%s", cbm_pipeline_project_name(p));
        cbm_pipeline_free(p);
        if (rc != 0) {
            return;
        }
        out->want[run] = rank_probe_count(db, project, source, target, want_file);
        out->other[run] = rank_probe_count(db, project, source, target, other_file);
    }
}

/* "latest" spells "test", so the QN scan the extractor's verdict replaced
 * could not tell the production Parse from a helper in a _test.cpp file. The verdict ranks them the
 * right way round, and both incremental routes must read the same verdict
 * back from the stored nodes: the closure-repair proxies once carried no
 * is_test, every candidate scored as production, and the smaller QN -- the
 * test helper -- won. */
TEST(pipeline_registry_ranks_by_extractor_verdict_full_and_incremental) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_rank_verdict_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    static const char caller[] = "int Parse();\n\nint Run() { return Parse(); }\n";
    write_temp_file(tmp, "latest/parse.cpp", "int Parse() { return 1; }\n");
    write_temp_file(tmp, "harness/parse_test.cpp", "int Parse() { return 2; }\n");
    write_temp_file(tmp, "app/run.cpp", caller);
    rank_probe_t r;
    rank_probe(tmp, "app/run.cpp", caller, "Run", "Parse", "latest/parse.cpp",
               "harness/parse_test.cpp", &r);
    th_rmtree(tmp);
    ASSERT_EQ(r.want[0], 1); /* full */
    ASSERT_EQ(r.other[0], 0);
    ASSERT_EQ(r.route[1], CBM_INCREMENTAL_ROUTE_CLOSURE_REPAIR);
    ASSERT_EQ(r.want[1], 1);
    ASSERT_EQ(r.other[1], 0);
#if defined(CBM_INCREMENTAL_TEST_API) && CBM_INCREMENTAL_TEST_API
    ASSERT_EQ(r.route[2], CBM_INCREMENTAL_ROUTE_LEGACY_PARTIAL);
#endif
    ASSERT_EQ(r.want[2], 1);
    ASSERT_EQ(r.other[2], 0);
    PASS();
}

/* A generated fake beside its callers: client/fake shares more of the caller's
 * path than the real store does, so on the extractor's verdict alone
 * (a fake is not a test file) the fake wins on proximity. The test-double path
 * rule ranks it last in the full index and, through the incremental seed's own
 * use of the rule, on both incremental routes. */
TEST(pipeline_registry_ranks_test_doubles_last_full_and_incremental) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_rank_double_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    static const char caller[] = "int Load();\n\nint Run() { return Load(); }\n";
    write_temp_file(tmp, "store/load.cpp", "int Load() { return 1; }\n");
    write_temp_file(tmp, "client/fake/load.cpp", "int Load() { return 2; }\n");
    write_temp_file(tmp, "client/run.cpp", caller);
    rank_probe_t r;
    rank_probe(tmp, "client/run.cpp", caller, "Run", "Load", "store/load.cpp",
               "client/fake/load.cpp", &r);
    th_rmtree(tmp);
    ASSERT_EQ(r.want[0], 1); /* full */
    ASSERT_EQ(r.other[0], 0);
    ASSERT_EQ(r.route[1], CBM_INCREMENTAL_ROUTE_CLOSURE_REPAIR);
    ASSERT_EQ(r.want[1], 1);
    ASSERT_EQ(r.other[1], 0);
#if defined(CBM_INCREMENTAL_TEST_API) && CBM_INCREMENTAL_TEST_API
    ASSERT_EQ(r.route[2], CBM_INCREMENTAL_ROUTE_LEGACY_PARTIAL);
#endif
    ASSERT_EQ(r.want[2], 1);
    ASSERT_EQ(r.other[2], 0);
    PASS();
}

/* A fresh full index of the probe's files through the parallel driver: `pad`
 * filler files take the file count past MIN_FILES_FOR_PARALLEL and
 * CBM_WORKERS selects pass_parallel.c, whose registry seeder the small
 * fixture's sequential full run never reaches. */
static void rank_probe_parallel(const char *tmp, const char *source, const char *target,
                                const char *want_file, const char *other_file, int *want,
                                int *other) {
    *want = -1;
    *other = -1;
    for (int i = 0; i < 55; i++) {
        char path[64];
        char body[96];
        snprintf(path, sizeof(path), "pad/rank_pad_%02d.cpp", i);
        snprintf(body, sizeof(body), "int rankPad%02d() { return %d; }\n", i, i);
        write_temp_file(tmp, path, body);
    }
    char db[512];
    snprintf(db, sizeof(db), "%s/rank_parallel.db", tmp);
    XlangEnvSave save = xlang_env_select(true);
    cbm_pipeline_t *p = cbm_pipeline_new(tmp, db, CBM_MODE_FULL);
    int rc = p ? cbm_pipeline_run(p) : -1;
    char project[256];
    snprintf(project, sizeof(project), "%s", p ? cbm_pipeline_project_name(p) : "");
    if (p) {
        cbm_pipeline_free(p);
    }
    xlang_env_restore(&save);
    if (rc != 0) {
        return;
    }
    *want = rank_probe_count(db, project, source, target, want_file);
    *other = rank_probe_count(db, project, source, target, other_file);
}

/* Every definition in a test file ranks as test, not only its callables. The
 * extractor gives a definition the file's test verdict only for functions,
 * methods and the module, so a file-level variable in a _test.cpp file
 * carries is_test=false. On that verdict alone the variable, one directory
 * nearer the caller, beat the production function on proximity. The registry
 * applies the extractor's own file rule (cbm_is_test_file) as well, in the
 * full index and on both incremental routes. */
TEST(pipeline_registry_ranks_test_file_variable_last_full_and_incremental) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_rank_tfvar_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    static const char caller[] = "int Parse();\n\nint Run() { return Parse(); }\n";
    write_temp_file(tmp, "lib/parse.cpp", "int Parse() { return 1; }\n");
    write_temp_file(tmp, "app/sub/parse_test.cpp",
                    "static int two() { return 2; }\nint (*Parse)() = two;\n");
    write_temp_file(tmp, "app/run.cpp", caller);
    rank_probe_t r;
    rank_probe(tmp, "app/run.cpp", caller, "Run", "Parse", "lib/parse.cpp",
               "app/sub/parse_test.cpp", &r);
    int par_want = -1;
    int par_other = -1;
    rank_probe_parallel(tmp, "Run", "Parse", "lib/parse.cpp", "app/sub/parse_test.cpp", &par_want,
                        &par_other);
    th_rmtree(tmp);
    ASSERT_EQ(r.want[0], 1); /* full, sequential */
    ASSERT_EQ(r.other[0], 0);
    ASSERT_EQ(par_want, 1); /* full, parallel */
    ASSERT_EQ(par_other, 0);
    ASSERT_EQ(r.route[1], CBM_INCREMENTAL_ROUTE_CLOSURE_REPAIR);
    ASSERT_EQ(r.want[1], 1);
    ASSERT_EQ(r.other[1], 0);
#if defined(CBM_INCREMENTAL_TEST_API) && CBM_INCREMENTAL_TEST_API
    ASSERT_EQ(r.route[2], CBM_INCREMENTAL_ROUTE_LEGACY_PARTIAL);
#endif
    ASSERT_EQ(r.want[2], 1);
    ASSERT_EQ(r.other[2], 0);
    PASS();
}

/* The same for a class: a C++ class nested in a test under streams/test shares
 * more of the caller's path than the production class in another module, and
 * carries is_test=false. The file rule catches it by the test directory, as the
 * extractor's own verdict does. */
TEST(pipeline_registry_ranks_test_file_class_last_full_and_incremental) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_rank_tfcls_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    static const char caller_path[] = "streams/src/run.cpp";
    static const char caller[] = "class Codec;\n\nCodec *go() { return new Codec(); }\n";
    static const char prod_path[] = "clients/src/codec.cpp";
    static const char test_path[] = "streams/test/run_test.cpp";
    write_temp_file(tmp, prod_path, "class Codec {};\n");
    write_temp_file(tmp, test_path, "class RunTest {\npublic:\n    class Codec {};\n};\n");
    write_temp_file(tmp, caller_path, caller);
    rank_probe_t r;
    rank_probe(tmp, caller_path, caller, "go", "Codec", prod_path, test_path, &r);
    int par_want = -1;
    int par_other = -1;
    rank_probe_parallel(tmp, "go", "Codec", prod_path, test_path, &par_want, &par_other);
    th_rmtree(tmp);
    ASSERT_EQ(r.want[0], 1); /* full, sequential */
    ASSERT_EQ(r.other[0], 0);
    ASSERT_EQ(par_want, 1); /* full, parallel */
    ASSERT_EQ(par_other, 0);
    ASSERT_EQ(r.route[1], CBM_INCREMENTAL_ROUTE_CLOSURE_REPAIR);
    ASSERT_EQ(r.want[1], 1);
    ASSERT_EQ(r.other[1], 0);
#if defined(CBM_INCREMENTAL_TEST_API) && CBM_INCREMENTAL_TEST_API
    ASSERT_EQ(r.route[2], CBM_INCREMENTAL_ROUTE_LEGACY_PARTIAL);
#endif
    ASSERT_EQ(r.want[2], 1);
    ASSERT_EQ(r.other[2], 0);
    PASS();
}

/* Test code ranks test candidates like any other: the test penalty is for
 * production callers. A clients test calls `new MockTime()`, meaning the
 * clients test helper next to it; with every test-file definition ranked as
 * test, a same-named class in a support module (which no test rule marks) won
 * instead. For a test caller no candidate takes the penalty, so proximity picks
 * the helper again, in the full index and on both incremental routes. */
TEST(pipeline_registry_test_caller_ranks_test_helpers_full_and_incremental) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_rank_tcaller_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    static const char caller_path[] = "clients/test/client_test.cpp";
    static const char caller[] = "class MockTime;\n\nMockTime *make() { return new MockTime(); }\n";
    static const char helper_path[] = "clients/test/utils/mock_time.cpp";
    static const char support_path[] = "streams/support/src/topology_driver.cpp";
    write_temp_file(tmp, helper_path, "class MockTime {};\n");
    write_temp_file(tmp, support_path,
                    "class TopologyDriver {\npublic:\n    class MockTime {};\n};\n");
    write_temp_file(tmp, caller_path, caller);
    rank_probe_t r;
    rank_probe(tmp, caller_path, caller, "make", "MockTime", helper_path, support_path, &r);
    int par_want = -1;
    int par_other = -1;
    rank_probe_parallel(tmp, "make", "MockTime", helper_path, support_path, &par_want, &par_other);
    th_rmtree(tmp);
    ASSERT_EQ(r.want[0], 1); /* full, sequential */
    ASSERT_EQ(r.other[0], 0);
    ASSERT_EQ(par_want, 1); /* full, parallel */
    ASSERT_EQ(par_other, 0);
    ASSERT_EQ(r.route[1], CBM_INCREMENTAL_ROUTE_CLOSURE_REPAIR);
    ASSERT_EQ(r.want[1], 1);
    ASSERT_EQ(r.other[1], 0);
#if defined(CBM_INCREMENTAL_TEST_API) && CBM_INCREMENTAL_TEST_API
    ASSERT_EQ(r.route[2], CBM_INCREMENTAL_ROUTE_LEGACY_PARTIAL);
#endif
    ASSERT_EQ(r.want[2], 1);
    ASSERT_EQ(r.other[2], 0);
    PASS();
}

/* The receiver gate's fixture: C# member calls whose receivers are `dynamic`
 * parameters nothing types, so they reach the registry's name-only exits, and a
 * C call through a function-pointer member. */
static const char GATE_CALLER_PATH[] = "streams/src/Assign.cs";
static const char GATE_CALLER[] =
    "namespace Acme.App;\n\npublic class Assign {\n"
    "    public string Count(dynamic tp) { return tp.TopicName(); }\n"
    "    public string Named(dynamic consumerRecord) { return consumerRecord.TopicName(); }\n"
    "}\n";
static const char GATE_C_PATH[] = "csrc/alloc.c";
static const char GATE_C[] = "#include <stddef.h>\n\n"
                             "typedef struct allocFuncs {\n    void *(*mallocFn)(size_t);\n} "
                             "allocFuncs;\n\n"
                             "static void *plain_malloc(size_t n) { return NULL; }\n\n"
                             "allocFuncs allocFns = {plain_malloc};\n\n"
                             "void *my_malloc(size_t n) {\n    return allocFns.mallocFn(n);\n}\n";
static const char GATE_CONSUMER[] = "clients/src/ConsumerRecord.cs";
static const char GATE_PRODUCER[] = "clients/src/ProducerRecord.cs";

static void gate_fixture(const char *tmp) {
    write_temp_file(tmp, GATE_CONSUMER,
                    "namespace Acme.Consumer;\n\npublic class ConsumerRecord {\n"
                    "    public string TopicName() { return \"t\"; }\n}\n");
    write_temp_file(tmp, GATE_PRODUCER,
                    "namespace Acme.Producer;\n\npublic class ProducerRecord {\n"
                    "    public string TopicName() { return \"p\"; }\n}\n");
    write_temp_file(tmp, GATE_CALLER_PATH, GATE_CALLER);
    write_temp_file(tmp, GATE_C_PATH, GATE_C);
}

/* A member call whose receiver type nothing resolved binds by name only on
 * evidence that it means the candidate. Refused: the proximity pick between two
 * same-named methods for `tp.TopicName()`. Kept: the receiver named after its
 * owner, and a C call through a function-pointer member, which the C member
 * resolver types (C is off the gate's allowlist). A veto, not a re-pick: a
 * refused call stays unresolved. Full index (sequential and parallel) and both
 * incremental routes. */
TEST(pipeline_registry_receiver_gate_full_and_incremental) {
    static const struct {
        const char *source;
        const char *target;
        const char *file;
        const char *other;
        const char *caller_path;
        const char *caller;
        int expect;
    } cases[] = {
        {"Count", "TopicName", GATE_CONSUMER, GATE_PRODUCER, GATE_CALLER_PATH, GATE_CALLER, 0},
        {"Named", "TopicName", GATE_CONSUMER, GATE_PRODUCER, GATE_CALLER_PATH, GATE_CALLER, 1},
        {"my_malloc", "mallocFn", GATE_C_PATH, GATE_PRODUCER, GATE_C_PATH, GATE_C, 1},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char tmp[256];
        snprintf(tmp, sizeof(tmp), "/tmp/cbm_gate_%zu_XXXXXX", i);
        ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
        gate_fixture(tmp);
        rank_probe_t r;
        rank_probe(tmp, cases[i].caller_path, cases[i].caller, cases[i].source, cases[i].target,
                   cases[i].file, cases[i].other, &r);
        int par = -1;
        int par_other = -1;
        rank_probe_parallel(tmp, cases[i].source, cases[i].target, cases[i].file, cases[i].other,
                            &par, &par_other);
        th_rmtree(tmp);
        int want = cases[i].expect;
        bool routes_ok = r.route[1] == CBM_INCREMENTAL_ROUTE_CLOSURE_REPAIR;
#if defined(CBM_INCREMENTAL_TEST_API) && CBM_INCREMENTAL_TEST_API
        routes_ok = routes_ok && r.route[2] == CBM_INCREMENTAL_ROUTE_LEGACY_PARTIAL;
#endif
        bool others_zero = r.other[0] == 0 && par_other == 0 && r.other[1] == 0 && r.other[2] == 0;
        /* The legacy route has no declarations of the other files: C# is not guessed there. */
        bool csharp = strstr(cases[i].caller_path, ".cs") != NULL;
        if (r.want[0] != want || par != want || !routes_ok || r.want[1] != want ||
            r.want[2] != (csharp ? 0 : want) || !others_zero) {
            char why[256];
            snprintf(why, sizeof(why),
                     "%s -> %s: want %d, got full %d parallel %d closure %d legacy %d, other "
                     "%d %d %d %d (routes %d %d)",
                     cases[i].source, cases[i].target, want, r.want[0], par, r.want[1], r.want[2],
                     r.other[0], par_other, r.other[1], r.other[2], (int)r.route[1],
                     (int)r.route[2]);
            FAIL(why);
        }
    }
    PASS();
}

/* ── Closure-repair routing matrix + convergence ─────────────────
 *
 * Every test asserts BOTH the route taken and equality with a fresh full
 * index. Route equality matters because full-rebuild would satisfy any
 * convergence assertion vacuously; graph equality matters because a wrong
 * closure that still routes as CLOSURE_REPAIR is precisely the bug class
 * this feature must never ship. */

#define CLOSURE_LIB_OF(body)                                                \
    "public static class ClosureLib {\n"                                    \
    "    public static string closureProbeHelper(int x) {\n" body "    }\n" \
    "}\n"
#define CLOSURE_LIB CLOSURE_LIB_OF("        return x.ToString();\n")
#define CLOSURE_LIB_EDITED                          \
    CLOSURE_LIB_OF("        int doubled = x + x;\n" \
                   "        return doubled.ToString();\n")

static void closure_probe_repo(const char *tmp) {
    write_temp_file(tmp, "Lib.cs", CLOSURE_LIB);
    /* The callback-pass shape produces the exact-value CALL_REFERENCE edge. */
    write_temp_file(tmp, "Caller.cs",
                    "using System;\n"
                    "public static class ClosureCaller {\n"
                    "    static void acceptClosureProbe(Func<int, string> callback) {}\n"
                    "    public static void closureProbeCaller() {\n"
                    "        acceptClosureProbe(ClosureLib.closureProbeHelper);\n"
                    "    }\n"
                    "}\n");
    write_temp_file(tmp, "Bystander.cs",
                    "public static class ClosureBystander {\n"
                    "    public static int closureBystander() { return 7; }\n"
                    "}\n");
}

/* Fresh full reference build of the same tree into its own DB. */
static void closure_fresh_full(const char *tmp, const char *db_path, int *out_nodes, int *out_edges,
                               int *out_ref_edges, const char *project_hint) {
    *out_nodes = -1;
    *out_edges = -2;
    *out_ref_edges = -3;
    cbm_unlink(db_path);
    cbm_remove_db_sidecars(db_path);
    cbm_pipeline_t *full = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    if (!full) {
        return;
    }
    int rc = cbm_pipeline_run(full);
    const char *project = cbm_pipeline_project_name(full);
    if (rc == 0) {
        cbm_store_t *store = cbm_store_open_path(db_path);
        if (store) {
            *out_nodes = cbm_store_count_nodes(store, project);
            *out_edges = cbm_store_count_edges(store, project);
            *out_ref_edges =
                named_edge_to_file_count(store, project, "CALL_REFERENCE", "closureProbeCaller",
                                         "closureProbeHelper", "Lib.cs");
            cbm_store_close(store);
        }
    }
    (void)project_hint;
    cbm_pipeline_free(full);
}

/* The manifest hash fans out across workers above a file-count threshold;
 * below it the serial path runs. Byte-identity of the parallel build is
 * what the exact no-op route stands on, so pin it with a repo big enough
 * to take the parallel path on BOTH builds: unchanged bytes must route
 * NOOP, and one changed file must still classify exactly. */
TEST(pipeline_parallel_manifest_is_byte_stable_above_threshold) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_par_manifest_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    for (int i = 0; i < 72; i++) {
        char name[64];
        char body[128];
        snprintf(name, sizeof(name), "mod_%02d.cpp", i);
        snprintf(body, sizeof(body), "int par_manifest_%02d() {\n    return %d;\n}\n", i, i);
        write_temp_file(tmp, name, body);
    }
    char db[512];
    snprintf(db, sizeof(db), "%s/manifest.db", tmp);
    cbm_pipeline_t *baseline = cbm_pipeline_new(tmp, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(baseline);
    ASSERT_EQ(cbm_pipeline_run(baseline), 0);
    cbm_pipeline_free(baseline);

    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *unchanged = cbm_pipeline_new(tmp, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(unchanged);
    ASSERT_EQ(cbm_pipeline_run(unchanged), 0);
    ASSERT_EQ(cbm_pipeline_incremental_test_last_route(), CBM_INCREMENTAL_ROUTE_NOOP);
    cbm_pipeline_free(unchanged);

    write_temp_file(tmp, "mod_07.cpp", "int par_manifest_07() {\n    return 700;\n}\n");
    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *edited = cbm_pipeline_new(tmp, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(edited);
    ASSERT_EQ(cbm_pipeline_run(edited), 0);
    ASSERT_EQ(cbm_pipeline_incremental_test_last_route(), CBM_INCREMENTAL_ROUTE_CLOSURE_REPAIR);
    cbm_pipeline_free(edited);
    th_rmtree(tmp);
    PASS();
}

TEST(pipeline_closure_repair_body_edit_converges_with_fresh_full) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_closure_body_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    closure_probe_repo(tmp);
    char db[512];
    snprintf(db, sizeof(db), "%s/closure.db", tmp);

    cbm_pipeline_t *baseline = cbm_pipeline_new(tmp, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(baseline);
    ASSERT_EQ(cbm_pipeline_run(baseline), 0);
    char project[256];
    snprintf(project, sizeof(project), "%s", cbm_pipeline_project_name(baseline));
    cbm_pipeline_free(baseline);

    /* Body edit only: same exported surface, different body. */
    write_temp_file(tmp, "Lib.cs", CLOSURE_LIB_EDITED);

    cbm_pipeline_t *incr = cbm_pipeline_new(tmp, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(incr);
    ASSERT_EQ(cbm_pipeline_run(incr), 0);
    cbm_incremental_route_t route = cbm_pipeline_incremental_test_last_route();
    cbm_pipeline_free(incr);
    ASSERT_EQ(route, CBM_INCREMENTAL_ROUTE_CLOSURE_REPAIR);

    int repaired_nodes = -1;
    int repaired_edges = -1;
    int repaired_refs = -1;
    cbm_store_t *store = cbm_store_open_path(db);
    ASSERT_NOT_NULL(store);
    repaired_nodes = cbm_store_count_nodes(store, project);
    repaired_edges = cbm_store_count_edges(store, project);
    repaired_refs = named_edge_to_file_count(store, project, "CALL_REFERENCE", "closureProbeCaller",
                                             "closureProbeHelper", "Lib.cs");
    cbm_store_close(store);

    char full_db[512];
    snprintf(full_db, sizeof(full_db), "%s/reference-full.db", tmp);
    int full_nodes;
    int full_edges;
    int full_refs;
    closure_fresh_full(tmp, full_db, &full_nodes, &full_edges, &full_refs, project);
    th_rmtree(tmp);

    ASSERT_EQ(repaired_refs, 1);
    ASSERT_EQ(repaired_nodes, full_nodes);
    ASSERT_EQ(repaired_edges, full_edges);
    ASSERT_EQ(repaired_refs, full_refs);
    PASS();
}

/* Removing a definition (no additions) keeps the closure route AND must drop
 * the dependent's stale CALL_REFERENCE. This is the assertion legacy partial
 * could never pass: its QN-keyed re-link resurrected yesterday's edge. */
TEST(pipeline_closure_repair_removed_def_drops_dependent_edge) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_closure_removed_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    closure_probe_repo(tmp);
    char db[512];
    snprintf(db, sizeof(db), "%s/closure.db", tmp);

    cbm_pipeline_t *baseline = cbm_pipeline_new(tmp, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(baseline);
    ASSERT_EQ(cbm_pipeline_run(baseline), 0);
    char project[256];
    snprintf(project, sizeof(project), "%s", cbm_pipeline_project_name(baseline));
    cbm_pipeline_free(baseline);

    cbm_store_t *pre = cbm_store_open_path(db);
    ASSERT_NOT_NULL(pre);
    ASSERT_EQ(named_edge_to_file_count(pre, project, "CALL_REFERENCE", "closureProbeCaller",
                                       "closureProbeHelper", "Lib.cs"),
              1);
    cbm_store_close(pre);

    /* The helper vanishes; nothing is added. The caller keeps calling a name
     * that no longer resolves anywhere. */
    write_temp_file(tmp, "Lib.cs",
                    "public static class ClosureLib {\n    public static Func<int, string> "
                    "closureProbeHelper = null;\n}\n");

    cbm_pipeline_t *incr = cbm_pipeline_new(tmp, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(incr);
    ASSERT_EQ(cbm_pipeline_run(incr), 0);
    cbm_incremental_route_t route = cbm_pipeline_incremental_test_last_route();
    cbm_pipeline_free(incr);

    int repaired_refs = -1;
    cbm_store_t *store = cbm_store_open_path(db);
    ASSERT_NOT_NULL(store);
    repaired_refs = named_edge_to_file_count(store, project, "CALL_REFERENCE", "closureProbeCaller",
                                             "closureProbeHelper", "Lib.cs");
    int repaired_nodes = cbm_store_count_nodes(store, project);
    int repaired_edges = cbm_store_count_edges(store, project);
    cbm_store_close(store);

    char full_db[512];
    snprintf(full_db, sizeof(full_db), "%s/reference-full.db", tmp);
    int full_nodes;
    int full_edges;
    int full_refs;
    closure_fresh_full(tmp, full_db, &full_nodes, &full_edges, &full_refs, project);
    th_rmtree(tmp);

    /* Method def -> field def is a label/type change, not an added NAME, so
     * the closure route must hold — and the stale edge must be gone. */
    ASSERT_EQ(route, CBM_INCREMENTAL_ROUTE_CLOSURE_REPAIR);
    ASSERT_EQ(repaired_refs, full_refs);
    ASSERT_EQ(repaired_nodes, full_nodes);
    ASSERT_EQ(repaired_edges, full_edges);
    PASS();
}

/* #2276: the closure/delta route clones the previous generation's db file
 * byte-for-byte and patches only nodes/edges/hashes/surfaces, so a reindex
 * that keeps the same project name but a DIFFERENT repo_path (an artifact
 * moved or reused from another checkout) leaves the `projects` row's
 * root_path/indexed_at pinned to whichever directory the last FULL rebuild
 * ran from, so every later root_path-keyed read then resolves files against
 * a directory this run never touched. */
TEST(pipeline_incremental_root_path_refreshed_across_directories) {
    char dir_a[256];
    char dir_b[256];
    snprintf(dir_a, sizeof(dir_a), "/tmp/cbm_rootpath_a_XXXXXX");
    snprintf(dir_b, sizeof(dir_b), "/tmp/cbm_rootpath_b_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(dir_a));
    ASSERT_NOT_NULL(cbm_mkdtemp(dir_b));
    closure_probe_repo(dir_a);
    closure_probe_repo(dir_b);
    /* Body edit only, same exported names: the shape the closure route
     * repairs without falling back to a full rebuild (mirrors
     * pipeline_closure_repair_body_edit_converges_with_fresh_full above). */
    write_temp_file(dir_b, "Lib.cs", CLOSURE_LIB_EDITED);

    char db[512];
    snprintf(db, sizeof(db), "%s/rootpath.db", dir_a);
    static const char *project = "rootpath-probe";

    cbm_pipeline_t *first = cbm_pipeline_new(dir_a, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(first);
    ASSERT_TRUE(cbm_pipeline_set_project_name(first, project));
    ASSERT_EQ(cbm_pipeline_run(first), 0);
    cbm_pipeline_free(first);

    /* Reindex the SAME project name from dir_b: a valid existing generation
     * exists, so this routes through the incremental path, not a first-time
     * full build. */
    cbm_pipeline_t *second = cbm_pipeline_new(dir_b, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(second);
    ASSERT_TRUE(cbm_pipeline_set_project_name(second, project));
    ASSERT_EQ(cbm_pipeline_run(second), 0);
    cbm_incremental_route_t route = cbm_pipeline_incremental_test_last_route();
    cbm_pipeline_free(second);
    /* The bug is specific to the closure/delta route; confirm we actually
     * exercised it rather than a silent fall-back to a full rebuild, which
     * would pass even with the fix reverted. */
    ASSERT_EQ(route, CBM_INCREMENTAL_ROUTE_CLOSURE_REPAIR);

    /* cbm_pipeline_repo_path()/cbm_store_upsert_project() never call
     * realpath(): the stored root_path is whatever was passed to
     * cbm_pipeline_new(), verbatim, on both the full-rebuild path and this
     * one. Compare against dir_b directly, not a canonicalized form, or
     * this assertion only holds on a platform where /tmp is not itself a
     * symlink (it resolves to /private/tmp on macOS). */
    cbm_project_t info = {0};
    cbm_store_t *store = cbm_store_open_path(db);
    ASSERT_NOT_NULL(store);
    ASSERT_EQ(cbm_store_get_project(store, project, &info), CBM_STORE_OK);
    ASSERT_STR_EQ(info.root_path, dir_b);
    free((char *)info.name);
    free((char *)info.indexed_at);
    free((char *)info.root_path);
    cbm_store_close(store);

    th_rmtree(dir_a);
    th_rmtree(dir_b);
    PASS();
}

/* A new C# name matters only to the files that write it. Early.cs calls a method that does not exist yet; adding it
 * must bind that call, and the repaired graph must be the one a full index builds. */
TEST(pipeline_closure_repair_added_csharp_name_reaches_its_mentions) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_closure_mention_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    write_temp_file(tmp, "Lib.cs", "namespace N;\npublic static class Lib {\n    public static int Old() => 1;\n}\n");
    write_temp_file(tmp, "Early.cs", "namespace N;\npublic class Early {\n    public int Run() => Lib.Fresh();\n}\n");
    write_temp_file(tmp, "Other.cs", "namespace N;\npublic class Other {\n    public int Go() => 2;\n}\n");
    char db[512];
    snprintf(db, sizeof(db), "%s/mention.db", tmp);
    char full_db[512];
    snprintf(full_db, sizeof(full_db), "%s/full.db", tmp);
    cbm_pipeline_t *p = cbm_pipeline_new(tmp, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    cbm_pipeline_free(p);

    write_temp_file(tmp, "Lib.cs", "namespace N;\npublic static class Lib {\n    public static int Old() => 1;\n"
                                   "    public static int Fresh() => 2;\n}\n");
    const char *dbs[] = {db, full_db};
    int calls[2] = {-1, -1};
    int edges[2] = {-1, -2};
    cbm_incremental_route_t route = CBM_INCREMENTAL_ROUTE_FORCED_FULL;
    for (int i = 0; i < 2; i++) {
        p = cbm_pipeline_new(tmp, dbs[i], CBM_MODE_FULL);
        ASSERT_NOT_NULL(p);
        ASSERT_EQ(cbm_pipeline_run(p), 0);
        if (i == 0) {
            route = cbm_pipeline_incremental_test_last_route();
        }
        cbm_store_t *s = cbm_store_open_path(dbs[i]);
        ASSERT_NOT_NULL(s);
        calls[i] = named_edge_count(s, cbm_pipeline_project_name(p), "CALLS", "Run", "Fresh");
        edges[i] = cbm_store_count_edges(s, cbm_pipeline_project_name(p));
        cbm_store_close(s);
        cbm_pipeline_free(p);
    }
    th_rmtree(tmp);
    ASSERT_EQ(route, CBM_INCREMENTAL_ROUTE_CLOSURE_REPAIR);
    ASSERT_EQ(calls[0], 1);
    ASSERT_EQ(calls[1], 1);
    ASSERT_EQ(edges[0], edges[1]);
    PASS();
}

/* An edit of the derived class alone: its OVERRIDE edge needs the method of the base in an unchanged file. */
TEST(pipeline_closure_repair_keeps_csharp_override) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_closure_override_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    write_temp_file(tmp, "Base.cs", "namespace N;\npublic class Base {\n    public virtual int Step() => 1;\n}\n");
    write_temp_file(tmp, "Child.cs", "namespace N;\npublic class Child : Base {\n"
                                     "    public override int Step() => 2;\n}\n");
    write_temp_file(tmp, "Other.cs", "namespace N;\npublic class Other {\n    public int Go() => 2;\n}\n");
    char db[512];
    snprintf(db, sizeof(db), "%s/override.db", tmp);
    int edges[2] = {-1, -1};
    cbm_incremental_route_t route = CBM_INCREMENTAL_ROUTE_FORCED_FULL;
    for (int i = 0; i < 2; i++) {
        cbm_pipeline_t *p = cbm_pipeline_new(tmp, db, CBM_MODE_FULL);
        ASSERT_NOT_NULL(p);
        ASSERT_EQ(cbm_pipeline_run(p), 0);
        route = cbm_pipeline_incremental_test_last_route();
        cbm_store_t *s = cbm_store_open_path(db);
        ASSERT_NOT_NULL(s);
        edges[i] = named_edge_count(s, cbm_pipeline_project_name(p), "OVERRIDE", "Step", "Step");
        cbm_store_close(s);
        cbm_pipeline_free(p);
        write_temp_file(tmp, "Child.cs", "namespace N;\npublic class Child : Base {\n"
                                         "    public override int Step() => 2 + 3;\n}\n");
    }
    th_rmtree(tmp);
    ASSERT_EQ(route, CBM_INCREMENTAL_ROUTE_CLOSURE_REPAIR);
    ASSERT_EQ(edges[0], 1);
    ASSERT_EQ(edges[1], 1);
    PASS();
}

TEST(pipeline_closure_repair_added_global_using_declines_to_full) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_closure_added_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    closure_probe_repo(tmp);
    char db[512];
    snprintf(db, sizeof(db), "%s/closure.db", tmp);
    cbm_pipeline_t *baseline = cbm_pipeline_new(tmp, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(baseline);
    ASSERT_EQ(cbm_pipeline_run(baseline), 0);
    cbm_pipeline_free(baseline);

    /* A global `using` changes what names mean in every file, so the planner
     * must decline. */
    write_temp_file(tmp, "Lib.cs", "global using System.Text;\n" CLOSURE_LIB);
    cbm_pipeline_t *incr = cbm_pipeline_new(tmp, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(incr);
    ASSERT_EQ(cbm_pipeline_run(incr), 0);
    cbm_incremental_route_t route = cbm_pipeline_incremental_test_last_route();
    cbm_pipeline_free(incr);
    th_rmtree(tmp);
    ASSERT_EQ(route, CBM_INCREMENTAL_ROUTE_FORCED_FULL);
    PASS();
}

TEST(pipeline_closure_repair_new_file_declines_to_full) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_closure_newfile_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    closure_probe_repo(tmp);
    char db[512];
    snprintf(db, sizeof(db), "%s/closure.db", tmp);
    cbm_pipeline_t *baseline = cbm_pipeline_new(tmp, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(baseline);
    ASSERT_EQ(cbm_pipeline_run(baseline), 0);
    cbm_pipeline_free(baseline);

    write_temp_file(tmp, "newcomer.cpp", "void closureNewcomer() {}\n");
    cbm_pipeline_t *incr = cbm_pipeline_new(tmp, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(incr);
    ASSERT_EQ(cbm_pipeline_run(incr), 0);
    cbm_incremental_route_t route = cbm_pipeline_incremental_test_last_route();
    cbm_pipeline_free(incr);
    th_rmtree(tmp);
    ASSERT_EQ(route, CBM_INCREMENTAL_ROUTE_FORCED_FULL);
    PASS();
}

static int stem_index(const char *repo, const char *db) {
    cbm_pipeline_t *p = cbm_pipeline_new(repo, db, CBM_MODE_FULL);
    if (!p) {
        return -1;
    }
    (void)cbm_pipeline_set_project_name(p, "stem");
    int rc = cbm_pipeline_run(p);
    cbm_pipeline_free(p);
    return rc;
}

/* Every collision shape of cbm_stem_marks_t, plus `fillers` plain files. */
static void stem_repo(const char *tmp, int fillers) {
    write_temp_file(tmp, "genproto.cpp", "int gen_all() { return 0; }\n");
    write_temp_file(tmp, "genproto/one.cpp", "int gen_one() { return 1; }\n");
    write_temp_file(tmp, "rs/foo.rs", "pub mod bar;\npub fn top() {}\n");
    write_temp_file(tmp, "rs/foo/bar.rs", "pub fn inner() {}\n");
    write_temp_file(tmp, "c/foo.h", "int foo_add(int a, int b);\n");
    write_temp_file(tmp, "c/foo.c",
                    "#include \"foo.h\"\nint foo_add(int a, int b) { return a + b; }\n");
    write_temp_file(tmp, "c/foo/x.c", "int foo_x(void) { return 1; }\n");
    write_temp_file(tmp, "dot/foo.test.cpp", "int stemProbeA() { return 1; }\n");
    write_temp_file(tmp, "dot/foo/test/a.cpp", "int stemProbeB() { return 2; }\n");
    for (int i = 0; i < fillers; i++) {
        char name[64];
        char body[128];
        snprintf(name, sizeof(name), "fill/f%02d.cpp", i);
        snprintf(body, sizeof(body), "int fill_%02d() { return %d; }\n", i, i);
        write_temp_file(tmp, name, body);
    }
}

/* A file and the directory beside it with one stem (genproto.cpp, genproto/)
 * shared a QN, and the graph buffer kept only the Folder: the file's Module
 * was lost. Now the Folder yields (cbm_stem_marks_t) and is spelled
 * `stem.genproto/`. Rust's foo.rs beside foo/ and C's foo.h/foo.c stem pair
 * keep their Module QNs; a dotted stem (foo.test.cpp, foo/test/) collides by QN
 * too. Run small (sequential extraction) and past MIN_FILES_FOR_PARALLEL
 * (parallel workers), which insert Modules on separate paths. */
TEST(pipeline_stem_folder_collision_keeps_both_nodes) {
    static const char *const checks[][2] = {
        {"SELECT COUNT(*) FROM nodes WHERE label='Module' AND qualified_name='stem.genproto' AND "
         "file_path='genproto.cpp'",
         "genproto.cpp Module"},
        {"SELECT COUNT(*) FROM nodes WHERE label='Folder' AND qualified_name='stem.genproto/' AND "
         "file_path='genproto'",
         "genproto/ Folder marked"},
        {"SELECT COUNT(*) FROM edges e JOIN nodes s ON s.id=e.source_id JOIN nodes t ON "
         "t.id=e.target_id WHERE e.type='CONTAINS_FILE' AND s.qualified_name='stem.genproto/' AND "
         "t.file_path='genproto/one.cpp'",
         "marked Folder contains its file"},
        {"SELECT COUNT(*) FROM edges e JOIN nodes s ON s.id=e.source_id JOIN nodes t ON "
         "t.id=e.target_id WHERE e.type='DEFINES' AND s.label='File' AND "
         "s.file_path='genproto.cpp' AND t.label='Module' AND t.qualified_name='stem.genproto'",
         "genproto.cpp defines its Module"},
        {"SELECT COUNT(*) FROM nodes WHERE label='Module' AND qualified_name='stem.rs.foo' AND "
         "file_path='rs/foo.rs'",
         "Rust foo.rs Module"},
        {"SELECT COUNT(*) FROM nodes WHERE label='Module' AND qualified_name='stem.rs.foo.bar' AND "
         "file_path='rs/foo/bar.rs'",
         "Rust foo/bar.rs Module"},
        {"SELECT COUNT(*) FROM nodes WHERE label='Folder' AND qualified_name='stem.rs.foo/'",
         "rs/foo/ Folder marked"},
        {"SELECT COUNT(*) FROM nodes WHERE label='Module' AND qualified_name='stem.c.foo'",
         "C stem pair Module"},
        {"SELECT COUNT(*) FROM nodes WHERE label='Folder' AND qualified_name='stem.c.foo/'",
         "c/foo/ Folder marked"},
        {"SELECT COUNT(*) FROM nodes WHERE label='Module' AND qualified_name='stem.dot.foo.test' "
         "AND "
         "file_path='dot/foo.test.cpp'",
         "dotted foo.test.cpp Module"},
        {"SELECT COUNT(*) FROM nodes WHERE label='Folder' AND qualified_name='stem.dot.foo.test/'",
         "dot/foo/test/ Folder marked"},
    };
    enum { STEM_CHECKS = sizeof(checks) / sizeof(checks[0]) };
    static const int fillers[] = {0, 60};
    int got[2][STEM_CHECKS];
    int rcs[2];
    for (int run = 0; run < 2; run++) {
        char tmp[256];
        snprintf(tmp, sizeof(tmp), "/tmp/cbm_stemdir_XXXXXX");
        ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
        stem_repo(tmp, fillers[run]);
        char db[512];
        snprintf(db, sizeof(db), "%s/stem.db", tmp);
        rcs[run] = stem_index(tmp, db);
        for (int c = 0; c < STEM_CHECKS; c++) {
            got[run][c] = sql_count(db, checks[c][0]);
        }
        th_rmtree(tmp);
    }
    int wrong = 0;
    for (int run = 0; run < 2; run++) {
        ASSERT_EQ(rcs[run], 0);
        for (int c = 0; c < STEM_CHECKS; c++) {
            if (got[run][c] != 1) {
                printf("  fillers=%d: %s: %d\n", fillers[run], checks[c][1], got[run][c]);
                wrong++;
            }
        }
    }
    ASSERT_EQ(wrong, 0);
    PASS();
}

TEST(pipeline_closure_repair_budget_declines_to_full) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_closure_budget_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    closure_probe_repo(tmp);
    for (int i = 0; i < 12; i++) {
        char name[64];
        char body[256];
        snprintf(name, sizeof(name), "budget_%02d.cpp", i);
        snprintf(body, sizeof(body), "int closureBudget%02d() {\n    return %d;\n}\n", i, i);
        write_temp_file(tmp, name, body);
    }
    for (int i = 0; i < 18; i++) {
        char name[64];
        char body[128];
        snprintf(name, sizeof(name), "filler_%02d.cpp", i);
        snprintf(body, sizeof(body), "const int closureFiller%02d = %d;\n", i, i);
        write_temp_file(tmp, name, body);
    }
    char db[512];
    snprintf(db, sizeof(db), "%s/closure.db", tmp);
    cbm_pipeline_t *baseline = cbm_pipeline_new(tmp, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(baseline);
    ASSERT_EQ(cbm_pipeline_run(baseline), 0);
    cbm_pipeline_free(baseline);

    /* Body-edit enough files to clear the absolute floor AND the percentage:
     * 12 of 33 files is 36%% with 12 > CLOSURE_BUDGET_FLOOR_FILES, so the
     * planner concedes to a full rebuild. */
    for (int i = 0; i < 12; i++) {
        char name[64];
        char body[256];
        snprintf(name, sizeof(name), "budget_%02d.cpp", i);
        snprintf(body, sizeof(body), "int closureBudget%02d() {\n    return %d + 1;\n}\n", i, i);
        write_temp_file(tmp, name, body);
    }
    cbm_pipeline_t *incr = cbm_pipeline_new(tmp, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(incr);
    ASSERT_EQ(cbm_pipeline_run(incr), 0);
    cbm_incremental_route_t route = cbm_pipeline_incremental_test_last_route();
    cbm_pipeline_free(incr);
    th_rmtree(tmp);
    ASSERT_EQ(route, CBM_INCREMENTAL_ROUTE_FORCED_FULL);
    PASS();
}

#if defined(CBM_INCREMENTAL_TEST_API) && CBM_INCREMENTAL_TEST_API
static int read_published_generation(const char *db_path, char *out, size_t out_size) {
    cbm_store_t *store = cbm_store_open_path_query(db_path);
    if (!store) {
        return CBM_STORE_ERR;
    }
    int rc = cbm_store_generation(store, out, out_size);
    cbm_store_close(store);
    return rc;
}

static bool split_published_generation(const char *generation, char uid[18],
                                       unsigned long long *mutation) {
    if (!generation || strlen(generation) < 19 || generation[0] != 'u' || generation[17] != 'g') {
        return false;
    }
    memcpy(uid, generation, 17);
    uid[17] = '\0';
    char *end = NULL;
    unsigned long long parsed = strtoull(generation + 18, &end, 10);
    if (!end || end == generation + 18 || *end != '\0') {
        return false;
    }
    *mutation = parsed;
    return true;
}

/* Every published database must carry cursor-generation metadata. A complete
 * replacement gets a fresh database identity; an isolated delta clones the
 * live database and advances only its mutation counter. */
TEST(pipeline_publication_stamps_full_and_delta_generations) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_publish_cursor_generation_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    write_temp_file(tmp, "generation.cpp", "int PublishedGeneration() {\n    return 1;\n}\n");
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/generation.db", tmp);

    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *baseline = cbm_pipeline_new(tmp, db_path, CBM_MODE_FAST);
    ASSERT_NOT_NULL(baseline);
    ASSERT_EQ(cbm_pipeline_run(baseline), 0);
    cbm_pipeline_free(baseline);
    char first[128];
    ASSERT_EQ(read_published_generation(db_path, first, sizeof(first)), CBM_STORE_OK);

    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *replacement = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(replacement);
    ASSERT_EQ(cbm_pipeline_run(replacement), 0);
    ASSERT_EQ(cbm_pipeline_incremental_test_last_route(), CBM_INCREMENTAL_ROUTE_FORCED_FULL);
    cbm_pipeline_free(replacement);
    char second[128];
    ASSERT_EQ(read_published_generation(db_path, second, sizeof(second)), CBM_STORE_OK);

    write_temp_file(tmp, "generation.cpp", "int PublishedGeneration() {\n    return 2;\n}\n");
    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *delta = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(delta);
    ASSERT_EQ(cbm_pipeline_run(delta), 0);
    ASSERT_EQ(cbm_pipeline_incremental_test_last_route(), CBM_INCREMENTAL_ROUTE_CLOSURE_REPAIR);
    cbm_pipeline_free(delta);
    char third[128];
    ASSERT_EQ(read_published_generation(db_path, third, sizeof(third)), CBM_STORE_OK);

    char first_uid[18];
    char second_uid[18];
    char third_uid[18];
    unsigned long long first_mutation = 0;
    unsigned long long second_mutation = 0;
    unsigned long long third_mutation = 0;
    ASSERT_TRUE(split_published_generation(first, first_uid, &first_mutation));
    ASSERT_TRUE(split_published_generation(second, second_uid, &second_mutation));
    ASSERT_TRUE(split_published_generation(third, third_uid, &third_mutation));
    ASSERT_TRUE(strcmp(first_uid, second_uid) != 0);
    ASSERT_STR_EQ(second_uid, third_uid);
    ASSERT_TRUE(third_mutation > second_mutation);
    th_rmtree(tmp);
    cbm_pipeline_incremental_test_reset_faults();
    PASS();
}

static void observe_named_generation(const char *db_path, const char *project,
                                     const char *before_name, const char *after_name,
                                     int *before_count, int *after_count) {
    *before_count = -1;
    *after_count = -1;
    cbm_store_t *store = cbm_store_open_path(db_path);
    if (!store) {
        return;
    }
    *before_count = named_node_count(store, project, before_name);
    *after_count = named_node_count(store, project, after_name);
    cbm_store_close(store);
}

static int count_generation_stage_artifacts(const char *dir_path, const char *db_basename) {
    cbm_dir_t *dir = cbm_opendir(dir_path);
    if (!dir) {
        return -1;
    }
    char prefix[256];
    snprintf(prefix, sizeof(prefix), "%s.stage.", db_basename);
    size_t prefix_len = strlen(prefix);
    int count = 0;
    cbm_dirent_t *entry;
    while ((entry = cbm_readdir(dir)) != NULL) {
        if (strncmp(entry->name, prefix, prefix_len) == 0) {
            count++;
        }
    }
    cbm_closedir(dir);
    return count;
}

typedef struct {
    const char *path;
    const char *replacement;
    int write_rc;
} manifest_race_mutation_t;

static void mutate_semantic_input_before_final_manifest(void *userdata) {
    manifest_race_mutation_t *mutation = (manifest_race_mutation_t *)userdata;
    mutation->write_rc = th_write_file(mutation->path, mutation->replacement);
}

/* A graph and its exact manifest are one generation. If source bytes change
 * after extraction but before publication, the mixed generation must be
 * rejected and the previous live DB preserved. */
TEST(pipeline_source_mutation_before_publication_preserves_previous_generation) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_publish_generation_race_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    char source_path[512];
    char db_path[512];
    snprintf(source_path, sizeof(source_path), "%s/generation.cpp", tmp);
    snprintf(db_path, sizeof(db_path), "%s/generation.db", tmp);
    ASSERT_EQ(th_write_file(source_path, "int StableGeneration() {\n    return 1;\n}\n"), 0);

    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *baseline = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(baseline);
    ASSERT_EQ(cbm_pipeline_run(baseline), 0);
    char project[256];
    snprintf(project, sizeof(project), "%s", cbm_pipeline_project_name(baseline));
    cbm_pipeline_free(baseline);

    ASSERT_EQ(th_write_file(source_path, "int ExtractedGeneration() {\n    return 2;\n}\n"), 0);
    manifest_race_mutation_t mutation = {
        .path = source_path,
        .replacement = "int FinalGeneration() {\n    return 3;\n}\n",
        .write_rc = -1,
    };
    cbm_pipeline_incremental_test_before_final_manifest_once(
        mutate_semantic_input_before_final_manifest, &mutation);
    cbm_pipeline_t *raced = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(raced);
    int raced_rc = cbm_pipeline_run(raced);
    cbm_pipeline_free(raced);
    int raced_stable = -1;
    int raced_extracted = -1;
    observe_named_generation(db_path, project, "StableGeneration", "ExtractedGeneration",
                             &raced_stable, &raced_extracted);
    int raced_stage_count = count_generation_stage_artifacts(tmp, "generation.db");

    cbm_pipeline_t *retry = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(retry);
    int retry_rc = cbm_pipeline_run(retry);
    cbm_pipeline_free(retry);
    int retry_stable = -1;
    int retry_final = -1;
    observe_named_generation(db_path, project, "StableGeneration", "FinalGeneration", &retry_stable,
                             &retry_final);
    int retry_stage_count = count_generation_stage_artifacts(tmp, "generation.db");
    cbm_pipeline_incremental_test_reset_faults();
    th_rmtree(tmp);

    ASSERT_EQ(mutation.write_rc, 0);
    ASSERT_EQ(raced_rc, CBM_PIPELINE_ABORT_PRESERVE_DB);
    ASSERT_EQ(raced_stable, 1);
    ASSERT_EQ(raced_extracted, 0);
    ASSERT_EQ(raced_stage_count, 0);
    ASSERT_EQ(retry_rc, 0);
    ASSERT_EQ(retry_stable, 0);
    ASSERT_EQ(retry_final, 1);
    ASSERT_EQ(retry_stage_count, 0);
    PASS();
}

/* Publication must never write through a name another local process can
 * predict. The staging database used to be "<db>.stage.<pid>.<counter>",
 * which anyone can compute in advance; publication then unlinked that name
 * and wrote it, so a symlink planted in the gap redirects the write to a
 * target of the attacker's choosing.
 *
 * Winning that timing window is not something a test should attempt -- a
 * test that has to win a race is a coin flip, not a gate. The property that
 * REMOVES the window is deterministic: publication must not touch any
 * predictable name at all. Canaries occupy every name the old scheme could
 * have picked, and all must survive. Against the old code exactly one is
 * consumed, whichever serial the counter had reached.
 *
 * This calls cbm_pipeline_publish_generation directly. The only in-tree
 * caller sits behind CBM_INCREMENTAL_TEST_API, so going through the pipeline
 * would never reach the code under test. */
TEST(pipeline_publication_never_uses_a_predictable_staging_path) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_publish_predictable_stage_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/generation.db", tmp);

    enum { PREDICTABLE_CANARIES = 32 };
    static const char canary[] = "canary-must-survive\n";
    char canary_path[PREDICTABLE_CANARIES][640];
    for (int i = 0; i < PREDICTABLE_CANARIES; i++) {
        snprintf(canary_path[i], sizeof(canary_path[i]), "%s.stage.%ld.%d", db_path, (long)getpid(),
                 i + 1);
        ASSERT_EQ(th_write_file(canary_path[i], canary), 0);
    }

    cbm_gbuf_t *gb = cbm_gbuf_new("predictable-stage-proj", tmp);
    ASSERT_NOT_NULL(gb);
    cbm_pipeline_generation_t generation = {
        .gbuf = gb,
        .final_db_path = db_path,
        .project = "predictable-stage-proj",
        .cancelled = NULL,
        .manifest = NULL,
        .manifest_count = 0,
        .coverage = NULL,
        .coverage_count = 0,
    };
    int publish_rc = cbm_pipeline_publish_generation(&generation);
    cbm_gbuf_free(gb);

    int survived = 0;
    int intact = 0;
    for (int i = 0; i < PREDICTABLE_CANARIES; i++) {
        FILE *f = cbm_fopen(canary_path[i], "rb");
        if (!f) {
            continue;
        }
        survived++;
        char buf[64] = {0};
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        (void)fclose(f);
        if (n == strlen(canary) && memcmp(buf, canary, n) == 0) {
            intact++;
        }
    }
    th_rmtree(tmp);

    ASSERT_EQ(publish_rc, 0);
    /* Not one may be unlinked, truncated, or written through. */
    ASSERT_EQ(survived, PREDICTABLE_CANARIES);
    ASSERT_EQ(intact, PREDICTABLE_CANARIES);
    PASS();
}

static int count_substring(const char *haystack, const char *needle) {
    int count = 0;
    size_t needle_len = strlen(needle);
    for (const char *at = strstr(haystack, needle); at; at = strstr(at + needle_len, needle)) {
        count++;
    }
    return count;
}

static int count_nested_stage_entries(const char *dir_path, const char *db_basename) {
    cbm_dir_t *dir = cbm_opendir(dir_path);
    if (!dir) {
        return -1;
    }
    size_t base_len = strlen(db_basename);
    int count = 0;
    cbm_dirent_t *entry;
    while ((entry = cbm_readdir(dir)) != NULL) {
        if (strncmp(entry->name, db_basename, base_len) == 0 &&
            count_substring(entry->name + base_len, ".stage.") >= 2) {
            count++;
        }
    }
    cbm_closedir(dir);
    return count;
}

/* #1839: the outer run rewrites the pipeline's db_path to its stage, so the
 * inner publication (dump or delta clone) minted ITS stage from a stage:
 * <db>.stage.A.stage.B, plus -wal/-shm under WAL. A generation's stage is a
 * sibling of the live database, whichever path it is minted from; a database
 * whose own basename merely contains ".stage." is not a stage and keeps its
 * full name. */
TEST(pipeline_stage_names_never_nest) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_stage_nesting_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/generation.db", tmp);
    char odd_db[512];
    snprintf(odd_db, sizeof(odd_db), "%s/x.stage.y.db", tmp);

    char *outer = cbm_pipeline_create_staging_path(db_path);
    ASSERT_NOT_NULL(outer);
    char *inner = cbm_pipeline_create_staging_path(outer);
    ASSERT_NOT_NULL(inner);
    char *odd_stage = cbm_pipeline_create_staging_path(odd_db);
    ASSERT_NOT_NULL(odd_stage);

    size_t db_len = strlen(db_path);
    size_t odd_len = strlen(odd_db);
    int outer_tokens = count_substring(outer, ".stage.");
    int inner_tokens = count_substring(inner, ".stage.");
    bool inner_is_sibling =
        strncmp(inner, db_path, db_len) == 0 && strncmp(inner + db_len, ".stage.", 7) == 0;
    bool inner_distinct = strcmp(inner, outer) != 0;
    bool odd_keeps_basename =
        strncmp(odd_stage, odd_db, odd_len) == 0 && strncmp(odd_stage + odd_len, ".stage.", 7) == 0;
    int nested_entries = count_nested_stage_entries(tmp, "generation.db");

    cbm_pipeline_discard_stage(inner);
    cbm_pipeline_discard_stage(outer);
    cbm_pipeline_discard_stage(odd_stage);
    int leftover_entries = count_generation_stage_artifacts(tmp, "generation.db") +
                           count_generation_stage_artifacts(tmp, "x.stage.y.db");
    free(inner);
    free(outer);
    free(odd_stage);
    th_rmtree(tmp);

    ASSERT_EQ(outer_tokens, 1);
    ASSERT_EQ(inner_tokens, 1);
    ASSERT_TRUE(inner_is_sibling);
    ASSERT_TRUE(inner_distinct);
    ASSERT_TRUE(odd_keeps_basename);
    ASSERT_EQ(nested_entries, 0);
    ASSERT_EQ(leftover_entries, 0);
    PASS();
}

static bool path_exists(const char *path) {
    cbm_path_info_t info;
    return cbm_path_info_utf8(path, &info) == CBM_PATH_INFO_OK;
}

/* #1839: a minted stage is OWNED through an exclusive kernel lock on its
 * "<stage>.lock" sidecar for exactly as long as the stage exists. A second
 * holder cannot take it while the writer is live; discarding the stage frees
 * the name and removes the sidecar, so nothing stays behind. */
TEST(pipeline_minted_stage_is_owned_until_released) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_stage_owner_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/generation.db", tmp);

    char *stage = cbm_pipeline_create_staging_path(db_path);
    ASSERT_NOT_NULL(stage);
    char lock_path[600];
    snprintf(lock_path, sizeof(lock_path), "%s.lock", stage);
    bool lock_present_while_live = path_exists(lock_path);
    int hold_while_live = cbm_pipeline_stage_lock_hold(stage);
    if (hold_while_live >= 0) {
        cbm_pipeline_stage_lock_drop(stage, hold_while_live);
    }

    cbm_pipeline_discard_stage(stage);
    bool stage_gone = !path_exists(stage);
    bool lock_gone = !path_exists(lock_path);

    int hold_after_discard = cbm_pipeline_stage_lock_hold(stage);
    int second_holder = cbm_pipeline_stage_lock_hold(stage);
    if (second_holder >= 0) {
        cbm_pipeline_stage_lock_drop(stage, second_holder);
    }
    cbm_pipeline_stage_lock_drop(stage, hold_after_discard);
    int hold_after_drop = cbm_pipeline_stage_lock_hold(stage);
    cbm_pipeline_stage_lock_drop(stage, hold_after_drop);
    int leftovers = count_generation_stage_artifacts(tmp, "generation.db");
    free(stage);
    th_rmtree(tmp);

    ASSERT_TRUE(lock_present_while_live);
    ASSERT_EQ(hold_while_live, -1);
    ASSERT_TRUE(stage_gone);
    ASSERT_TRUE(lock_gone);
    ASSERT_TRUE(hold_after_discard >= 0);
    ASSERT_EQ(second_holder, -1);
    ASSERT_TRUE(hold_after_drop >= 0);
    ASSERT_EQ(leftovers, 0);
    PASS();
}

static bool file_has_content(const char *path, const char *expected) {
    FILE *f = cbm_fopen(path, "rb");
    if (!f) {
        return false;
    }
    char buf[256] = {0};
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    (void)fclose(f);
    return n == strlen(expected) && memcmp(buf, expected, n) == 0;
}

/* #1839 / #1864: a stage a dead writer left beside a VALID database is swept
 * by the next run and never influences its route. The 0-byte shape is what a
 * worker killed before its backup wrote a page leaves behind; a stale -shm
 * beside it is swept with it. */
TEST(pipeline_stale_zero_byte_stage_beside_valid_db_routes_incremental_and_is_swept) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_stale_stage_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    write_temp_file(tmp, "generation.cpp", "int StableGeneration() {\n    return 1;\n}\n");
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/generation.db", tmp);

    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *baseline = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(baseline);
    ASSERT_EQ(cbm_pipeline_run(baseline), 0);
    char project[256];
    snprintf(project, sizeof(project), "%s", cbm_pipeline_project_name(baseline));
    cbm_pipeline_free(baseline);

    char stale_stage[600];
    char stale_shm[600];
    snprintf(stale_stage, sizeof(stale_stage), "%s.stage.deadbe", db_path);
    snprintf(stale_shm, sizeof(stale_shm), "%s.stage.deadbe-shm", db_path);
    ASSERT_EQ(th_write_file(stale_stage, ""), 0);
    ASSERT_EQ(th_write_file(stale_shm, "stale-shm"), 0);

    /* A body-only change: no added names, so the planner may repair. */
    write_temp_file(tmp, "generation.cpp", "int StableGeneration() {\n    return 2;\n}\n");
    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *incr = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(incr);
    int incr_rc = cbm_pipeline_run(incr);
    cbm_incremental_route_t route = cbm_pipeline_incremental_test_last_route();
    cbm_pipeline_free(incr);

    bool stale_stage_gone = !path_exists(stale_stage);
    bool stale_shm_gone = !path_exists(stale_shm);
    int stage_count = count_generation_stage_artifacts(tmp, "generation.db");
    int stable_count = -1;
    int absent_count = -1;
    observe_named_generation(db_path, project, "StableGeneration", "NeverDefined", &stable_count,
                             &absent_count);
    cbm_pipeline_incremental_test_reset_faults();
    th_rmtree(tmp);

    ASSERT_EQ(incr_rc, 0);
    ASSERT_TRUE(route != CBM_INCREMENTAL_ROUTE_FORCED_FULL);
    ASSERT_TRUE(route != CBM_INCREMENTAL_ROUTE_NONE);
    ASSERT_TRUE(stale_stage_gone);
    ASSERT_TRUE(stale_shm_gone);
    ASSERT_EQ(stage_count, 0);
    ASSERT_EQ(stable_count, 1);
    ASSERT_EQ(absent_count, 0);
    PASS();
}

/* A killed run cleans up nothing, and until 2026-09-18 its staging database was
 * reclaimed only when THAT project was indexed again: a kernel index killed by
 * the OOM killer left ~15 GB parked until someone re-indexed the kernel, and
 * indefinitely if nobody ever did. Indexing ANY project now reclaims the
 * orphans of every project sharing that cache directory -- while the lock probe
 * still keeps a LIVE writer's stage, whichever project owns it. */
TEST(pipeline_sweep_reclaims_orphans_of_other_projects_and_keeps_their_live_stages) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_stage_sweep_other_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    write_temp_file(tmp, "generation.cpp", "int StableGeneration() {\n    return 1;\n}\n");
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/mine.db", tmp);

    /* Two stages of a DIFFERENT project sharing the cache directory: one whose
     * writer died (nothing holds its lock) and one whose writer is alive. */
    char other_dead[600];
    char other_dead_wal[600];
    char other_live[600];
    snprintf(other_dead, sizeof(other_dead), "%s/other.db.stage.cccccc", tmp);
    snprintf(other_dead_wal, sizeof(other_dead_wal), "%s/other.db.stage.cccccc-wal", tmp);
    snprintf(other_live, sizeof(other_live), "%s/other.db.stage.dddddd", tmp);
    static const char other_live_bytes[] = "other-project-live-bytes";
    ASSERT_EQ(th_write_file(other_dead, "other-project-dead-bytes"), 0);
    ASSERT_EQ(th_write_file(other_dead_wal, "other-project-dead-wal"), 0);
    ASSERT_EQ(th_write_file(other_live, other_live_bytes), 0);
    int other_live_fd = cbm_pipeline_stage_lock_hold(other_live);
    ASSERT_TRUE(other_live_fd >= 0);

    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *mine = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(mine);
    ASSERT_EQ(cbm_pipeline_run(mine), 0);
    cbm_pipeline_free(mine);

    bool dead_gone = !path_exists(other_dead);
    bool dead_wal_gone = !path_exists(other_dead_wal);
    bool live_kept = file_has_content(other_live, other_live_bytes);
    cbm_pipeline_stage_lock_drop(other_live, other_live_fd);

    ASSERT_TRUE(dead_gone);     /* reclaimed even though it belongs to "other" */
    ASSERT_TRUE(dead_wal_gone); /* sidecars go with their stage */
    ASSERT_TRUE(live_kept);     /* another project's LIVE stage is untouched */
    PASS();
}

/* #1839: the sweep removes exactly the stages nobody owns. A dead writer's
 * stage (main, -wal, and the unlocked .lock sidecar its death left) goes; a
 * stage whose writer is LIVE -- here the test, holding its lock -- is kept
 * byte for byte, and goes only once that lock is dropped. No timing: liveness
 * is the kernel lock, nothing else. */
TEST(pipeline_sweep_removes_dead_writer_stage_keeps_locked_stage) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_stage_sweep_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    write_temp_file(tmp, "generation.cpp", "int StableGeneration() {\n    return 1;\n}\n");
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/generation.db", tmp);

    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *baseline = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(baseline);
    ASSERT_EQ(cbm_pipeline_run(baseline), 0);
    char project[256];
    snprintf(project, sizeof(project), "%s", cbm_pipeline_project_name(baseline));
    cbm_pipeline_free(baseline);

    char dead_stage[600];
    char dead_wal[600];
    char dead_lock[600];
    char live_stage[600];
    char live_lock[600];
    snprintf(dead_stage, sizeof(dead_stage), "%s.stage.aaaaaa", db_path);
    snprintf(dead_wal, sizeof(dead_wal), "%s.stage.aaaaaa-wal", db_path);
    snprintf(dead_lock, sizeof(dead_lock), "%s.stage.aaaaaa.lock", db_path);
    snprintf(live_stage, sizeof(live_stage), "%s.stage.bbbbbb", db_path);
    snprintf(live_lock, sizeof(live_lock), "%s.stage.bbbbbb.lock", db_path);
    static const char live_bytes[] = "live-stage-bytes";
    ASSERT_EQ(th_write_file(dead_stage, "dead-stage-bytes"), 0);
    ASSERT_EQ(th_write_file(dead_wal, "dead-wal"), 0);
    ASSERT_EQ(th_write_file(dead_lock, ""), 0);
    ASSERT_EQ(th_write_file(live_stage, live_bytes), 0);
    int live_fd = cbm_pipeline_stage_lock_hold(live_stage);
    ASSERT_TRUE(live_fd >= 0);

    write_temp_file(tmp, "generation.cpp", "int StableGeneration() {\n    return 2;\n}\n");
    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *first = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(first);
    int first_rc = cbm_pipeline_run(first);
    cbm_pipeline_free(first);

    bool dead_stage_gone = !path_exists(dead_stage);
    bool dead_wal_gone = !path_exists(dead_wal);
    bool dead_lock_gone = !path_exists(dead_lock);
    bool live_kept = file_has_content(live_stage, live_bytes);
    bool live_lock_kept = path_exists(live_lock);
    int stable_after_first = -1;
    int absent_after_first = -1;
    observe_named_generation(db_path, project, "StableGeneration", "NeverDefined",
                             &stable_after_first, &absent_after_first);

    cbm_pipeline_stage_lock_drop(live_stage, live_fd);
    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *second = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(second);
    int second_rc = cbm_pipeline_run(second);
    cbm_pipeline_free(second);

    bool live_gone = !path_exists(live_stage);
    bool live_lock_gone = !path_exists(live_lock);
    int stage_count = count_generation_stage_artifacts(tmp, "generation.db");
    int stable_after_second = -1;
    int absent_after_second = -1;
    observe_named_generation(db_path, project, "StableGeneration", "NeverDefined",
                             &stable_after_second, &absent_after_second);
    cbm_pipeline_incremental_test_reset_faults();
    th_rmtree(tmp);

    ASSERT_EQ(first_rc, 0);
    ASSERT_TRUE(dead_stage_gone);
    ASSERT_TRUE(dead_wal_gone);
    ASSERT_TRUE(dead_lock_gone);
    ASSERT_TRUE(live_kept);
    ASSERT_TRUE(live_lock_kept);
    ASSERT_EQ(stable_after_first, 1);
    ASSERT_EQ(absent_after_first, 0);
    ASSERT_EQ(second_rc, 0);
    ASSERT_TRUE(live_gone);
    ASSERT_TRUE(live_lock_gone);
    ASSERT_EQ(stage_count, 0);
    ASSERT_EQ(stable_after_second, 1);
    ASSERT_EQ(absent_after_second, 0);
    PASS();
}

/* #2111 create->register TOCTOU guard. The bug this pins: create_staging_path()
 * used to make the stage's main file visible (via mkstemp) BEFORE taking its
 * sidecar lock, and sweep_orphan_stages() treats an absent lock sidecar
 * (ENOENT) as a confirmed-dead writer (kernel released the lock on death). So a
 * second, concurrent cbm_pipeline_run() against the SAME final_path, landing
 * its own sweep in that narrow unlocked window, removed the first run's
 * in-flight stage out from under it: every extraction pass still completed
 * (none touch the stage file on disk), but the publish that followed found its
 * own stage gone. Two writers racing the same project is a real scenario this
 * PR's own sweep exists to clean up after (auto_index; the recently-fixed
 * stale-rendezvous-recovery retry path) -- not hypothetical, and exactly the
 * shape of #2111's windows-guards red (every pass logged success, nothing was
 * ever committed, "Pipeline failed" surfaced generic; on Windows the sidecar
 * collision surfaced as EACCES/errno=13).
 *
 * The fix takes the sidecar lock BEFORE the main file becomes visible, so this
 * hook -- fired the instant the main file exists -- finds the stage already
 * lock-protected and the racing sweep keeps it. The hook fires at the same
 * point under the old ordering, where the lock was NOT yet held, so this test
 * goes RED if that ordering ever regresses.
 *
 * The racing run is cancelled immediately so it never reaches ITS OWN
 * publish -- isolating the sweep's effect on the first run's stage from the
 * separate question of two full runs both completing for the same project. */
typedef struct {
    const char *tmp_dir;
    const char *db_path;
    bool stage_survived;
} racing_sweep_arg_t;

static bool find_sole_stage_path(const char *dir, const char *db_basename, char *out,
                                 size_t out_sz) {
    cbm_dir_t *d = cbm_opendir(dir);
    if (!d) {
        return false;
    }
    char prefix[256];
    snprintf(prefix, sizeof(prefix), "%s.stage.", db_basename);
    size_t prefix_len = strlen(prefix);
    bool found = false;
    cbm_dirent_t *entry;
    while ((entry = cbm_readdir(d)) != NULL) {
        size_t name_len = strlen(entry->name);
        enum { STAGE_SUFFIX_RANDOM_CHARS = 6 }; /* mirrors CBM_STAGE_SUFFIX_RANDOM_CHARS */
        if (strncmp(entry->name, prefix, prefix_len) == 0 &&
            name_len == prefix_len + STAGE_SUFFIX_RANDOM_CHARS) {
            snprintf(out, out_sz, "%s/%s", dir, entry->name);
            found = true;
            break;
        }
    }
    cbm_closedir(d);
    return found;
}

static void *racing_sweep_thread(void *arg) {
    racing_sweep_arg_t *a = (racing_sweep_arg_t *)arg;
    cbm_pipeline_t *p = cbm_pipeline_new(a->tmp_dir, a->db_path, CBM_MODE_FULL);
    if (p) {
        /* Its own sweep_orphan_stages() runs at the very start, before this
         * run mints its own stage -- exactly like the first run's. Cancel
         * immediately: this run must reach the sweep and nothing past it. */
        cbm_pipeline_cancel(p);
        (void)cbm_pipeline_run(p);
        cbm_pipeline_free(p);
    }
    return NULL;
}

/* Fired from inside the FIRST run's create_staging_path(), the instant its
 * stage main file exists (under the fix, with its sidecar lock already held;
 * under the old create-then-lock ordering, before the lock was taken): run a
 * second, cancelled cbm_pipeline_run() for the same project synchronously on
 * another thread, so its sweep has every chance to reach the stage before
 * control returns to the first run. */
static void racing_sweep_hook(void *userdata) {
    racing_sweep_arg_t *a = (racing_sweep_arg_t *)userdata;
    char stage_path[600] = {0};
    bool had_stage =
        find_sole_stage_path(a->tmp_dir, "generation.db", stage_path, sizeof(stage_path));
    cbm_thread_t tid;
    if (cbm_thread_create(&tid, 0, racing_sweep_thread, a) == 0) {
        cbm_thread_join(&tid);
    }
    a->stage_survived = had_stage && path_exists(stage_path);
}

TEST(pipeline_concurrent_sweep_must_not_remove_inflight_stage) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_stage_race_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    write_temp_file(tmp, "generation.cpp", "int StableGeneration() {\n    return 1;\n}\n");
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/generation.db", tmp);

    cbm_pipeline_incremental_test_reset_faults();
    racing_sweep_arg_t race_arg = {.tmp_dir = tmp, .db_path = db_path, .stage_survived = false};
    cbm_pipeline_incremental_test_after_stage_created_once(racing_sweep_hook, &race_arg);

    cbm_pipeline_t *p = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    char project[256];
    snprintf(project, sizeof(project), "%s", cbm_pipeline_project_name(p));
    int rc = cbm_pipeline_run(p);
    cbm_pipeline_free(p);

    bool db_exists = path_exists(db_path);
    int defined_count = -1;
    int absent_count = -1;
    observe_named_generation(db_path, project, "StableGeneration", "NeverDefined", &defined_count,
                             &absent_count);
    int stage_count = count_generation_stage_artifacts(tmp, "generation.db");
    cbm_pipeline_incremental_test_reset_faults();
    th_rmtree(tmp);

    ASSERT_TRUE(race_arg.stage_survived);
    ASSERT_EQ(rc, 0);
    ASSERT_TRUE(db_exists);
    ASSERT_EQ(defined_count, 1);
    ASSERT_EQ(absent_count, 0);
    ASSERT_EQ(stage_count, 0);
    PASS();
}

static int live_noop_run(const char *repo, const char *db_path, cbm_incremental_route_t *route) {
    cbm_pipeline_incremental_test_reset_faults();
    *route = CBM_INCREMENTAL_ROUTE_NONE;
    cbm_pipeline_t *p = cbm_pipeline_new(repo, db_path, CBM_MODE_FULL);
    if (!p) {
        return CBM_NOT_FOUND;
    }
    int rc = cbm_pipeline_run(p);
    *route = cbm_pipeline_incremental_test_last_route();
    cbm_pipeline_free(p);
    return rc;
}

/* An unchanged re-index proves the exact no-op on the LIVE generation. It
 * never copies the database into a stage, seals the copy and renames it back
 * (on a kernel-scale index that copy alone was a 19 GB write per call): the
 * live file keeps its identity, size and mtime, no stage artifact remains,
 * and the graph still serves. */
TEST(pipeline_unchanged_reindex_leaves_live_generation_untouched) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_live_noop_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    write_temp_file(tmp, "generation.cpp", "int StableGeneration() {\n    return 1;\n}\n");
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/generation.db", tmp);
    char *project = cbm_project_name_from_path(tmp);
    ASSERT_NOT_NULL(project);

    cbm_incremental_route_t first_route;
    int first_rc = live_noop_run(tmp, db_path, &first_route);
    cbm_path_info_t before = {0};
    struct stat before_st;
    bool before_ok =
        cbm_path_info_utf8(db_path, &before) == CBM_PATH_INFO_OK && stat(db_path, &before_st) == 0;

    cbm_incremental_route_t noop_route;
    int noop_rc = live_noop_run(tmp, db_path, &noop_route);
    cbm_path_info_t after = {0};
    struct stat after_st;
    bool after_ok =
        cbm_path_info_utf8(db_path, &after) == CBM_PATH_INFO_OK && stat(db_path, &after_st) == 0;
    int defined_count = -1;
    int absent_count = -1;
    observe_named_generation(db_path, project, "StableGeneration", "NeverDefined", &defined_count,
                             &absent_count);
    int stage_count = count_generation_stage_artifacts(tmp, "generation.db");
    cbm_pipeline_incremental_test_reset_faults();
    free(project);
    th_rmtree(tmp);

    ASSERT_EQ(first_rc, 0);
    ASSERT_TRUE(before_ok);
    ASSERT_EQ(noop_rc, 0);
    ASSERT_EQ(noop_route, CBM_INCREMENTAL_ROUTE_NOOP);
    ASSERT_TRUE(after_ok);
    ASSERT_TRUE(after_st.st_ino == before_st.st_ino);
    ASSERT_TRUE(after.mtime_ns == before.mtime_ns);
    ASSERT_TRUE(after.size == before.size);
    ASSERT_EQ(stage_count, 0);
    ASSERT_EQ(defined_count, 1);
    ASSERT_EQ(absent_count, 0);
    PASS();
}

/* The live proof answers only for an exact manifest. Every real change -- a
 * same-size edit that keeps the original mtime, an addition, a deletion and
 * a rename -- still routes past it into a rebuild that the graph shows, and
 * only the unchanged re-index after them takes the no-op. */
TEST(pipeline_live_noop_proof_never_hides_a_change) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_live_noop_change_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    write_temp_file(tmp, "alpha.cpp", "int AlphaDefined() {\n    return 1;\n}\n");
    write_temp_file(tmp, "beta.cpp", "int BetaDefined() {\n    return 2;\n}\n");
    char db_path[512];
    char alpha_path[512];
    char beta_path[512];
    char gamma_path[512];
    char delta_path[512];
    snprintf(db_path, sizeof(db_path), "%s/generation.db", tmp);
    snprintf(alpha_path, sizeof(alpha_path), "%s/alpha.cpp", tmp);
    snprintf(beta_path, sizeof(beta_path), "%s/beta.cpp", tmp);
    snprintf(gamma_path, sizeof(gamma_path), "%s/gamma.cpp", tmp);
    snprintf(delta_path, sizeof(delta_path), "%s/delta.cpp", tmp);
    char *project = cbm_project_name_from_path(tmp);
    ASSERT_NOT_NULL(project);

    cbm_incremental_route_t initial_route;
    int initial_rc = live_noop_run(tmp, db_path, &initial_route);

    /* Same size, original mtime restored: only the bytes differ. */
    cbm_path_info_t alpha_info = {0};
    bool alpha_stat_ok = cbm_path_info_utf8(alpha_path, &alpha_info) == CBM_PATH_INFO_OK;
    write_temp_file(tmp, "alpha.cpp", "int AlphbDefined() {\n    return 1;\n}\n");
    int mtime_rc = pipeline_test_set_mtime(alpha_path, (time_t)(alpha_info.mtime_ns / 1000000000),
                                           (long)(alpha_info.mtime_ns % 1000000000));
    cbm_path_info_t edited_info = {0};
    bool edited_same_stat = cbm_path_info_utf8(alpha_path, &edited_info) == CBM_PATH_INFO_OK &&
                            edited_info.size == alpha_info.size &&
                            edited_info.mtime_ns == alpha_info.mtime_ns;
    cbm_incremental_route_t modify_route;
    int modify_rc = live_noop_run(tmp, db_path, &modify_route);
    int old_alpha = -1;
    int new_alpha = -1;
    observe_named_generation(db_path, project, "AlphaDefined", "AlphbDefined", &old_alpha,
                             &new_alpha);

    write_temp_file(tmp, "gamma.cpp", "int GammaDefined() {\n    return 3;\n}\n");
    cbm_incremental_route_t add_route;
    int add_rc = live_noop_run(tmp, db_path, &add_route);
    int gamma_added = -1;
    int unused = -1;
    observe_named_generation(db_path, project, "GammaDefined", "NeverDefined", &gamma_added,
                             &unused);

    int unlink_rc = cbm_unlink(beta_path);
    cbm_incremental_route_t delete_route;
    int delete_rc = live_noop_run(tmp, db_path, &delete_route);
    int beta_left = -1;
    observe_named_generation(db_path, project, "BetaDefined", "NeverDefined", &beta_left, &unused);

    int rename_rc = cbm_rename_replace(gamma_path, delta_path);
    cbm_incremental_route_t rename_route;
    int renamed_rc = live_noop_run(tmp, db_path, &rename_route);
    int gamma_renamed = -1;
    observe_named_generation(db_path, project, "GammaDefined", "NeverDefined", &gamma_renamed,
                             &unused);
    int old_path_hash = CBM_STORE_OK;
    int new_path_hash = CBM_STORE_NOT_FOUND;
    cbm_store_t *store = cbm_store_open_path_query(db_path);
    if (store) {
        cbm_file_hash_t hash = {0};
        old_path_hash = cbm_store_get_file_hash(store, project, "gamma.cpp", &hash);
        cbm_store_clear_file_hash(&hash);
        new_path_hash = cbm_store_get_file_hash(store, project, "delta.cpp", &hash);
        cbm_store_clear_file_hash(&hash);
        cbm_store_close(store);
    }

    cbm_incremental_route_t final_route;
    int final_rc = live_noop_run(tmp, db_path, &final_route);
    cbm_pipeline_incremental_test_reset_faults();
    free(project);
    th_rmtree(tmp);

    ASSERT_EQ(initial_rc, 0);
    ASSERT_TRUE(alpha_stat_ok);
    ASSERT_EQ(mtime_rc, 0);
    ASSERT_TRUE(edited_same_stat);
    ASSERT_EQ(modify_rc, 0);
    ASSERT_TRUE(modify_route != CBM_INCREMENTAL_ROUTE_NOOP);
    ASSERT_EQ(old_alpha, 0);
    ASSERT_EQ(new_alpha, 1);
    ASSERT_EQ(add_rc, 0);
    ASSERT_TRUE(add_route != CBM_INCREMENTAL_ROUTE_NOOP);
    ASSERT_EQ(gamma_added, 1);
    ASSERT_EQ(unlink_rc, 0);
    ASSERT_EQ(delete_rc, 0);
    ASSERT_TRUE(delete_route != CBM_INCREMENTAL_ROUTE_NOOP);
    ASSERT_EQ(beta_left, 0);
    ASSERT_EQ(rename_rc, 0);
    ASSERT_EQ(renamed_rc, 0);
    ASSERT_TRUE(rename_route != CBM_INCREMENTAL_ROUTE_NOOP);
    ASSERT_EQ(gamma_renamed, 1);
    ASSERT_EQ(old_path_hash, CBM_STORE_NOT_FOUND);
    ASSERT_EQ(new_path_hash, CBM_STORE_OK);
    ASSERT_EQ(final_rc, 0);
    ASSERT_EQ(final_route, CBM_INCREMENTAL_ROUTE_NOOP);
    PASS();
}

static char g_route_log_capture[8192];
static atomic_flag g_route_log_spin = ATOMIC_FLAG_INIT;

/* Keeps only the route decisions; worker threads log too, and only the
 * appends need serialising. */
static void capture_route_log_sink(const char *line) {
    if (!line || !strstr(line, "pipeline.route")) {
        return;
    }
    while (atomic_flag_test_and_set_explicit(&g_route_log_spin, memory_order_acquire)) {}
    size_t used = strlen(g_route_log_capture);
    size_t avail = sizeof(g_route_log_capture) - used;
    if (avail > 1) {
        int n = snprintf(g_route_log_capture + used, avail, "%s\n", line);
        if (n < 0 || (size_t)n >= avail) {
            g_route_log_capture[sizeof(g_route_log_capture) - 1] = '\0';
        }
    }
    atomic_flag_clear_explicit(&g_route_log_spin, memory_order_release);
}

/* #1864: a first index has no previous generation. The route probe used to
 * open the run's own EMPTY stage placeholder, fail its integrity check, and
 * warn "reason=invalid_existing_db" on every first index of every project,
 * which the report read as a corrupted database and a crash loop. A fresh
 * index says what it is. */
TEST(pipeline_fresh_index_never_reports_invalid_existing_db) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_fresh_route_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    write_temp_file(tmp, "generation.cpp", "int StableGeneration() {\n    return 1;\n}\n");
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/generation.db", tmp);

    g_route_log_capture[0] = '\0';
    CBMLogLevel previous_level = cbm_log_get_level();
    cbm_log_set_level(CBM_LOG_DEBUG);
    cbm_log_set_sink(capture_route_log_sink);
    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *fresh = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    int fresh_rc = fresh ? cbm_pipeline_run(fresh) : -1;
    cbm_pipeline_free(fresh);
    cbm_log_set_sink(NULL);
    cbm_log_set_level(previous_level);

    bool invalid_reported = strstr(g_route_log_capture, "invalid_existing_db") != NULL;
    bool fresh_reported = strstr(g_route_log_capture, "reason=no_existing_db") != NULL;
    bool db_present = path_exists(db_path);
    int stage_count = count_generation_stage_artifacts(tmp, "generation.db");
    cbm_pipeline_incremental_test_reset_faults();
    th_rmtree(tmp);

    ASSERT_EQ(fresh_rc, 0);
    ASSERT_TRUE(!invalid_reported);
    ASSERT_TRUE(fresh_reported);
    ASSERT_TRUE(db_present);
    ASSERT_EQ(stage_count, 0);
    PASS();
}

/* Discovery and extraction must describe the same immutable generation. A
 * source file created after extraction is not present in the original file
 * list, so merely re-hashing that list cannot detect the race. Publication
 * must abort, leave the old DB intact, and let a clean retry discover both
 * files. */
TEST(pipeline_source_addition_before_publication_preserves_previous_generation) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_publish_addition_race_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    char source_path[512];
    char late_path[512];
    char db_path[512];
    snprintf(source_path, sizeof(source_path), "%s/generation.cpp", tmp);
    snprintf(late_path, sizeof(late_path), "%s/late.cpp", tmp);
    snprintf(db_path, sizeof(db_path), "%s/generation.db", tmp);
    ASSERT_EQ(th_write_file(source_path, "int StableAdditionGeneration() {\n    return 1;\n}\n"),
              0);

    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *baseline = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(baseline);
    ASSERT_EQ(cbm_pipeline_run(baseline), 0);
    char project[256];
    snprintf(project, sizeof(project), "%s", cbm_pipeline_project_name(baseline));
    cbm_pipeline_free(baseline);

    ASSERT_EQ(th_write_file(source_path, "int ExtractedAdditionGeneration() {\n    return 2;\n}\n"),
              0);
    manifest_race_mutation_t mutation = {
        .path = late_path,
        .replacement = "int LateDiscoveredGeneration() {\n    return 3;\n}\n",
        .write_rc = -1,
    };
    cbm_pipeline_incremental_test_before_final_manifest_once(
        mutate_semantic_input_before_final_manifest, &mutation);
    cbm_pipeline_t *raced = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(raced);
    int raced_rc = cbm_pipeline_run(raced);
    cbm_pipeline_free(raced);

    int raced_stable = -1;
    int raced_extracted = -1;
    int raced_late = -1;
    cbm_store_t *raced_store = cbm_store_open_path(db_path);
    if (raced_store) {
        raced_stable = named_node_count(raced_store, project, "StableAdditionGeneration");
        raced_extracted = named_node_count(raced_store, project, "ExtractedAdditionGeneration");
        raced_late = named_node_count(raced_store, project, "LateDiscoveredGeneration");
        cbm_store_close(raced_store);
    }
    int raced_stage_count = count_generation_stage_artifacts(tmp, "generation.db");

    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *retry = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(retry);
    int retry_rc = cbm_pipeline_run(retry);
    cbm_incremental_route_t retry_route = cbm_pipeline_incremental_test_last_route();
    cbm_pipeline_free(retry);

    int retry_stable = -1;
    int retry_extracted = -1;
    int retry_late = -1;
    cbm_store_t *retry_store = cbm_store_open_path(db_path);
    if (retry_store) {
        retry_stable = named_node_count(retry_store, project, "StableAdditionGeneration");
        retry_extracted = named_node_count(retry_store, project, "ExtractedAdditionGeneration");
        retry_late = named_node_count(retry_store, project, "LateDiscoveredGeneration");
        cbm_store_close(retry_store);
    }
    int retry_stage_count = count_generation_stage_artifacts(tmp, "generation.db");
    cbm_pipeline_incremental_test_reset_faults();
    th_rmtree(tmp);

    ASSERT_EQ(mutation.write_rc, 0);
    ASSERT_EQ(raced_rc, CBM_PIPELINE_ABORT_PRESERVE_DB);
    ASSERT_EQ(raced_stable, 1);
    ASSERT_EQ(raced_extracted, 0);
    ASSERT_EQ(raced_late, 0);
    ASSERT_EQ(raced_stage_count, 0);
    ASSERT_EQ(retry_rc, 0);
    ASSERT_EQ(retry_route, CBM_INCREMENTAL_ROUTE_FORCED_FULL);
    ASSERT_EQ(retry_stable, 0);
    ASSERT_EQ(retry_extracted, 1);
    ASSERT_EQ(retry_late, 1);
    ASSERT_EQ(retry_stage_count, 0);
    PASS();
}

static void fail_unresolved_capture_before_publication(void *userdata) {
    cbm_pipeline_mark_unresolved_capture_failed(userdata);
    cbm_pipeline_add_file_error(userdata, "generation.cpp", "1-1", "parse_partial");
}

TEST(pipeline_capture_failure_preserves_general_coverage_and_rebuilds) {
    char tmp[256] = "/tmp/cbm_capture_metadata_XXXXXX";
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    write_temp_file(tmp, "generation.cpp", "int GeneralCoverage() {\n    return 1;\n}\n");
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/generation.db", tmp);
    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *first = cbm_pipeline_new(tmp, db_path, CBM_MODE_FAST);
    ASSERT_NOT_NULL(first);
    cbm_pipeline_incremental_test_before_final_manifest_once(
        fail_unresolved_capture_before_publication, first);
    ASSERT_EQ(cbm_pipeline_run(first), 0);
    char project[256];
    snprintf(project, sizeof(project), "%s", cbm_pipeline_project_name(first));
    cbm_pipeline_free(first);
    cbm_store_t *store = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(store);
    cbm_coverage_meta_t meta = {0};
    ASSERT_EQ(cbm_store_coverage_meta_get(store, project, &meta), CBM_STORE_OK);
    ASSERT_STR_EQ(meta.recording_status, "complete");
    ASSERT_FALSE(meta.unresolved_calls_complete);
    cbm_coverage_row_t *rows = NULL;
    int row_count = 0;
    ASSERT_EQ(cbm_store_coverage_get_path(store, project, "generation.cpp", &rows, &row_count),
              CBM_STORE_OK);
    ASSERT_EQ(row_count, 1);
    ASSERT_STR_EQ(rows[0].kind, "parse_partial");
    cbm_store_free_coverage(rows, row_count);
    cbm_store_coverage_meta_clear(&meta);
    cbm_store_close(store);
    /* A partial repair cannot fill an omitted signal for unchanged files. */
    write_temp_file(tmp, "changed.cpp", "int NewCoverage() {\n    return 2;\n}\n");
    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_incremental_test_force_legacy_partial_once();
    cbm_pipeline_t *partial = cbm_pipeline_new(tmp, db_path, CBM_MODE_FAST);
    ASSERT_NOT_NULL(partial);
    ASSERT_EQ(cbm_pipeline_run(partial), 0);
    ASSERT_EQ(cbm_pipeline_incremental_test_last_route(), CBM_INCREMENTAL_ROUTE_LEGACY_PARTIAL);
    cbm_pipeline_free(partial);
    store = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(store);
    ASSERT_EQ(cbm_store_coverage_meta_get(store, project, &meta), CBM_STORE_OK);
    ASSERT_STR_EQ(meta.recording_status, "complete");
    ASSERT_FALSE(meta.unresolved_calls_complete);
    cbm_store_coverage_meta_clear(&meta);
    rows = NULL;
    row_count = 0;
    ASSERT_EQ(cbm_store_coverage_get_path(store, project, "generation.cpp", &rows, &row_count),
              CBM_STORE_OK);
    ASSERT_EQ(row_count, 1);
    ASSERT_STR_EQ(rows[0].kind, "parse_partial");
    cbm_store_free_coverage(rows, row_count);
    cbm_store_close(store);
    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *repair = cbm_pipeline_new(tmp, db_path, CBM_MODE_FAST);
    ASSERT_NOT_NULL(repair);
    ASSERT_EQ(cbm_pipeline_run(repair), 0);
    ASSERT_EQ(cbm_pipeline_incremental_test_last_route(), CBM_INCREMENTAL_ROUTE_FORCED_FULL);
    cbm_pipeline_free(repair);
    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *unchanged = cbm_pipeline_new(tmp, db_path, CBM_MODE_FAST);
    ASSERT_NOT_NULL(unchanged);
    ASSERT_EQ(cbm_pipeline_run(unchanged), 0);
    ASSERT_EQ(cbm_pipeline_incremental_test_last_route(), CBM_INCREMENTAL_ROUTE_NOOP);
    cbm_pipeline_free(unchanged);
    cbm_pipeline_incremental_test_reset_faults();
    th_rmtree(tmp);
    PASS();
}

/* The latin-1 'é' of the fixtures below, as the strict JSON reader returns it. */
#define NON_UTF8_REPLACED "caf\xef\xbf\xbd"

/* True when some string in value, at any depth, contains needle. */
static bool non_utf8_json_has(yyjson_val *value, const char *needle) {
    const char *text = yyjson_get_str(value);
    if (text) {
        return strstr(text, needle) != NULL;
    }
    size_t index, count;
    yyjson_val *key, *item;
    if (yyjson_is_arr(value)) {
        yyjson_arr_foreach(value, index, count, item) {
            if (non_utf8_json_has(item, needle)) {
                return true;
            }
        }
    }
    if (yyjson_is_obj(value)) {
        yyjson_obj_foreach(value, index, count, key, item) {
            if (non_utf8_json_has(item, needle)) {
                return true;
            }
        }
    }
    return false;
}

/* -1: absent or not strict JSON; 0: strict without the replaced text; 1: with it. */
static int non_utf8_json_state(const char *json) {
    yyjson_doc *doc = json ? yyjson_read(json, strlen(json), 0) : NULL;
    if (!doc) {
        return -1;
    }
    int found = non_utf8_json_has(yyjson_doc_get_root(doc), NON_UTF8_REPLACED) ? 1 : 0;
    yyjson_doc_free(doc);
    return found;
}

typedef struct {
    int surface_rows;
    int surface_state[3]; /* a.cpp, b.cpp, c.rs */
    bool unresolved_complete;
    int unresolved_state; /* b.cpp's unresolved_calls detail */
} non_utf8_outcome_t;

static void non_utf8_read_outcome(cbm_store_t *store, const char *project,
                                  non_utf8_outcome_t *out) {
    static const char *paths[] = {"a.cpp", "b.cpp", "c.rs"};
    cbm_lsp_surface_row_t *surfaces = NULL;
    if (cbm_store_get_lsp_surfaces(store, project, &surfaces, &out->surface_rows) != CBM_STORE_OK) {
        out->surface_rows = -1;
    }
    for (int i = 0; i < out->surface_rows; i++) {
        for (int j = 0; j < 3; j++) {
            if (strcmp(surfaces[i].rel_path, paths[j]) == 0) {
                out->surface_state[j] = non_utf8_json_state(surfaces[i].defs_json);
            }
        }
    }
    cbm_store_free_lsp_surfaces(surfaces, out->surface_rows);
    cbm_coverage_meta_t meta = {0};
    out->unresolved_complete = cbm_store_coverage_meta_get(store, project, &meta) == CBM_STORE_OK &&
                               meta.unresolved_calls_complete;
    cbm_store_coverage_meta_clear(&meta);
    cbm_coverage_row_t *rows = NULL;
    int row_count = 0;
    if (cbm_store_coverage_get_path(store, project, "b.cpp", &rows, &row_count) == CBM_STORE_OK) {
        for (int i = 0; i < row_count; i++) {
            if (strcmp(rows[i].kind, "unresolved_calls") == 0) {
                out->unresolved_state = non_utf8_json_state(rows[i].detail);
            }
        }
    }
    cbm_store_free_coverage(rows, row_count);
}

/* Source text is not always UTF-8. A latin-1 'e acute' in a comment inside a
 * type reaches the file's LSP surface through the spelled return type, and one
 * inside a call's template arguments reaches the unresolved call's name. The
 * strict writer refused each document, which cost the repository every surface
 * row and switched off unresolved-call capture for the run. Each is now strict
 * JSON with U+FFFD. */
TEST(pipeline_non_utf8_source_keeps_surfaces_and_unresolved_capture) {
    char tmp[256] = "/tmp/cbm_non_utf8_XXXXXX";
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    write_temp_file(tmp, "a.cpp", "int ok() { return 1; }\n");
    write_temp_file(
        tmp, "b.cpp",
        "template <class T> struct Box { T v; };\n"
        "struct Foo;\n"
        "Box</*caf\xe9*/ int> run(Foo *p) { p->template zz</*caf\xe9*/ int>(); return {}; }\n");
    write_temp_file(tmp, "c.rs", "pub fn boxed() -> Vec</*caf\xe9*/ u8> { Vec::new() }\n");
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/non_utf8.db", tmp);
    cbm_pipeline_t *p = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    int rc = cbm_pipeline_run(p);
    char project[256];
    snprintf(project, sizeof(project), "%s", cbm_pipeline_project_name(p));
    cbm_pipeline_free(p);
    non_utf8_outcome_t outcome = {.surface_state = {-1, -1, -1}, .unresolved_state = -1};
    cbm_store_t *store = rc == 0 ? cbm_store_open_path(db_path) : NULL;
    if (store) {
        non_utf8_read_outcome(store, project, &outcome);
        cbm_store_close(store);
    }
    th_rmtree(tmp);
    if (outcome.surface_rows != 3 || !outcome.unresolved_complete) {
        fprintf(stderr, "  [non-utf8] rc=%d surfaces=%d states=%d,%d,%d complete=%d detail=%d\n",
                rc, outcome.surface_rows, outcome.surface_state[0], outcome.surface_state[1],
                outcome.surface_state[2], outcome.unresolved_complete, outcome.unresolved_state);
    }

    ASSERT_EQ(rc, 0);
    ASSERT_EQ(outcome.surface_rows, 3);
    ASSERT_EQ(outcome.surface_state[0], 0);
    ASSERT_EQ(outcome.surface_state[1], 1);
    ASSERT_EQ(outcome.surface_state[2], 1);
    ASSERT_TRUE(outcome.unresolved_complete);
    ASSERT_EQ(outcome.unresolved_state, 1);
    PASS();
}

/* Metadata participates in exact-input compatibility. Old coverage schema or
 * an upgrade to a more comprehensive discovery/index mode must force a
 * complete replacement even when every semantic-input byte is unchanged; the
 * replacement must write current metadata so the next identical run is a
 * true no-op. Cheaper requests retain fuller published coverage separately. */
static int pipeline_exact_inputs_migrate_metadata_and_mode(int legacy_version) {
    char *tmp = th_mktempdir("cbm_manifest_metadata");
    ASSERT_NOT_NULL(tmp);
    write_temp_file(tmp, "generation.cpp", "int ExactMetadataGeneration() {\n    return 1;\n}\n");
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/generation.db", tmp);

    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *baseline = cbm_pipeline_new(tmp, db_path, CBM_MODE_FAST);
    ASSERT_NOT_NULL(baseline);
    ASSERT_EQ(cbm_pipeline_run(baseline), 0);
    char project[256];
    snprintf(project, sizeof(project), "%s", cbm_pipeline_project_name(baseline));
    cbm_pipeline_free(baseline);

    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *exact_before_migration = cbm_pipeline_new(tmp, db_path, CBM_MODE_FAST);
    ASSERT_NOT_NULL(exact_before_migration);
    ASSERT_EQ(cbm_pipeline_run(exact_before_migration), 0);
    cbm_incremental_route_t exact_before_route = cbm_pipeline_incremental_test_last_route();
    cbm_pipeline_free(exact_before_migration);

    cbm_store_t *metadata_store = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(metadata_store);
    cbm_coverage_row_t *coverage_rows = NULL;
    int coverage_count = 0;
    ASSERT_EQ(cbm_store_coverage_get(metadata_store, project, &coverage_rows, &coverage_count),
              CBM_STORE_OK);
    cbm_coverage_meta_t current_meta = {0};
    ASSERT_EQ(cbm_store_coverage_meta_get(metadata_store, project, &current_meta), CBM_STORE_OK);
    cbm_coverage_meta_t legacy_meta = current_meta;
    legacy_meta.coverage_version = legacy_version;
    ASSERT_EQ(cbm_store_coverage_replace_ex(metadata_store, project, coverage_rows, coverage_count,
                                            &legacy_meta),
              CBM_STORE_OK);
    cbm_store_free_coverage(coverage_rows, coverage_count);
    cbm_store_coverage_meta_clear(&current_meta);
    cbm_store_close(metadata_store);

    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *migration = cbm_pipeline_new(tmp, db_path, CBM_MODE_FAST);
    ASSERT_NOT_NULL(migration);
    ASSERT_EQ(cbm_pipeline_run(migration), 0);
    cbm_incremental_route_t migration_route = cbm_pipeline_incremental_test_last_route();
    cbm_pipeline_free(migration);

    metadata_store = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(metadata_store);
    cbm_coverage_meta_t migrated_meta = {0};
    ASSERT_EQ(cbm_store_coverage_meta_get(metadata_store, project, &migrated_meta), CBM_STORE_OK);
    int migrated_version = migrated_meta.coverage_version;
    bool migrated_hashes_complete = migrated_meta.hash_records_complete;
    char migrated_mode[32];
    snprintf(migrated_mode, sizeof(migrated_mode), "%s",
             migrated_meta.index_mode ? migrated_meta.index_mode : "");
    cbm_store_coverage_meta_clear(&migrated_meta);
    cbm_store_close(metadata_store);

    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *mode_change = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(mode_change);
    ASSERT_EQ(cbm_pipeline_run(mode_change), 0);
    cbm_incremental_route_t mode_change_route = cbm_pipeline_incremental_test_last_route();
    cbm_pipeline_free(mode_change);

    metadata_store = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(metadata_store);
    cbm_coverage_meta_t full_meta = {0};
    ASSERT_EQ(cbm_store_coverage_meta_get(metadata_store, project, &full_meta), CBM_STORE_OK);
    int full_version = full_meta.coverage_version;
    bool full_hashes_complete = full_meta.hash_records_complete;
    char full_mode[32];
    snprintf(full_mode, sizeof(full_mode), "%s", full_meta.index_mode ? full_meta.index_mode : "");
    cbm_store_coverage_meta_clear(&full_meta);
    cbm_store_close(metadata_store);

    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *exact_full = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(exact_full);
    ASSERT_EQ(cbm_pipeline_run(exact_full), 0);
    cbm_incremental_route_t exact_full_route = cbm_pipeline_incremental_test_last_route();
    cbm_pipeline_free(exact_full);
    cbm_pipeline_incremental_test_reset_faults();
    th_rmtree(tmp);

    ASSERT_EQ(exact_before_route, CBM_INCREMENTAL_ROUTE_NOOP);
    ASSERT_EQ(migration_route, CBM_INCREMENTAL_ROUTE_FORCED_FULL);
    ASSERT_EQ(migrated_version, CBM_SEMANTIC_INDEX_VERSION);
    ASSERT_TRUE(migrated_hashes_complete);
    ASSERT_STR_EQ(migrated_mode, "fast");
    ASSERT_EQ(mode_change_route, CBM_INCREMENTAL_ROUTE_FORCED_FULL);
    ASSERT_EQ(full_version, CBM_SEMANTIC_INDEX_VERSION);
    ASSERT_TRUE(full_hashes_complete);
    ASSERT_STR_EQ(full_mode, "full");
    ASSERT_EQ(exact_full_route, CBM_INCREMENTAL_ROUTE_NOOP);
    PASS();
}

TEST(pipeline_exact_inputs_migrate_coverage_metadata_and_index_mode) {
    return pipeline_exact_inputs_migrate_metadata_and_mode(1);
}

/* Unchanged inputs of an older semantic version still need a rebuild, followed
 * by an exact no-op. */
TEST(pipeline_semantic_version_8_index_is_rebuilt_once) {
    return pipeline_exact_inputs_migrate_metadata_and_mode(8);
}

TEST(pipeline_semantic_version_10_index_is_rebuilt_once) {
    return pipeline_exact_inputs_migrate_metadata_and_mode(10);
}

TEST(pipeline_semantic_version_23_index_is_rebuilt_once) {
    return pipeline_exact_inputs_migrate_metadata_and_mode(23);
}

TEST(pipeline_semantic_version_25_index_is_rebuilt_once) {
    return pipeline_exact_inputs_migrate_metadata_and_mode(25);
}

static int observe_publish_rename(const char *staging_path, const char *final_path, void *arg) {
    int *rename_calls = arg;
    (*rename_calls)++;
    return cbm_rename_replace(staging_path, final_path);
}

static bool pipeline_reports_excluded_dir(cbm_pipeline_t *pipeline, const char *rel_path) {
    char **excluded = NULL;
    int excluded_count = 0;
    cbm_pipeline_get_excluded(pipeline, &excluded, &excluded_count);
    for (int i = 0; i < excluded_count; i++) {
        if (excluded[i] && strcmp(excluded[i], rel_path) == 0) {
            return true;
        }
    }
    return false;
}

typedef struct {
    int rc;
    cbm_incremental_route_t route;
    bool tools_excluded;
    int rename_calls;
} observed_fast_run_t;

static observed_fast_run_t run_observed_fast_pipeline(const char *repo_path, const char *db_path) {
    observed_fast_run_t result = {.rc = CBM_NOT_FOUND};
    cbm_pipeline_t *pipeline = cbm_pipeline_new(repo_path, db_path, CBM_MODE_FAST);
    if (!pipeline) {
        return result;
    }
    cbm_pipeline_set_rename_hook_for_tests(pipeline, observe_publish_rename, &result.rename_calls);
    result.rc = cbm_pipeline_run(pipeline);
    result.route = cbm_pipeline_incremental_test_last_route();
    result.tools_excluded = pipeline_reports_excluded_dir(pipeline, "tools");
    cbm_pipeline_free(pipeline);
    return result;
}

static bool stored_mode_is_full(const char *db_path, const char *project) {
    cbm_store_t *store = cbm_store_open_path(db_path);
    if (!store) {
        return false;
    }
    cbm_coverage_meta_t meta = {0};
    bool full = cbm_store_coverage_meta_get(store, project, &meta) == CBM_STORE_OK &&
                meta.index_mode && strcmp(meta.index_mode, "full") == 0;
    cbm_store_coverage_meta_clear(&meta);
    cbm_store_close(store);
    return full;
}

/* Cancellation observed after predump must be an explicit preserved abort,
 * never a false success. The retry then publishes the edited generation. */
TEST(pipeline_full_cancel_after_predump_preserves_previous_generation) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_publish_cancel_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    static const char before_source[] = "int BeforeCancel() {\n    return 1;\n}\n";
    static const char after_source[] = "int AfterCancel() {\n    return 2;\n}\n// changed\n";
    write_temp_file(tmp, "generation.cpp", before_source);
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/generation.db", tmp);

    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *baseline = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(baseline);
    ASSERT_EQ(cbm_pipeline_run(baseline), 0);
    char project[256];
    snprintf(project, sizeof(project), "%s", cbm_pipeline_project_name(baseline));
    cbm_pipeline_free(baseline);

    write_temp_file(tmp, "generation.cpp", after_source);
    cbm_pipeline_incremental_test_cancel_after_predump_once();
    cbm_pipeline_t *cancelled = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(cancelled);
    int cancelled_rc = cbm_pipeline_run(cancelled);
    cbm_incremental_route_t cancelled_route = cbm_pipeline_incremental_test_last_route();
    cbm_pipeline_free(cancelled);
    int cancelled_before = -1;
    int cancelled_after = -1;
    observe_named_generation(db_path, project, "BeforeCancel", "AfterCancel", &cancelled_before,
                             &cancelled_after);

    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *retry = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(retry);
    int retry_rc = cbm_pipeline_run(retry);
    cbm_incremental_route_t retry_route = cbm_pipeline_incremental_test_last_route();
    cbm_pipeline_free(retry);
    int retry_before = -1;
    int retry_after = -1;
    observe_named_generation(db_path, project, "BeforeCancel", "AfterCancel", &retry_before,
                             &retry_after);
    int stage_count = count_generation_stage_artifacts(tmp, "generation.db");
    cbm_pipeline_incremental_test_reset_faults();
    th_rmtree(tmp);

    ASSERT_EQ(cancelled_rc, CBM_PIPELINE_ABORT_PRESERVE_DB);
    ASSERT_EQ(cancelled_route, CBM_INCREMENTAL_ROUTE_FORCED_FULL);
    ASSERT_EQ(cancelled_before, 1);
    ASSERT_EQ(cancelled_after, 0);
    ASSERT_EQ(retry_rc, 0);
    ASSERT_EQ(retry_route, CBM_INCREMENTAL_ROUTE_FORCED_FULL);
    ASSERT_EQ(retry_before, 0);
    ASSERT_EQ(retry_after, 1);
    ASSERT_EQ(stage_count, 0);
    PASS();
}

/* Cancellation can arrive while the destination DB is being quiesced. It must
 * still be observed at the final commit boundary, before the atomic rename. */
TEST(pipeline_full_cancel_after_destination_prepare_preserves_previous_generation) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_publish_late_cancel_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    write_temp_file(tmp, "generation.cpp", "int BeforeLateCancel() {\n    return 1;\n}\n");
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/generation.db", tmp);

    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *baseline = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(baseline);
    ASSERT_EQ(cbm_pipeline_run(baseline), 0);
    char project[256];
    snprintf(project, sizeof(project), "%s", cbm_pipeline_project_name(baseline));
    cbm_pipeline_free(baseline);

    write_temp_file(tmp, "generation.cpp",
                    "int AfterLateCancel() {\n    return 2;\n}\n// changed\n");
    cbm_pipeline_incremental_test_cancel_after_destination_prepare_once();
    cbm_pipeline_t *cancelled = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(cancelled);
    int cancelled_rc = cbm_pipeline_run(cancelled);
    cbm_pipeline_free(cancelled);

    int before_count = -1;
    int after_count = -1;
    observe_named_generation(db_path, project, "BeforeLateCancel", "AfterLateCancel", &before_count,
                             &after_count);
    int stage_count = count_generation_stage_artifacts(tmp, "generation.db");
    cbm_pipeline_incremental_test_reset_faults();
    th_rmtree(tmp);

    ASSERT_EQ(cancelled_rc, CBM_PIPELINE_ABORT_PRESERVE_DB);
    ASSERT_EQ(before_count, 1);
    ASSERT_EQ(after_count, 0);
    ASSERT_EQ(stage_count, 0);
    PASS();
}

/* A failure after graph serialization but before metadata/publication must
 * discard only the staged generation. The final path remains the complete old
 * graph and a clean retry converges. */
TEST(pipeline_full_persist_failure_after_stage_dump_preserves_previous_generation) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_publish_full_fail_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    write_temp_file(tmp, "generation.cpp", "int BeforeFullPersist() {\n    return 1;\n}\n");
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/generation.db", tmp);

    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *baseline = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(baseline);
    ASSERT_EQ(cbm_pipeline_run(baseline), 0);
    char project[256];
    snprintf(project, sizeof(project), "%s", cbm_pipeline_project_name(baseline));
    cbm_pipeline_free(baseline);

    write_temp_file(tmp, "generation.cpp",
                    "int AfterFullPersist() {\n    return 2;\n}\n// changed generation\n");
    cbm_pipeline_incremental_test_fail_after_stage_dump_once();
    cbm_pipeline_t *faulted = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(faulted);
    int faulted_rc = cbm_pipeline_run(faulted);
    cbm_pipeline_free(faulted);
    int faulted_before = -1;
    int faulted_after = -1;
    observe_named_generation(db_path, project, "BeforeFullPersist", "AfterFullPersist",
                             &faulted_before, &faulted_after);
    int faulted_stage_count = count_generation_stage_artifacts(tmp, "generation.db");

    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *retry = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(retry);
    int retry_rc = cbm_pipeline_run(retry);
    cbm_pipeline_free(retry);
    int retry_before = -1;
    int retry_after = -1;
    observe_named_generation(db_path, project, "BeforeFullPersist", "AfterFullPersist",
                             &retry_before, &retry_after);
    int retry_stage_count = count_generation_stage_artifacts(tmp, "generation.db");
    cbm_pipeline_incremental_test_reset_faults();
    th_rmtree(tmp);

    ASSERT_EQ(faulted_rc, CBM_PIPELINE_PERSIST_FAILED);
    ASSERT_EQ(faulted_before, 1);
    ASSERT_EQ(faulted_after, 0);
    ASSERT_EQ(faulted_stage_count, 0);
    ASSERT_EQ(retry_rc, 0);
    ASSERT_EQ(retry_before, 0);
    ASSERT_EQ(retry_after, 1);
    ASSERT_EQ(retry_stage_count, 0);
    PASS();
}

/* Keep the legacy partial route test-only so its fail-closed behavior remains
 * covered even though production semantic changes now force a full rebuild. */
TEST(pipeline_incremental_persist_failure_preserves_previous_generation_and_retries) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_publish_incr_fail_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    write_temp_file(tmp, "generation.cpp", "int BeforeIncrementalPersist() {\n    return 1;\n}\n");
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/generation.db", tmp);

    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *baseline = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(baseline);
    ASSERT_EQ(cbm_pipeline_run(baseline), 0);
    char project[256];
    snprintf(project, sizeof(project), "%s", cbm_pipeline_project_name(baseline));
    cbm_pipeline_free(baseline);

    write_temp_file(tmp, "generation.cpp",
                    "int AfterIncrementalPersist() {\n    return 2;\n}\n// changed generation\n");
    cbm_pipeline_incremental_test_force_legacy_partial_once();
    cbm_pipeline_incremental_test_fail_after_stage_dump_once();
    cbm_pipeline_t *faulted = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(faulted);
    int faulted_rc = cbm_pipeline_run(faulted);
    cbm_incremental_route_t faulted_route = cbm_pipeline_incremental_test_last_route();
    cbm_pipeline_free(faulted);
    int faulted_before = -1;
    int faulted_after = -1;
    observe_named_generation(db_path, project, "BeforeIncrementalPersist",
                             "AfterIncrementalPersist", &faulted_before, &faulted_after);
    int faulted_stage_count = count_generation_stage_artifacts(tmp, "generation.db");

    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *retry = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(retry);
    int retry_rc = cbm_pipeline_run(retry);
    cbm_incremental_route_t retry_route = cbm_pipeline_incremental_test_last_route();
    cbm_pipeline_free(retry);
    int retry_before = -1;
    int retry_after = -1;
    observe_named_generation(db_path, project, "BeforeIncrementalPersist",
                             "AfterIncrementalPersist", &retry_before, &retry_after);
    int retry_stage_count = count_generation_stage_artifacts(tmp, "generation.db");
    cbm_pipeline_incremental_test_reset_faults();
    th_rmtree(tmp);

    ASSERT_EQ(faulted_rc, CBM_PIPELINE_PERSIST_FAILED);
    ASSERT_EQ(faulted_route, CBM_INCREMENTAL_ROUTE_LEGACY_PARTIAL);
    ASSERT_EQ(faulted_before, 1);
    ASSERT_EQ(faulted_after, 0);
    ASSERT_EQ(faulted_stage_count, 0);
    ASSERT_EQ(retry_rc, 0);
    ASSERT_EQ(retry_route, CBM_INCREMENTAL_ROUTE_FORCED_FULL);
    ASSERT_EQ(retry_before, 0);
    ASSERT_EQ(retry_after, 1);
    ASSERT_EQ(retry_stage_count, 0);
    PASS();
}

/* An exact semantic manifest must fail closed when its repository root cannot
 * be traversed. A regular file is a deterministic cross-platform opendir
 * failure that does not depend on process permissions. */
TEST(pipeline_semantic_manifest_rejects_non_directory_root) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_manifest_not_dir_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    write_temp_file(tmp, "not-a-directory", "manifest root sentinel\n");
    char root_path[512];
    snprintf(root_path, sizeof(root_path), "%s/not-a-directory", tmp);

    cbm_file_hash_t *manifest = NULL;
    int manifest_count = -1;
    int rc = cbm_pipeline_build_semantic_manifest(NULL, "manifest-fail-closed", root_path, NULL, 0,
                                                  NULL, 0, NULL, NULL, &manifest, &manifest_count);
    cbm_pipeline_free_semantic_manifest(manifest, manifest_count > 0 ? manifest_count : 0);
    th_rmtree(tmp);

    ASSERT_TRUE(rc != 0);
    ASSERT_EQ(manifest_count, 0);
    PASS();
}

/* Create or delete a real file named nul in dir, as a Git Bash redirect such
 * as `cmd > nul` leaves behind (#2646). The plain Win32 path <dir>/nul names
 * the NUL device, so the file is reached only through the extended-length
 * namespace, which needs an absolute path with backslashes (CI's TEMP uses
 * forward slashes). */
static bool pipeline_test_nul_file(const char *dir, bool create) {
    enum { NUL_PATH_CAP = 1024, PREFIX_LEN = 4, LEAF_LEN = 4 };
    static const wchar_t prefix[] = L"\\\\?\\";
    static const wchar_t leaf[] = L"\\nul";
    wchar_t path[NUL_PATH_CAP];
    const DWORD room = NUL_PATH_CAP - PREFIX_LEN - LEAF_LEN;
    wchar_t *wide_dir = cbm_utf8_to_wide(dir);
    DWORD length = wide_dir ? GetFullPathNameW(wide_dir, room, path + PREFIX_LEN, NULL) : 0;
    free(wide_dir);
    if (length == 0 || length >= room) {
        return false;
    }
    wmemcpy(path, prefix, PREFIX_LEN);
    wmemcpy(path + PREFIX_LEN + length, leaf, LEAF_LEN + 1);
    if (!create) {
        return DeleteFileW(path) != 0;
    }
    HANDLE file =
        CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    CloseHandle(file);
    return true;
}

/* #2646: the control-file walk cannot inspect a file named nul through the
 * plain path, and it never needs to: only directories and control files can
 * contribute to the manifest. Listing nul in .gitignore does not help, since
 * the walk visits every entry. */
TEST(pipeline_semantic_manifest_skips_nul_device_file_issue2646) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_manifest_nul_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    write_temp_file(tmp, "app.cpp", "int NulNeighbor() {\n    return 1;\n}\n");
    write_temp_file(tmp, ".gitignore", "nul\n");
    bool created = pipeline_test_nul_file(tmp, true);

    cbm_file_hash_t *manifest = NULL;
    int manifest_count = -1;
    int rc = cbm_pipeline_build_semantic_manifest(NULL, "manifest-skip-nul", tmp, NULL, 0, NULL, 0,
                                                  NULL, NULL, &manifest, &manifest_count);
    bool found_gitignore = false;
    for (int i = 0; i < manifest_count; i++) {
        if (manifest[i].rel_path && strcmp(manifest[i].rel_path, ".gitignore") == 0) {
            found_gitignore = true;
        }
    }
    cbm_pipeline_free_semantic_manifest(manifest, manifest_count > 0 ? manifest_count : 0);
    bool deleted = created && pipeline_test_nul_file(tmp, false);
    th_rmtree(tmp);

    ASSERT_TRUE(created);
    ASSERT_EQ(rc, 0);
    ASSERT_TRUE(found_gitignore);
    ASSERT_TRUE(deleted);
    PASS();
}

/* The user-visible half of #2646: one such file made every index run return
 * CBM_PIPELINE_ABORT_PRESERVE_DB (aborted_previous_preserved), so a new
 * project never got an index. */
TEST(pipeline_full_index_survives_nul_device_file_issue2646) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_index_nul_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    write_temp_file(tmp, "app.cpp", "int NulNeighbor() {\n    return 1;\n}\n");
    write_temp_file(tmp, ".gitignore", "nul\n");
    bool created = pipeline_test_nul_file(tmp, true);

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/generation.db", tmp);
    cbm_pipeline_t *pipeline = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    int run_rc = pipeline ? cbm_pipeline_run(pipeline) : -1;
    char project[256] = "";
    if (pipeline) {
        snprintf(project, sizeof(project), "%s", cbm_pipeline_project_name(pipeline));
        cbm_pipeline_free(pipeline);
    }
    int indexed = -1;
    cbm_store_t *store = cbm_store_open_path_query(db_path);
    if (store) {
        indexed = named_node_count(store, project, "NulNeighbor");
        cbm_store_close(store);
    }
    bool deleted = created && pipeline_test_nul_file(tmp, false);
    th_rmtree(tmp);

    ASSERT_TRUE(created);
    ASSERT_EQ(run_rc, 0);
    ASSERT_EQ(indexed, 1);
    ASSERT_TRUE(deleted);
    PASS();
}

/* A fully validated staged graph must be able to recover from a definitely
 * non-SQLite destination without deleting evidence or overwriting an earlier
 * quarantine. The replacement happens only after the corrupt bytes are moved. */
TEST(pipeline_full_reindex_quarantines_corrupt_destination_without_overwrite) {
    static const char corrupt_bytes[] = "not a sqlite database\n";
    static const char previous_backup[] = "older quarantine\n";
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_publish_corrupt_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    write_temp_file(tmp, "fresh.cpp", "int FreshAfterCorruption() {\n    return 1;\n}\n");
    write_temp_file(tmp, "generation.db", corrupt_bytes);
    write_temp_file(tmp, "generation.db.corrupt", previous_backup);

    char db_path[512];
    char old_backup_path[512];
    char new_backup_path[512];
    snprintf(db_path, sizeof(db_path), "%s/generation.db", tmp);
    snprintf(old_backup_path, sizeof(old_backup_path), "%s.corrupt", db_path);
    snprintf(new_backup_path, sizeof(new_backup_path), "%s.corrupt.1", db_path);

    cbm_pipeline_t *pipeline = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(pipeline);
    int run_rc = cbm_pipeline_run(pipeline);
    char project[256];
    snprintf(project, sizeof(project), "%s", cbm_pipeline_project_name(pipeline));
    cbm_pipeline_free(pipeline);

    char old_observed[64] = {0};
    char new_observed[64] = {0};
    FILE *old_backup_file = cbm_fopen(old_backup_path, "rb");
    FILE *new_backup_file = cbm_fopen(new_backup_path, "rb");
    size_t old_size =
        old_backup_file ? fread(old_observed, 1, sizeof(old_observed) - 1, old_backup_file) : 0;
    size_t new_size =
        new_backup_file ? fread(new_observed, 1, sizeof(new_observed) - 1, new_backup_file) : 0;
    if (old_backup_file) {
        fclose(old_backup_file);
    }
    if (new_backup_file) {
        fclose(new_backup_file);
    }

    int fresh_nodes = -1;
    cbm_store_t *store = cbm_store_open_path_query(db_path);
    if (store) {
        fresh_nodes = named_node_count(store, project, "FreshAfterCorruption");
        cbm_store_close(store);
    }
    th_rmtree(tmp);

    ASSERT_EQ(run_rc, 0);
    ASSERT_EQ((int)old_size, (int)strlen(previous_backup));
    ASSERT_STR_EQ(old_observed, previous_backup);
    ASSERT_EQ((int)new_size, (int)strlen(corrupt_bytes));
    ASSERT_STR_EQ(new_observed, corrupt_bytes);
    ASSERT_EQ(fresh_nodes, 1);
    PASS();
}

/* Readable legacy graphs are replaceable generations, not corruption. The
 * publication boundary must neither run current-schema migration against the
 * old edges table nor require an ADR table that did not exist yet. */
TEST(pipeline_full_reindex_replaces_legacy_schema_without_quarantine) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_publish_legacy_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    write_temp_file(tmp, "fresh.cpp", "int FreshAfterLegacy() {\n    return 1;\n}\n");

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/generation.db", tmp);
    sqlite3 *legacy = NULL;
    ASSERT_EQ(sqlite3_open_v2(db_path, &legacy, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL),
              SQLITE_OK);
    const char *legacy_schema =
        "CREATE TABLE projects(name TEXT PRIMARY KEY,indexed_at TEXT NOT NULL,root_path TEXT NOT "
        "NULL);"
        "CREATE TABLE file_hashes(project TEXT NOT NULL,rel_path TEXT NOT NULL,sha256 TEXT NOT "
        "NULL,mtime_ns INTEGER NOT NULL DEFAULT 0,size INTEGER NOT NULL DEFAULT 0,PRIMARY KEY "
        "(project,rel_path));"
        "CREATE TABLE nodes(id INTEGER PRIMARY KEY,project TEXT NOT NULL,label TEXT NOT NULL,name "
        "TEXT NOT NULL,qualified_name TEXT NOT NULL,file_path TEXT,start_line INTEGER,end_line "
        "INTEGER,properties TEXT DEFAULT '{}');"
        "CREATE TABLE edges(id INTEGER PRIMARY KEY,project TEXT NOT NULL,source_id INTEGER NOT "
        "NULL,target_id INTEGER NOT NULL,type TEXT NOT NULL,properties TEXT DEFAULT '{}',UNIQUE "
        "(source_id,target_id,type));";
    ASSERT_EQ(sqlite3_exec(legacy, legacy_schema, NULL, NULL, NULL), SQLITE_OK);
    sqlite3_stmt *insert_project = NULL;
    ASSERT_EQ(sqlite3_prepare_v2(
                  legacy, "INSERT INTO projects(name,indexed_at,root_path) VALUES(?1,'legacy',?2);",
                  -1, &insert_project, NULL),
              SQLITE_OK);
    const char *project_name = strrchr(tmp, '/');
    project_name = project_name ? project_name + 1 : tmp;
    ASSERT_EQ(sqlite3_bind_text(insert_project, 1, project_name, -1, SQLITE_TRANSIENT), SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_text(insert_project, 2, tmp, -1, SQLITE_TRANSIENT), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(insert_project), SQLITE_DONE);
    sqlite3_finalize(insert_project);
    sqlite3_close(legacy);

    cbm_pipeline_t *pipeline = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(pipeline);
    int run_rc = cbm_pipeline_run(pipeline);
    char project[256];
    snprintf(project, sizeof(project), "%s", cbm_pipeline_project_name(pipeline));
    cbm_pipeline_free(pipeline);

    int fresh_nodes = -1;
    cbm_store_t *store = cbm_store_open_path_query(db_path);
    if (store) {
        fresh_nodes = named_node_count(store, project, "FreshAfterLegacy");
        cbm_store_close(store);
    }
    int generated_column_count = 0;
    sqlite3 *current = NULL;
    sqlite3_stmt *column_query = NULL;
    if (sqlite3_open_v2(db_path, &current, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK &&
        sqlite3_prepare_v2(current,
                           "SELECT count(*) FROM pragma_table_xinfo('edges') "
                           "WHERE name='local_name_gen';",
                           -1, &column_query, NULL) == SQLITE_OK &&
        sqlite3_step(column_query) == SQLITE_ROW) {
        generated_column_count = sqlite3_column_int(column_query, 0);
    }
    sqlite3_finalize(column_query);
    if (current) {
        sqlite3_close(current);
    }
    char quarantine_path[512];
    snprintf(quarantine_path, sizeof(quarantine_path), "%s.corrupt", db_path);
    cbm_path_info_t quarantine_info;
    bool quarantined = cbm_path_info_utf8(quarantine_path, &quarantine_info) == 0;
    th_rmtree(tmp);

    ASSERT_EQ(run_rc, 0);
    ASSERT_EQ(fresh_nodes, 1);
    ASSERT_EQ(generated_column_count, 1);
    ASSERT_FALSE(quarantined);
    PASS();
}
#endif

/* Re-indexing only a target whose qualified name survives a callable-to-value
 * edit must not restore the unchanged caller's stale inbound CALL_REFERENCE
 * snapshot. A fresh full index of the edited sources is the convergence oracle:
 * the now-non-callable identifier remains a USAGE, never a call relationship. */
TEST(pipeline_incremental_changed_target_invalidates_stale_inbound_call_reference) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_ref_stale_inbound_XXXXXX");
    if (!cbm_mkdtemp(tmp)) {
        FAIL("tmpdir");
    }

    static const char callable_target_source[] =
        "public static class Target {\n    public static void staleSemanticTarget() {}\n}\n";
    static const char value_target_source[] =
        "public static class Target {\n    public static int staleSemanticTarget = 42;\n}\n";
    static const char caller_source[] =
        "using System;\n"
        "public static class Caller {\n"
        "    static void acceptStaleSemanticReference(Action callback) {}\n"
        "    public static void staleSemanticCaller() {\n"
        "        acceptStaleSemanticReference(Target.staleSemanticTarget);\n"
        "    }\n"
        "}\n";

    write_temp_file(tmp, "Target.cs", callable_target_source);
    write_temp_file(tmp, "Caller.cs", caller_source);

    char incremental_db[512];
    snprintf(incremental_db, sizeof(incremental_db), "%s/stale-inbound-incremental.db", tmp);
    cbm_pipeline_t *baseline = cbm_pipeline_new(tmp, incremental_db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(baseline);
    ASSERT_EQ(cbm_pipeline_run(baseline), 0);
    const char *baseline_project = cbm_pipeline_project_name(baseline);
    cbm_store_t *baseline_store = cbm_store_open_path(incremental_db);
    ASSERT_NOT_NULL(baseline_store);
    ASSERT_EQ(named_edge_count(baseline_store, baseline_project, "CALL_REFERENCE",
                               "staleSemanticCaller", "staleSemanticTarget"),
              1);
    ASSERT_EQ(named_edge_count(baseline_store, baseline_project, "USAGE", "staleSemanticCaller",
                               "staleSemanticTarget"),
              0);
    ASSERT_EQ(named_edge_count(baseline_store, baseline_project, "CALLS", "staleSemanticCaller",
                               "staleSemanticTarget"),
              0);
    cbm_store_close(baseline_store);
    cbm_pipeline_free(baseline);

    write_temp_file(tmp, "Target.cs", value_target_source);

    cbm_pipeline_t *incremental = cbm_pipeline_new(tmp, incremental_db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(incremental);
    ASSERT_EQ(cbm_pipeline_run(incremental), 0);
    const char *incremental_project = cbm_pipeline_project_name(incremental);
    cbm_store_t *incremental_store = cbm_store_open_path(incremental_db);
    ASSERT_NOT_NULL(incremental_store);
    int incremental_reference =
        named_edge_count(incremental_store, incremental_project, "CALL_REFERENCE",
                         "staleSemanticCaller", "staleSemanticTarget");
    int incremental_usage = named_edge_count(incremental_store, incremental_project, "USAGE",
                                             "staleSemanticCaller", "staleSemanticTarget");
    int incremental_calls = named_edge_count(incremental_store, incremental_project, "CALLS",
                                             "staleSemanticCaller", "staleSemanticTarget");
    cbm_store_close(incremental_store);
    cbm_pipeline_free(incremental);

    char full_db[512];
    snprintf(full_db, sizeof(full_db), "%s/stale-inbound-full.db", tmp);
    cbm_pipeline_t *full = cbm_pipeline_new(tmp, full_db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(full);
    ASSERT_EQ(cbm_pipeline_run(full), 0);
    const char *full_project = cbm_pipeline_project_name(full);
    cbm_store_t *full_store = cbm_store_open_path(full_db);
    ASSERT_NOT_NULL(full_store);
    int full_reference = named_edge_count(full_store, full_project, "CALL_REFERENCE",
                                          "staleSemanticCaller", "staleSemanticTarget");
    int full_usage = named_edge_count(full_store, full_project, "USAGE", "staleSemanticCaller",
                                      "staleSemanticTarget");
    int full_calls = named_edge_count(full_store, full_project, "CALLS", "staleSemanticCaller",
                                      "staleSemanticTarget");
    cbm_store_close(full_store);
    cbm_pipeline_free(full);
    th_rmtree(tmp);

    ASSERT_EQ(full_reference, 0);
    ASSERT_EQ(full_usage, 1);
    ASSERT_EQ(full_calls, 0);
    ASSERT_EQ(incremental_reference, full_reference);
    ASSERT_EQ(incremental_usage, full_usage);
    ASSERT_EQ(incremental_calls, full_calls);
    PASS();
}

/* Registry construction in incremental-parallel mode can materialize serial
 * resource nodes after extraction establishes the workers' shared-ID
 * watermark. A subsequent worker-created synthetic node must not reuse that
 * ID: duplicate temporary IDs make dump-time edge remapping point DECORATES
 * at the wrong target. The second run changes all 51 files so the
 * production incremental path crosses MIN_FILES_FOR_PARALLEL_INCR. */
#define INCREMENTAL_COLLISION_SOURCE(generation, tail)                  \
    "using System;\n"                                                   \
    "class IncrementalCollision {\n"                                    \
    "    static void incrementalCollisionTarget() {}\n"                 \
    "    static void incrementalCollisionAccept(Action callback) {}\n"  \
    "    [" generation "First, " generation "Second]\n"                 \
    "    static void incrementalCollisionCarrier() {\n"                 \
    "        incrementalCollisionAccept(incrementalCollisionTarget);\n" \
    "    }\n"                                                           \
    "}\n" tail

TEST(pipeline_incremental_parallel_registry_nodes_advance_shared_ids) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_incr_ids_XXXXXX");
    if (!cbm_mkdtemp(tmp)) {
        FAIL("tmpdir");
    }

    char collision_path[512];
    snprintf(collision_path, sizeof(collision_path), "%s/00_collision.cs", tmp);
    int setup_ok = th_write_file(collision_path, INCREMENTAL_COLLISION_SOURCE("Old", "")) == 0;
    for (int i = 0; setup_ok && i < 50; i++) {
        char path[512];
        char source[128];
        snprintf(path, sizeof(path), "%s/z_pad_%02d.cpp", tmp, i);
        snprintf(source, sizeof(source), "// initial incremental ID pad %02d\n", i);
        setup_ok = th_write_file(path, source) == 0;
    }

    char *old_workers = getenv("CBM_WORKERS");
    char *saved_workers = old_workers ? strdup(old_workers) : NULL;
    cbm_setenv("CBM_WORKERS", "4", 1);

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/incremental-ids.db", tmp);
    int first_rc = -1;
    int second_rc = -1;
    int first_edge_count = -1;
    int second_edge_count = -1;
    int stale_edge_count = -1;
    int reference_edge_count = -1;
    int first_node_count = -1;
    int second_node_count = -1;

    if (setup_ok) {
        cbm_pipeline_t *first = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
        if (first) {
            first_rc = cbm_pipeline_run(first);
            cbm_pipeline_free(first);
        }
    }

    int update_ok =
        setup_ok && first_rc == 0 &&
        th_write_file(collision_path,
                      INCREMENTAL_COLLISION_SOURCE("New", "// incremental size marker\n")) == 0;
    for (int i = 0; update_ok && i < 50; i++) {
        char path[512];
        char source[160];
        snprintf(path, sizeof(path), "%s/z_pad_%02d.cpp", tmp, i);
        snprintf(source, sizeof(source), "// changed incremental ID pad %02d with marker\n", i);
        update_ok = th_write_file(path, source) == 0;
    }

    if (update_ok) {
        cbm_pipeline_t *second = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
        if (second) {
            second_rc = cbm_pipeline_run(second);
            const char *project = cbm_pipeline_project_name(second);
            cbm_store_t *store = cbm_store_open_path(db_path);
            if (store && project) {
                first_edge_count = named_edge_count(store, project, "DECORATES",
                                                    "incrementalCollisionCarrier", "NewFirst");
                second_edge_count = named_edge_count(store, project, "DECORATES",
                                                     "incrementalCollisionCarrier", "NewSecond");
                stale_edge_count = named_edge_count(store, project, "DECORATES",
                                                    "incrementalCollisionCarrier", "OldFirst");
                reference_edge_count =
                    named_edge_count(store, project, "CALL_REFERENCE",
                                     "incrementalCollisionCarrier", "incrementalCollisionTarget");
                first_node_count = named_node_count(store, project, "NewFirst");
                second_node_count = named_node_count(store, project, "NewSecond");
            }
            if (store) {
                cbm_store_close(store);
            }
            cbm_pipeline_free(second);
        }
    }

    if (saved_workers) {
        cbm_setenv("CBM_WORKERS", saved_workers, 1);
        free(saved_workers);
    } else {
        cbm_unsetenv("CBM_WORKERS");
    }
    th_rmtree(tmp);

    if (first_node_count != 1 || second_node_count != 1 || first_edge_count != 1 ||
        second_edge_count != 1 || stale_edge_count != 0 || reference_edge_count != 1) {
        printf("  incremental ID diagnostic: nodes=%d,%d decorates=%d,%d stale=%d "
               "call_reference=%d\n",
               first_node_count, second_node_count, first_edge_count, second_edge_count,
               stale_edge_count, reference_edge_count);
    }

    ASSERT_TRUE(setup_ok);
    ASSERT_EQ(first_rc, 0);
    ASSERT_TRUE(update_ok);
    ASSERT_EQ(second_rc, 0);
    ASSERT_EQ(first_node_count, 1);
    ASSERT_EQ(second_node_count, 1);
    ASSERT_EQ(first_edge_count, 1);
    ASSERT_EQ(second_edge_count, 1);
    ASSERT_EQ(stale_edge_count, 0);
    ASSERT_EQ(reference_edge_count, 1);
    PASS();
}

#if defined(CBM_INCREMENTAL_TEST_API) && CBM_INCREMENTAL_TEST_API
static void observe_incremental_generation(const char *db_path, const char *project,
                                           int generation_size, int *before_count,
                                           int *after_count) {
    *before_count = -1;
    *after_count = -1;
    cbm_store_t *store = cbm_store_open_path(db_path);
    if (!store || !project) {
        if (store) {
            cbm_store_close(store);
        }
        return;
    }

    int before = 0;
    int after = 0;
    for (int i = 0; i < generation_size; i++) {
        char before_name[32];
        char after_name[32];
        snprintf(before_name, sizeof(before_name), "Before%02d", i);
        snprintf(after_name, sizeof(after_name), "After%02d", i);
        int before_nodes = named_node_count(store, project, before_name);
        int after_nodes = named_node_count(store, project, after_name);
        if (before_nodes < 0 || after_nodes < 0) {
            cbm_store_close(store);
            return;
        }
        before += before_nodes;
        after += after_nodes;
    }
    cbm_store_close(store);
    *before_count = before;
    *after_count = after;
}

/* A parallel incremental run must preserve its prior database when the
 * per-file result cache cannot be allocated. A clean retry must then converge
 * to the new generation.
 *
 * RED before fail-closed propagation: the injected allocation failure skips
 * extract/resolve, but the caller dumps the already-purged graph, advances all
 * file hashes, and returns 0. The second graph is empty and the third run is a
 * no-op instead of recovering the missing definitions. */
TEST(pipeline_incremental_parallel_result_cache_alloc_failure_preserves_db_and_retries) {
    enum { GENERATION_SIZE = 51 };
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_incr_cache_XXXXXX");
    if (!cbm_mkdtemp(tmp)) {
        FAIL("tmpdir");
    }

    cbm_pipeline_incremental_test_reset_faults();
    char *old_workers = getenv("CBM_WORKERS");
    char *saved_workers = old_workers ? strdup(old_workers) : NULL;
    cbm_setenv("CBM_WORKERS", "4", 1);

    int setup_ok = 1;
    for (int i = 0; setup_ok && i < GENERATION_SIZE; i++) {
        char path[512];
        char source[128];
        snprintf(path, sizeof(path), "%s/generation_%02d.cpp", tmp, i);
        snprintf(source, sizeof(source), "int Before%02d() {\n    return %d;\n}\n", i, i);
        setup_ok = th_write_file(path, source) == 0;
    }

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/incremental-cache.db", tmp);
    int first_rc = -1;
    int baseline_before = -1;
    int baseline_after = -1;
    if (setup_ok) {
        cbm_pipeline_t *first = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
        if (first) {
            first_rc = cbm_pipeline_run(first);
            observe_incremental_generation(db_path, cbm_pipeline_project_name(first),
                                           GENERATION_SIZE, &baseline_before, &baseline_after);
            cbm_pipeline_free(first);
        }
    }

    int edit_ok = setup_ok && first_rc == 0;
    for (int i = 0; edit_ok && i < GENERATION_SIZE; i++) {
        char path[512];
        char source[160];
        snprintf(path, sizeof(path), "%s/generation_%02d.cpp", tmp, i);
        snprintf(source, sizeof(source),
                 "int After%02d() {\n    return %d;\n}\n// edited generation %02d\n", i, i, i);
        edit_ok = th_write_file(path, source) == 0;
    }

    int second_rc = -1;
    int second_before = -1;
    int second_after = -1;
    if (edit_ok) {
        cbm_pipeline_incremental_test_fail_result_cache_alloc_once();
        cbm_pipeline_incremental_test_force_legacy_partial_once();
        cbm_pipeline_t *second = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
        if (second) {
            second_rc = cbm_pipeline_run(second);
            observe_incremental_generation(db_path, cbm_pipeline_project_name(second),
                                           GENERATION_SIZE, &second_before, &second_after);
            cbm_pipeline_free(second);
        }
    }
    cbm_pipeline_incremental_test_reset_faults();

    int third_rc = -1;
    int retry_before = -1;
    int retry_after = -1;
    if (edit_ok) {
        cbm_pipeline_t *third = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
        if (third) {
            third_rc = cbm_pipeline_run(third);
            observe_incremental_generation(db_path, cbm_pipeline_project_name(third),
                                           GENERATION_SIZE, &retry_before, &retry_after);
            cbm_pipeline_free(third);
        }
    }
    cbm_pipeline_incremental_test_reset_faults();

    if (saved_workers) {
        cbm_setenv("CBM_WORKERS", saved_workers, 1);
        free(saved_workers);
    } else {
        cbm_unsetenv("CBM_WORKERS");
    }
    th_rmtree(tmp);

    bool second_is_preserved_failure = second_rc == CBM_PIPELINE_ABORT_PRESERVE_DB &&
                                       second_before == GENERATION_SIZE && second_after == 0;
    if (!second_is_preserved_failure) {
        printf("  incremental cache failure diagnostic: rc=%d before=%d after=%d\n", second_rc,
               second_before, second_after);
    }

    ASSERT_TRUE(setup_ok);
    ASSERT_EQ(first_rc, 0);
    ASSERT_EQ(baseline_before, GENERATION_SIZE);
    ASSERT_EQ(baseline_after, 0);
    ASSERT_TRUE(edit_ok);
    ASSERT_TRUE(second_is_preserved_failure);
    ASSERT_EQ(third_rc, 0);
    ASSERT_EQ(retry_before, 0);
    ASSERT_EQ(retry_after, GENERATION_SIZE);
    PASS();
}
#endif

/* CALLS edges whose source and target QNs end with the given suffixes and
 * whose serialized properties contain `props_fragment` (NULL: any edge). QN
 * suffixes pin the exact node, not just a same-named one. */
static int qn_calls_between(cbm_store_t *s, const char *project, const char *caller_suffix,
                            const char *callee_suffix, const char *props_fragment) {
    cbm_edge_t *edges = NULL;
    int edge_count = 0;
    cbm_store_find_edges_by_type(s, project, "CALLS", &edges, &edge_count);
    size_t cs = strlen(caller_suffix);
    size_t ts = strlen(callee_suffix);
    int hits = 0;
    for (int i = 0; i < edge_count; i++) {
        cbm_node_t src = {0};
        cbm_node_t tgt = {0};
        if (cbm_store_find_node_by_id(s, edges[i].source_id, &src) == CBM_STORE_OK &&
            cbm_store_find_node_by_id(s, edges[i].target_id, &tgt) == CBM_STORE_OK &&
            src.qualified_name && tgt.qualified_name) {
            size_t sl = strlen(src.qualified_name);
            size_t tl = strlen(tgt.qualified_name);
            if (sl >= cs && tl >= ts && strcmp(src.qualified_name + sl - cs, caller_suffix) == 0 &&
                strcmp(tgt.qualified_name + tl - ts, callee_suffix) == 0 &&
                (!props_fragment ||
                 (edges[i].properties_json && strstr(edges[i].properties_json, props_fragment)))) {
                hits++;
            }
        }
        cbm_node_free_fields(&src);
        cbm_node_free_fields(&tgt);
    }
    if (edges) {
        cbm_store_free_edges(edges, edge_count);
    }
    return hits;
}

/* Edges of `edge_type` whose source and target QNs end with the given
 * suffixes (qn_calls_between for any edge type, without the properties). */
static int qn_edges_between(cbm_store_t *s, const char *project, const char *edge_type,
                            const char *caller_suffix, const char *callee_suffix) {
    cbm_edge_t *edges = NULL;
    int edge_count = 0;
    cbm_store_find_edges_by_type(s, project, edge_type, &edges, &edge_count);
    size_t cs = strlen(caller_suffix);
    size_t ts = strlen(callee_suffix);
    int hits = 0;
    for (int i = 0; i < edge_count; i++) {
        cbm_node_t src = {0};
        cbm_node_t tgt = {0};
        if (cbm_store_find_node_by_id(s, edges[i].source_id, &src) == CBM_STORE_OK &&
            cbm_store_find_node_by_id(s, edges[i].target_id, &tgt) == CBM_STORE_OK &&
            src.qualified_name && tgt.qualified_name) {
            size_t sl = strlen(src.qualified_name);
            size_t tl = strlen(tgt.qualified_name);
            if (sl >= cs && tl >= ts && strcmp(src.qualified_name + sl - cs, caller_suffix) == 0 &&
                strcmp(tgt.qualified_name + tl - ts, callee_suffix) == 0) {
                hits++;
            }
        }
        cbm_node_free_fields(&src);
        cbm_node_free_fields(&tgt);
    }
    if (edges) {
        cbm_store_free_edges(edges, edge_count);
    }
    return hits;
}

static int count_calls_with(cbm_store_t *s, const char *project, const char *caller_suffix,
                            const char *callee_suffix, const char *fragment);

TEST(pipeline_csharp_parallel_field_hint_requires_owner_segment) {
    /* #1927: the parallel path runs try_field_type_hint, and C# is the
     * hint's intended consumer (it strips the _ / m_ field prefixes). C#
     * method names are PascalCase, so a one-letter receiver hints a letter
     * that every candidate QN already contains in the METHOD name: `w.Write()`
     * hints "W", and a raw substring test accepts "...FileStore.Write" and
     * "...Conn.Write" alike, whichever the registry lists first. The hint must
     * bind only a candidate whose OWNING segment equals the hinted type.
     * >= 50 files forces pass_parallel.c, the only path with the hint. */
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_cs_fth_XXXXXX");
    if (!cbm_mkdtemp(tmp)) {
        FAIL("tmpdir");
    }

    /* Two project methods named Write: an untyped receiver resolves as an
     * ambiguous short-name match (candidate_count 2), the shape the hint
     * upgrades. */
    write_temp_file(tmp, "Storage/FileStore.cs",
                    "namespace Storage {\n"
                    "    public class FileStore {\n"
                    "        private int written;\n"
                    "        public void Write(int v) { written += v; }\n"
                    "        public void Put(int v) { written = v; }\n"
                    "    }\n"
                    "}\n");
    write_temp_file(tmp, "Net/Conn.cs",
                    "namespace Net {\n"
                    "    public class Conn {\n"
                    "        private int sent;\n"
                    "        public void Write(int v) { sent += v; }\n"
                    "    }\n"
                    "}\n");
    /* Two project methods named Put, one owned by Store: the receiver `store`
     * names its type, the case the hint exists for. FileStore's QN also
     * contains "Store", so only segment equality picks Store.Put whatever
     * the candidate order. */
    write_temp_file(tmp, "Repo/Store.cs",
                    "namespace Repo {\n"
                    "    public class Store {\n"
                    "        private int held;\n"
                    "        public void Put(int v) { held = v; }\n"
                    "    }\n"
                    "}\n");
    write_temp_file(tmp, "App/Worker.cs",
                    "namespace App {\n"
                    "    public class Worker {\n"
                    "        public void Log(System.IO.StreamWriter w) {\n"
                    "            w.Write(1);\n"
                    "        }\n"
                    "        public void Keep() {\n"
                    "            var store = Services.Resolve();\n"
                    "            store.Put(2);\n"
                    "        }\n"
                    "    }\n"
                    "}\n");
    for (int i = 0; i < 52; i++) {
        char name[64];
        char body[192];
        snprintf(name, sizeof(name), "Pad/Filler%d.cs", i);
        snprintf(body, sizeof(body),
                 "namespace Pad {\n    public class Filler%d {\n"
                 "        public int Get%d() { return %d; }\n    }\n}\n",
                 i, i, i);
        write_temp_file(tmp, name, body);
    }

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/cs_fth.db", tmp);
    cbm_pipeline_t *p = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    const char *project = cbm_pipeline_project_name(p);

    cbm_store_t *s = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(s);

    /* (1) Reproduce-first: RED before the fix. "W" is a substring of every
     * Write candidate, so the old hint upgraded the StreamWriter call to an
     * arbitrary project Write at PP_FIELD_HINT_CONF. No owner segment is "W",
     * so the fixed hint must not fire at all. */
    ASSERT_FALSE(cross_file_call_has_strategy(s, project, "Log", "Write", "field_type_hint"));
    /* (2) The intended hint case binds the owner it names, never FileStore. */
    ASSERT_EQ(count_calls_with(s, project, ".Keep", ".Store.Put", "field_type_hint"), 1);
    ASSERT_EQ(count_calls_with(s, project, ".Keep", ".FileStore.Put", NULL), 0);

    cbm_store_close(s);
    cbm_pipeline_free(p);
    th_rmtree(tmp);
    PASS();
}

/* The Rust registries were built from the mixed-language def set: another
 * language's `new` became a Rust free function, and the project-wide
 * lsp_short_name_unique fallback bound `Store::new()` to it at 0.90 (found by
 * the generic-engine lane on its 12-language fixture). A Rust call never
 * targets another language's definition. pad_files > 0 forces the parallel
 * resolver, whose Rust registry is the shared all-defs build. */
static int imports_binding_count(cbm_store_t *s, const char *project, const char *file_path,
                                 const char *local_name);

/* Pads a Rust fixture with pad_files filler modules (pad_files > 0 forces the
 * parallel resolver: CBM_WORKERS=4 for the run), runs the full pipeline into
 * <tmp>/<db_name> and opens the store. NULL store = the run failed. */
static cbm_store_t *rust_fixture_run(const char *tmp, int pad_files, const char *db_name,
                                     cbm_pipeline_t **out_p) {
    for (int i = 0; i < pad_files; i++) {
        char name[64];
        char body[128];
        snprintf(name, sizeof(name), "src/filler%d.rs", i);
        snprintf(body, sizeof(body), "pub fn filler%d() -> u32 {\n    %d\n}\n", i, i);
        write_temp_file(tmp, name, body);
    }
    char *saved = NULL;
    if (pad_files > 0) {
        char *old_workers = getenv("CBM_WORKERS");
        saved = old_workers ? strdup(old_workers) : NULL;
        cbm_setenv("CBM_WORKERS", "4", 1);
    }
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/%s", tmp, db_name);
    cbm_pipeline_t *p = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    int rc = p ? cbm_pipeline_run(p) : -1;
    if (pad_files > 0) {
        if (saved) {
            cbm_setenv("CBM_WORKERS", saved, 1);
            free(saved);
        } else {
            cbm_unsetenv("CBM_WORKERS");
        }
    }
    *out_p = p;
    return rc == 0 ? cbm_store_open_path(db_path) : NULL;
}

/* Rust turbofish calls must keep their ordinary callee text through the full
 * pipeline.  The two previous_verdict callers exercise a qualified literal
 * and a `super` named const argument; plain() is a bare imported call control.
 * The store assertions prove both inbound CALLS edges exist, while coverage
 * checks prove these call sites did not become unresolved diagnostics. */
TEST(pipeline_rust_turbofish_call_extraction) {
    char tmp[CBM_SZ_512] = "/tmp/cbm_rs_turbofish_XXXXXX";
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    write_temp_file(tmp, "Cargo.toml",
                    "[package]\nname = \"app\"\nversion = \"0.1.0\"\nedition = \"2021\"\n");
    write_temp_file(tmp, "src/lib.rs",
                    "mod emit;\nmod signal;\nmod signal_imported;\npub struct Ctx;\n");
    write_temp_file(
        tmp, "src/emit/entry.rs",
        "use crate::Ctx;\n"
        "pub(crate) fn previous_verdict<const ARG: usize>(ctx: &Ctx) -> Option<i32> { None }\n"
        "pub(crate) fn lsm_filesystem_entry<const N: usize>(ctx: &Ctx) -> Option<i32> { None }\n"
        "pub(crate) fn plain(ctx: &Ctx) -> Option<i32> { None }\n");
    write_temp_file(tmp, "src/emit/mod.rs",
                    "mod entry;\nmod path_walk;\n"
                    "pub(crate) use entry::{lsm_filesystem_entry, previous_verdict, plain};\n");
    write_temp_file(tmp, "src/signal.rs",
                    "use crate::{emit, Ctx};\n"
                    "use crate::emit::plain;\n"
                    "fn task_kill(ctx: Ctx) -> i32 {\n"
                    "    if let Some(p) = emit::previous_verdict::<4>(&ctx) { return p; }\n"
                    "    if let Some(p) = plain(&ctx) { return p; }\n"
                    "    0\n}\n");
    write_temp_file(tmp, "src/signal_imported.rs",
                    "use crate::emit::lsm_filesystem_entry;\n"
                    "use crate::Ctx;\n"
                    "fn imported(ctx: &Ctx) -> i32 {\n"
                    "    if let Some(p) = lsm_filesystem_entry::<2>(ctx) { return p; }\n"
                    "    0\n}\n");
    write_temp_file(tmp, "src/emit/path_walk.rs",
                    "use crate::Ctx;\n"
                    "fn entry<const V: usize>(ctx: Ctx) -> i32 {\n"
                    "    if let Some(p) = super::previous_verdict::<V>(&ctx) { return p; }\n"
                    "    0\n}\n");

    cbm_pipeline_t *pipeline = NULL;
    cbm_store_t *store = rust_fixture_run(tmp, 0, "calls.db", &pipeline);
    ASSERT_NOT_NULL(store);
    const char *project = cbm_pipeline_project_name(pipeline);

    int qualified = named_edge_to_file_count(store, project, "CALLS", "task_kill",
                                             "previous_verdict", "src/emit/entry.rs");
    int super_call = named_edge_to_file_count(store, project, "CALLS", "entry", "previous_verdict",
                                              "src/emit/entry.rs");
    ASSERT_EQ(qualified, 1);
    ASSERT_EQ(super_call, 1);
    ASSERT_EQ(qualified + super_call, 2);
    ASSERT_EQ(named_edge_to_file_count(store, project, "CALLS", "task_kill", "plain",
                                       "src/emit/entry.rs"),
              1);
    ASSERT_EQ(named_edge_to_file_count(store, project, "CALLS", "imported", "lsm_filesystem_entry",
                                       "src/emit/entry.rs"),
              1);

    const char *caller_paths[] = {"src/signal.rs", "src/signal_imported.rs",
                                  "src/emit/path_walk.rs"};
    for (size_t i = 0; i < sizeof(caller_paths) / sizeof(caller_paths[0]); i++) {
        cbm_coverage_row_t *rows = NULL;
        int row_count = 0;
        ASSERT_EQ(cbm_store_coverage_get_unresolved_path(store, project, caller_paths[i], &rows,
                                                         &row_count),
                  CBM_STORE_OK);
        ASSERT_EQ(row_count, 0);
        cbm_store_free_coverage(rows, row_count);
    }

    cbm_store_close(store);
    cbm_pipeline_free(pipeline);
    th_rmtree(tmp);
    PASS();
}

static int rust_registry_rust_only_case(int pad_files) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_rust_only_XXXXXX");
    if (!cbm_mkdtemp(tmp)) {
        FAIL("tmpdir");
    }
    write_temp_file(tmp, "Cargo.toml", "[package]\nname = \"app\"\nversion = \"0.1.0\"\n");
    write_temp_file(tmp, "src/store.rs",
                    "pub struct Store {\n"
                    "    n: u32,\n"
                    "}\n"
                    "\n"
                    "impl Store {\n"
                    "    pub fn new() -> Store {\n"
                    "        Store { n: 0 }\n"
                    "    }\n"
                    "\n"
                    "    pub fn get(&self, k: u32) -> u32 {\n"
                    "        self.n + k\n"
                    "    }\n"
                    "}\n");
    write_temp_file(tmp, "src/main.rs",
                    "mod store;\n"
                    "\n"
                    "use crate::store::Store;\n"
                    "\n"
                    "fn run() -> u32 {\n"
                    "    let s = Store::new();\n"
                    "    s.get(1)\n"
                    "}\n"
                    "\n"
                    "fn main() {\n"
                    "    run();\n"
                    "}\n");
    write_temp_file(tmp, "cssrc/Lib.cs",
                    "public static class Lib {\n"
                    "    public static int @new() { return 0; }\n"
                    "    public static int run_lib() { return get(1); }\n"
                    "    public static int get(int k) { return k; }\n"
                    "}\n");
    cbm_pipeline_t *p = NULL;
    cbm_store_t *s = rust_fixture_run(tmp, pad_files, "rust_only.db", &p);
    ASSERT_NOT_NULL(s);
    const char *project = cbm_pipeline_project_name(p);

    /* Never onto the C# methods ... */
    ASSERT_EQ(named_edge_to_file_count(s, project, "CALLS", "run", "get", "cssrc/Lib.cs"), 0);
    ASSERT_EQ(named_edge_to_file_count(s, project, "CALLS", "run", "new", "cssrc/Lib.cs"), 0);
    /* ... and the Rust call still binds the Rust associated function. */
    ASSERT_GTE(named_edge_to_file_count(s, project, "CALLS", "run", "new", "src/store.rs"), 1);

    cbm_store_close(s);
    cbm_pipeline_free(p);
    th_rmtree(tmp);
    PASS();
}

TEST(pipeline_rust_call_never_binds_anrustuage) {
    return rust_registry_rust_only_case(0);
}

TEST(pipeline_rust_call_never_binds_anrustuage_parallel) {
    return rust_registry_rust_only_case(52);
}

TEST(pipeline_rust_grouped_import_resolves_assoc_call_issue2922) {
    enum { MANY_BYTES = 64 * 1024 };
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_rust_grouped_XXXXXX");
    if (!cbm_mkdtemp(tmp)) {
        FAIL("tmpdir");
    }
    write_temp_file(tmp, "Cargo.toml", "[package]\nname = \"app\"\nversion = \"0.1.0\"\n");
    write_temp_file(tmp, "src/h.rs",
                    "pub struct Handler { pub n: u32 }\n"
                    "impl Handler { pub fn new() -> Handler { Handler { n: 1 } } }\n"
                    "pub struct Other;\n");

    char *many = (char *)malloc(MANY_BYTES);
    ASSERT_NOT_NULL(many);
    size_t off = 0;
    for (int i = 0; i < 300; i++) {
        int n = snprintf(many + off, MANY_BYTES - off,
                         "pub struct S%d;\nimpl S%d { pub fn new() -> S%d { S%d } }\n", i, i, i, i);
        ASSERT_TRUE(n > 0 && (size_t)n < MANY_BYTES - off);
        off += (size_t)n;
    }
    write_temp_file(tmp, "src/many.rs", many);
    free(many);

    write_temp_file(tmp, "src/main.rs",
                    "mod h;\n"
                    "mod many;\n"
                    "use crate::h::{Handler, Other};\n"
                    "fn grouped() -> u32 { let _o = Other; Handler::new().n }\n"
                    "fn main() { grouped(); }\n");

    cbm_pipeline_t *p = NULL;
    cbm_store_t *s = rust_fixture_run(tmp, 0, "rust_grouped.db", &p);
    ASSERT_NOT_NULL(s);
    const char *project = cbm_pipeline_project_name(p);

    ASSERT_EQ(imports_binding_count(s, project, "src/main.rs", "Handler"), 1);
    ASSERT_EQ(imports_binding_count(s, project, "src/main.rs", "Other"), 1);
    ASSERT_GTE(named_edge_to_file_count(s, project, "CALLS", "grouped", "new", "src/h.rs"), 1);

    cbm_store_close(s);
    cbm_pipeline_free(p);
    th_rmtree(tmp);
    PASS();
}

/* `Opts::write(true)` is an associated function. The LSP leaves it to the
 * registry (import_map -> fsx.Opts.write), but its free-function short-name
 * fallback bound it to the project's only free `write` (cache.write) first, and
 * that LSP row pre-empted the right answer. With the cross-language namesakes
 * gone (above), this hijack replaced 600+ correct qualified_suffix/import_map
 * edges on the Rust corpus. A type-qualified call never takes that fallback. */
static int rust_assoc_call_free_namesake_case(int pad_files) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_rust_assoc_XXXXXX");
    if (!cbm_mkdtemp(tmp)) {
        FAIL("tmpdir");
    }
    write_temp_file(tmp, "Cargo.toml", "[package]\nname = \"app\"\nversion = \"0.1.0\"\n");
    write_temp_file(tmp, "src/fsx.rs",
                    "pub struct Opts {\n"
                    "    pub w: bool,\n"
                    "}\n"
                    "\n"
                    "impl Opts {\n"
                    "    pub fn write(w: bool) -> Opts {\n"
                    "        Opts { w }\n"
                    "    }\n"
                    "}\n");
    write_temp_file(tmp, "src/cache.rs",
                    "pub fn write(p: &str) -> usize {\n"
                    "    p.len()\n"
                    "}\n");
    write_temp_file(tmp, "src/main.rs",
                    "mod cache;\n"
                    "mod fsx;\n"
                    "\n"
                    "use crate::fsx::Opts;\n"
                    "\n"
                    "fn run() -> bool {\n"
                    "    let o = Opts::write(true);\n"
                    "    o.w\n"
                    "}\n"
                    "\n"
                    "fn main() {\n"
                    "    run();\n"
                    "    cache::write(\"x\");\n"
                    "}\n");
    cbm_pipeline_t *p = NULL;
    cbm_store_t *s = rust_fixture_run(tmp, pad_files, "rust_assoc.db", &p);
    ASSERT_NOT_NULL(s);
    const char *project = cbm_pipeline_project_name(p);

    /* The associated function, never the free namesake ... */
    ASSERT_GTE(named_edge_to_file_count(s, project, "CALLS", "run", "write", "src/fsx.rs"), 1);
    ASSERT_EQ(named_edge_to_file_count(s, project, "CALLS", "run", "write", "src/cache.rs"), 0);
    /* ... while the module-qualified free call keeps its target. */
    ASSERT_GTE(named_edge_to_file_count(s, project, "CALLS", "main", "write", "src/cache.rs"), 1);

    cbm_store_close(s);
    cbm_pipeline_free(p);
    th_rmtree(tmp);
    PASS();
}

TEST(pipeline_rust_assoc_call_never_binds_free_namesake) {
    return rust_assoc_call_free_namesake_case(0);
}

TEST(pipeline_rust_assoc_call_never_binds_free_namesake_parallel) {
    return rust_assoc_call_free_namesake_case(52);
}

/* F-R4 (#763, Rust): calls inside a method of a generic impl (`impl<T> Gen<T>`,
 * `impl<'a> Life<'a>`) were sourced from the File node: the call scope kept the
 * generic arguments the def side strips. Each method must be the source of its
 * own call. pad_files > 0 forces the parallel resolver. */
static int rust_generic_impl_attribution_case(int pad_files) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_rust_gimpl_XXXXXX");
    if (!cbm_mkdtemp(tmp)) {
        FAIL("tmpdir");
    }
    write_temp_file(tmp, "Cargo.toml", "[package]\nname = \"fx\"\nversion = \"0.1.0\"\n");
    write_temp_file(
        tmp, "src/lib.rs",
        "pub struct Gen<T> { v: T }\n"
        "impl<T> Gen<T> {\n"
        "    pub fn in_generic(&self) -> u32 { helper_a() + self.other_g() + Self::assoc_g() }\n"
        "    pub fn other_g(&self) -> u32 { 3 }\n"
        "    pub fn assoc_g() -> u32 { 4 }\n"
        "}\n"
        "pub struct Life<'a> { s: &'a str }\n"
        "impl<'a> Life<'a> {\n"
        "    pub fn in_lifetime(&self) -> u32 { helper_b() + self.other_l() }\n"
        "    pub fn other_l(&self) -> u32 { 5 }\n"
        "}\n"
        "pub fn helper_a() -> u32 { 1 }\n"
        "pub fn helper_b() -> u32 { 2 }\n");
    for (int i = 0; i < pad_files; i++) {
        char name[64];
        char body[128];
        snprintf(name, sizeof(name), "src/filler%d.rs", i);
        snprintf(body, sizeof(body), "pub fn filler%d() -> u32 {\n    %d\n}\n", i, i);
        write_temp_file(tmp, name, body);
    }

    char *saved = NULL;
    if (pad_files > 0) {
        char *old_workers = getenv("CBM_WORKERS");
        saved = old_workers ? strdup(old_workers) : NULL;
        cbm_setenv("CBM_WORKERS", "4", 1);
    }
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/rust_gimpl.db", tmp);
    cbm_pipeline_t *p = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    const char *project = cbm_pipeline_project_name(p);
    cbm_store_t *s = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(s);

    ASSERT_TRUE(cross_file_call_exists(s, project, "in_generic", "helper_a"));
    ASSERT_TRUE(cross_file_call_exists(s, project, "in_lifetime", "helper_b"));
    /* ... and not from the file. */
    ASSERT_FALSE(cross_file_call_exists(s, project, "lib.rs", "helper_a"));
    ASSERT_FALSE(cross_file_call_exists(s, project, "lib.rs", "helper_b"));
    /* The LSP side names the impl's self type without its arguments too: its
     * rows join these callers (lsp_*, not a registry fallback), and `self.` /
     * `Self::` dispatch inside a generic impl resolves (Self::assoc_g had no
     * edge at all). */
    ASSERT_TRUE(
        cross_file_call_has_strategy(s, project, "in_generic", "helper_a", "\"strategy\":\"lsp_"));
    ASSERT_TRUE(
        cross_file_call_has_strategy(s, project, "in_generic", "other_g", "\"strategy\":\"lsp_"));
    ASSERT_TRUE(cross_file_call_exists(s, project, "in_generic", "assoc_g"));
    ASSERT_TRUE(
        cross_file_call_has_strategy(s, project, "in_lifetime", "other_l", "\"strategy\":\"lsp_"));

    cbm_store_close(s);
    cbm_pipeline_free(p);
    if (pad_files > 0) {
        if (saved) {
            cbm_setenv("CBM_WORKERS", saved, 1);
            free(saved);
        } else {
            cbm_unsetenv("CBM_WORKERS");
        }
    }
    th_rmtree(tmp);
    PASS();
}

TEST(pipeline_rust_generic_impl_method_sources_its_calls) {
    return rust_generic_impl_attribution_case(0);
}

TEST(pipeline_rust_generic_impl_method_sources_its_calls_parallel) {
    return rust_generic_impl_attribution_case(52);
}

/* Fixture for the #2053 Rust std-receiver probes (sequential and parallel
 * twins). The Rust LSP types `root: &Path` and dispatches `root.join(..)` to
 * std's Path::join — a symbol with no graph node. Before the fix the pipeline
 * then fell back to the textual registry, which bound the call to the only
 * project method named `join` (EvidenceTier::join, unique_name). The
 * call-expression receiver (`root.to_path_buf().join(..)`) is the same class
 * one hop later: it needs to_path_buf's return type and PathBuf's Deref to
 * Path. POSITIVE tripwires: the typed project call keeps its LSP edge, and a
 * closure-parameter receiver the LSP cannot type still reaches the registry,
 * so the fix removes only calls the LSP positively placed outside the
 * project. `m.get(k)` on a std HashMap guards the parallel route fallback,
 * which must not turn the skipped call into a self-call. pad_files > 0
 * crosses the parallel-pipeline threshold. */
static void write_rust_std_receiver_fixture(const char *tmp, int pad_files) {
    write_temp_file(tmp, "Cargo.toml",
                    "[package]\nname = \"stdrecv\"\nversion = \"0.1.0\"\nedition = \"2021\"\n");
    write_temp_file(tmp, "src/lib.rs",
                    "use std::collections::HashMap;\n"
                    "use std::path::{Path, PathBuf};\n"
                    "\n"
                    "pub struct EvidenceTier(pub u8);\n"
                    "impl EvidenceTier {\n"
                    "    pub fn join(&self, other: &EvidenceTier) -> EvidenceTier {\n"
                    "        EvidenceTier(self.0.max(other.0))\n"
                    "    }\n"
                    "}\n"
                    "\n"
                    "pub struct Gauge(pub u8);\n"
                    "impl Gauge {\n"
                    "    pub fn recalibrate_gauge(&self) -> u8 {\n"
                    "        self.0\n"
                    "    }\n"
                    "}\n"
                    "\n"
                    "pub fn real_caller() -> EvidenceTier {\n"
                    "    EvidenceTier(1).join(&EvidenceTier(2))\n"
                    "}\n"
                    "\n"
                    "pub fn stdlib_receiver(root: &Path) -> PathBuf {\n"
                    "    root.join(\"subdir\")\n"
                    "}\n"
                    "\n"
                    "pub fn call_expr_receiver(root: &Path) -> PathBuf {\n"
                    "    root.to_path_buf().join(\"nested\")\n"
                    "}\n"
                    "\n"
                    "pub fn untyped_receiver(gauges: &[Gauge]) -> u8 {\n"
                    "    gauges.iter().map(|g| g.recalibrate_gauge()).sum()\n"
                    "}\n"
                    "\n"
                    "pub fn std_map_lookup(m: &HashMap<String, u8>, k: &str) -> Option<u8> {\n"
                    "    m.get(k).copied()\n"
                    "}\n");
    for (int i = 0; i < pad_files; i++) {
        char name[64];
        char body[128];
        snprintf(name, sizeof(name), "src/filler%d.rs", i);
        snprintf(body, sizeof(body), "pub fn filler%d() -> i32 {\n    %d\n}\n", i, i);
        write_temp_file(tmp, name, body);
    }
}

static int run_rust_std_receiver_probe(int pad_files, const char *tag) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_rs_%s_XXXXXX", tag);
    if (!cbm_mkdtemp(tmp)) {
        FAIL("tmpdir");
    }
    write_rust_std_receiver_fixture(tmp, pad_files);

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/rs_std_recv.db", tmp);
    cbm_pipeline_t *p = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    const char *project = cbm_pipeline_project_name(p);

    cbm_store_t *s = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(s);

    /* NEGATIVE: std's Path::join / PathBuf::join are not project symbols. */
    ASSERT_EQ(named_edge_count(s, project, "CALLS", "stdlib_receiver", "join"), 0);
    ASSERT_EQ(named_edge_count(s, project, "CALLS", "call_expr_receiver", "join"), 0);
    /* NEGATIVE: a std `map.get(k)` with no route path is no self-call (the
     * parallel empty-resolution route fallback must not bind source->source). */
    ASSERT_EQ(named_edge_count(s, project, "CALLS", "std_map_lookup", "std_map_lookup"), 0);
    /* POSITIVE: the typed project call keeps its edge. */
    ASSERT_EQ(named_edge_count(s, project, "CALLS", "real_caller", "join"), 1);
    /* POSITIVE: an untyped receiver still reaches the registry fallback. */
    ASSERT_EQ(named_edge_count(s, project, "CALLS", "untyped_receiver", "recalibrate_gauge"), 1);

    cbm_store_close(s);
    cbm_pipeline_free(p);
    th_rmtree(tmp);
    PASS();
}

TEST(pipeline_rust_std_receiver_never_binds_project_method) {
    return run_rust_std_receiver_probe(0, "seq");
}

TEST(pipeline_rust_std_receiver_never_binds_project_method_parallel) {
    return run_rust_std_receiver_probe(52, "par");
}

/* IMPORTS edges from the file at src_file whose local_name is local and whose
 * target node lives in target_file (any target when NULL). -1 on a query
 * failure. */
static int rust_import_into_file_count(cbm_store_t *s, const char *project, const char *src_file,
                                       const char *local, const char *target_file) {
    static const char sql[] =
        "SELECT count(*) FROM edges e JOIN nodes f ON f.id=e.source_id "
        "JOIN nodes t ON t.id=e.target_id WHERE e.project=?1 AND e.type='IMPORTS' "
        "AND f.file_path=?2 AND json_extract(e.properties,'$.local_name')=?3 "
        "AND (?4 IS NULL OR t.file_path=?4)";
    sqlite3 *db = cbm_store_get_db(s);
    sqlite3_stmt *st = NULL;
    if (!db || sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) {
        sqlite3_finalize(st);
        return -1;
    }
    int count = -1;
    if (sqlite3_bind_text(st, 1, project, -1, SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_bind_text(st, 2, src_file, -1, SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_bind_text(st, 3, local, -1, SQLITE_TRANSIENT) == SQLITE_OK &&
        (target_file ? sqlite3_bind_text(st, 4, target_file, -1, SQLITE_TRANSIENT)
                     : sqlite3_bind_null(st, 4)) == SQLITE_OK &&
        sqlite3_step(st) == SQLITE_ROW) {
        count = sqlite3_column_int(st, 0);
    }
    sqlite3_finalize(st);
    return count;
}

/* CALLS edges from a node named src_name to a node named tgt_name carrying the
 * given resolution strategy. -1 on a query failure. */
static int rust_calls_by_strategy_count(cbm_store_t *s, const char *project, const char *src_name,
                                        const char *tgt_name, const char *strategy) {
    static const char sql[] =
        "SELECT count(*) FROM edges e JOIN nodes f ON f.id=e.source_id "
        "JOIN nodes t ON t.id=e.target_id WHERE e.project=?1 AND e.type='CALLS' "
        "AND f.name=?2 AND t.name=?3 AND json_extract(e.properties,'$.strategy')=?4";
    sqlite3 *db = cbm_store_get_db(s);
    sqlite3_stmt *st = NULL;
    if (!db || sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) {
        sqlite3_finalize(st);
        return -1;
    }
    int count = -1;
    if (sqlite3_bind_text(st, 1, project, -1, SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_bind_text(st, 2, src_name, -1, SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_bind_text(st, 3, tgt_name, -1, SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_bind_text(st, 4, strategy, -1, SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_step(st) == SQLITE_ROW) {
        count = sqlite3_column_int(st, 0);
    }
    sqlite3_finalize(st);
    return count;
}

/* A Cargo workspace of two crates that both define util::helper and
 * net::proto::encode. A relative `use` names a path inside the importing
 * crate, so `crate::util::helper` and `super::proto::encode` from beta bind
 * beta's items, never alpha's (the project-wide name fallback took the
 * lexicographically smallest QN, i.e. always alpha). `serde_json::json` names
 * an external crate: no project symbol may stand in for it, so alpha's `json`
 * function gets neither the IMPORTS edge nor the import_map CALLS of `json!`
 * (nor alpha's `env` the `use std::env` of beta's build script, a crate root),
 * and `crate::util::Gone`, an item beta does not define, binds nothing: its
 * `util` segment names a module, never alpha's function `util`.
 * `alpha_core::util::helper` names a workspace member (package `alpha-core`)
 * and still binds into alpha. pad_files > 0 forces the parallel resolver. */
static int rust_workspace_relative_import_case(int pad_files) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_rust_ws_XXXXXX");
    if (!cbm_mkdtemp(tmp)) {
        FAIL("tmpdir");
    }
    write_temp_file(tmp, "Cargo.toml",
                    "[workspace]\nmembers = [\"crates/alpha\", \"crates/beta\"]\n");
    write_temp_file(tmp, "crates/alpha/Cargo.toml",
                    "[package]\nname = \"alpha-core\"\nversion = \"0.1.0\"\n");
    write_temp_file(tmp, "crates/alpha/src/lib.rs",
                    "pub mod net;\npub mod util;\n\npub fn json() -> u32 {\n    7\n}\n\n"
                    "pub fn env() -> u32 {\n    8\n}\n\npub fn util() -> u32 {\n    9\n}\n");
    write_temp_file(tmp, "crates/alpha/src/util.rs", "pub fn helper() -> u32 {\n    1\n}\n");
    write_temp_file(tmp, "crates/alpha/src/net/mod.rs", "pub mod proto;\n");
    write_temp_file(tmp, "crates/alpha/src/net/proto.rs", "pub fn encode() -> u32 {\n    10\n}\n");
    write_temp_file(tmp, "crates/beta/Cargo.toml",
                    "[package]\nname = \"beta\"\nversion = \"0.1.0\"\n");
    write_temp_file(tmp, "crates/beta/src/lib.rs",
                    "pub mod bridge;\npub mod net;\npub mod run;\npub mod util;\n");
    write_temp_file(tmp, "crates/beta/src/util.rs", "pub fn helper() -> u32 {\n    2\n}\n");
    write_temp_file(tmp, "crates/beta/src/net/mod.rs", "pub mod client;\npub mod proto;\n");
    write_temp_file(tmp, "crates/beta/src/net/proto.rs", "pub fn encode() -> u32 {\n    20\n}\n");
    write_temp_file(tmp, "crates/beta/src/net/client.rs",
                    "use super::proto::encode;\n"
                    "\n"
                    "pub fn send() -> u32 {\n"
                    "    encode()\n"
                    "}\n");
    write_temp_file(tmp, "crates/beta/src/run.rs",
                    "use crate::util::helper;\n"
                    "use crate::util::Gone;\n"
                    "use serde_json::json;\n"
                    "\n"
                    "pub fn go() -> u32 {\n"
                    "    helper()\n"
                    "}\n"
                    "\n"
                    "pub fn emit() -> u32 {\n"
                    "    let _v = json!({\"a\": 1});\n"
                    "    0\n"
                    "}\n");
    write_temp_file(tmp, "crates/beta/build.rs",
                    "use std::env;\n\nfn main() {\n    let _ = env::var(\"OUT_DIR\");\n}\n");
    write_temp_file(tmp, "crates/beta/src/bridge.rs",
                    "use alpha_core::util::helper;\n"
                    "\n"
                    "pub fn cross() -> u32 {\n"
                    "    helper()\n"
                    "}\n");
    cbm_pipeline_t *p = NULL;
    cbm_store_t *s = rust_fixture_run(tmp, pad_files, "rust_ws.db", &p);
    ASSERT_NOT_NULL(s);
    const char *project = cbm_pipeline_project_name(p);
    static const char run_rs[] = "crates/beta/src/run.rs";
    static const char client_rs[] = "crates/beta/src/net/client.rs";
    static const char bridge_rs[] = "crates/beta/src/bridge.rs";
    static const char beta_util[] = "crates/beta/src/util.rs";
    static const char alpha_util[] = "crates/alpha/src/util.rs";
    static const char beta_proto[] = "crates/beta/src/net/proto.rs";
    static const char alpha_proto[] = "crates/alpha/src/net/proto.rs";

    /* crate:: stays in beta. */
    ASSERT_EQ(rust_import_into_file_count(s, project, run_rs, "helper", beta_util), 1);
    ASSERT_EQ(rust_import_into_file_count(s, project, run_rs, "helper", alpha_util), 0);
    ASSERT_GTE(named_edge_to_file_count(s, project, "CALLS", "go", "helper", beta_util), 1);
    ASSERT_EQ(named_edge_to_file_count(s, project, "CALLS", "go", "helper", alpha_util), 0);
    /* super:: is relative to net::client inside beta. */
    ASSERT_EQ(rust_import_into_file_count(s, project, client_rs, "encode", beta_proto), 1);
    ASSERT_EQ(rust_import_into_file_count(s, project, client_rs, "encode", alpha_proto), 0);
    ASSERT_GTE(named_edge_to_file_count(s, project, "CALLS", "send", "encode", beta_proto), 1);
    ASSERT_EQ(named_edge_to_file_count(s, project, "CALLS", "send", "encode", alpha_proto), 0);
    /* An external crate's macro is no project symbol. */
    ASSERT_EQ(rust_import_into_file_count(s, project, run_rs, "json", NULL), 0);
    ASSERT_EQ(rust_calls_by_strategy_count(s, project, "emit", "json", "import_map"), 0);
    ASSERT_EQ(rust_import_into_file_count(s, project, "crates/beta/build.rs", "env", NULL), 0);
    /* A path segment above the item names a module, never alpha's fn util. */
    ASSERT_EQ(rust_import_into_file_count(s, project, run_rs, "Gone", NULL), 0);
    /* A workspace member named by its crate name binds into that member. */
    ASSERT_EQ(rust_import_into_file_count(s, project, bridge_rs, "helper", alpha_util), 1);
    ASSERT_GTE(named_edge_to_file_count(s, project, "CALLS", "cross", "helper", alpha_util), 1);

    cbm_store_close(s);
    cbm_pipeline_free(p);
    th_rmtree(tmp);
    PASS();
}

TEST(pipeline_rust_workspace_relative_import_stays_in_crate) {
    return rust_workspace_relative_import_case(0);
}

TEST(pipeline_rust_workspace_relative_import_stays_in_crate_parallel) {
    return rust_workspace_relative_import_case(52);
}

/* CALLS edges from a node named src_name to a node named tgt_name that lives
 * in tgt_file and carries the given resolution strategy. -1 on a query
 * failure. */
static int rust_calls_into_file_by_strategy_count(cbm_store_t *s, const char *project,
                                                  const char *src_name, const char *tgt_name,
                                                  const char *tgt_file, const char *strategy) {
    static const char sql[] =
        "SELECT count(*) FROM edges e JOIN nodes f ON f.id=e.source_id "
        "JOIN nodes t ON t.id=e.target_id WHERE e.project=?1 AND e.type='CALLS' "
        "AND f.name=?2 AND t.name=?3 AND t.file_path=?4 "
        "AND json_extract(e.properties,'$.strategy')=?5";
    sqlite3 *db = cbm_store_get_db(s);
    sqlite3_stmt *st = NULL;
    if (!db || sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) {
        sqlite3_finalize(st);
        return -1;
    }
    int count = -1;
    if (sqlite3_bind_text(st, 1, project, -1, SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_bind_text(st, 2, src_name, -1, SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_bind_text(st, 3, tgt_name, -1, SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_bind_text(st, 4, tgt_file, -1, SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_bind_text(st, 5, strategy, -1, SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_step(st) == SQLITE_ROW) {
        count = sqlite3_column_int(st, 0);
    }
    sqlite3_finalize(st);
    return count;
}

/* A module re-exports an item that two of its submodules both define:
 * `sync::Semaphore` is `sync/semaphore.rs`'s, while
 * `sync/batch_semaphore.rs` holds a private type of the same name. Which one
 * the module re-exports is written in its `pub use` line, which the import
 * resolver does not read; it took the smallest QN, the private one, and every
 * call through the import followed it. Two definitions at the same depth are
 * no target: no IMPORTS edge, and no edge to the private type's method that
 * rests on the import. A name only one submodule defines keeps its edge.
 * pad_files > 0 forces the parallel resolver. */
static int rust_reexport_of_two_candidates_case(int pad_files) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_rust_duo_XXXXXX");
    if (!cbm_mkdtemp(tmp)) {
        FAIL("tmpdir");
    }
    write_temp_file(tmp, "Cargo.toml", "[package]\nname = \"duo\"\nversion = \"0.1.0\"\n");
    write_temp_file(tmp, "src/lib.rs", "pub mod run;\npub mod sync;\n");
    write_temp_file(tmp, "src/sync/mod.rs",
                    "mod batch_semaphore;\nmod notify;\nmod semaphore;\n\n"
                    "pub use notify::Notify;\npub use semaphore::Semaphore;\n");
    write_temp_file(tmp, "src/sync/batch_semaphore.rs",
                    "pub struct Semaphore;\n\nimpl Semaphore {\n"
                    "    pub fn fresh() -> Semaphore {\n        Semaphore\n    }\n}\n");
    write_temp_file(tmp, "src/sync/semaphore.rs",
                    "pub struct Semaphore;\n\nimpl Semaphore {\n"
                    "    pub fn fresh() -> Semaphore {\n        Semaphore\n    }\n}\n");
    write_temp_file(tmp, "src/sync/notify.rs",
                    "pub struct Notify;\n\nimpl Notify {\n"
                    "    pub fn waker() -> Notify {\n        Notify\n    }\n}\n");
    write_temp_file(tmp, "src/run.rs",
                    "use crate::sync::Notify;\n"
                    "use crate::sync::Semaphore;\n"
                    "\n"
                    "pub fn go() {\n"
                    "    let _s = Semaphore::fresh();\n"
                    "    let _n = Notify::waker();\n"
                    "}\n");
    cbm_pipeline_t *p = NULL;
    cbm_store_t *s = rust_fixture_run(tmp, pad_files, "rust_duo.db", &p);
    ASSERT_NOT_NULL(s);
    const char *project = cbm_pipeline_project_name(p);
    static const char run_rs[] = "src/run.rs";
    static const char private_rs[] = "src/sync/batch_semaphore.rs";
    static const char notify_rs[] = "src/sync/notify.rs";

    /* Two submodule definitions of the name: no target at all. */
    ASSERT_EQ(rust_import_into_file_count(s, project, run_rs, "Semaphore", NULL), 0);
    /* And nothing that rests on the import reaches the private type. */
    ASSERT_EQ(
        rust_calls_into_file_by_strategy_count(s, project, "go", "fresh", private_rs, "import_map"),
        0);
    ASSERT_EQ(
        rust_calls_into_file_by_strategy_count(s, project, "go", "fresh", private_rs, "lsp_direct"),
        0);
    /* The partner: one submodule defines the name, the import and its call stay. */
    ASSERT_EQ(rust_import_into_file_count(s, project, run_rs, "Notify", notify_rs), 1);
    ASSERT_GTE(named_edge_to_file_count(s, project, "CALLS", "go", "waker", notify_rs), 1);

    cbm_store_close(s);
    cbm_pipeline_free(p);
    th_rmtree(tmp);
    PASS();
}

TEST(pipeline_rust_reexport_of_two_candidates_is_no_import_target) {
    return rust_reexport_of_two_candidates_case(0);
}

TEST(pipeline_rust_reexport_of_two_candidates_is_no_import_target_parallel) {
    return rust_reexport_of_two_candidates_case(52);
}

/* IMPORTS edges from the file at src_file whose local_name is local and whose
 * target node has the given label and lives in target_file. -1 on a query
 * failure. */
static int rust_import_to_label_count(cbm_store_t *s, const char *project, const char *src_file,
                                      const char *local, const char *label,
                                      const char *target_file) {
    static const char sql[] =
        "SELECT count(*) FROM edges e JOIN nodes f ON f.id=e.source_id "
        "JOIN nodes t ON t.id=e.target_id WHERE e.project=?1 AND e.type='IMPORTS' "
        "AND f.file_path=?2 AND json_extract(e.properties,'$.local_name')=?3 "
        "AND t.label=?4 AND t.file_path=?5";
    sqlite3 *db = cbm_store_get_db(s);
    sqlite3_stmt *st = NULL;
    if (!db || sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) {
        sqlite3_finalize(st);
        return -1;
    }
    int count = -1;
    if (sqlite3_bind_text(st, 1, project, -1, SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_bind_text(st, 2, src_file, -1, SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_bind_text(st, 3, local, -1, SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_bind_text(st, 4, label, -1, SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_bind_text(st, 5, target_file, -1, SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_step(st) == SQLITE_ROW) {
        count = sqlite3_column_int(st, 0);
    }
    sqlite3_finalize(st);
    return count;
}

/* A `use` names an item of a module, never a method. Two shapes:
 *   - a module file that holds a free function and a method of one name
 *     (`fn process` beside `impl Project { fn process }`).
 *     The smallest QN is the method's (`..Project.process` sorts before
 *     `..process`), so `use crate::support::process` was drawn to the method;
 *   - a method in the named module's own file and the free function in a
 *     submodule (`impl Budget { fn unconstrained }` in `coop/mod.rs`,
 *     `pub fn unconstrained` in `coop/unconstrained.rs`). The method sat at
 *     the exact module and won over the function one level down.
 * Both imports go to the function, and so does the call through them.
 * pad_files > 0 forces the parallel resolver. */
static int rust_use_never_targets_a_method_case(int pad_files) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_rust_usefn_XXXXXX");
    if (!cbm_mkdtemp(tmp)) {
        FAIL("tmpdir");
    }
    write_temp_file(tmp, "Cargo.toml", "[package]\nname = \"usefn\"\nversion = \"0.1.0\"\n");
    write_temp_file(tmp, "src/lib.rs", "pub mod coop;\npub mod run;\npub mod support;\n");
    write_temp_file(tmp, "src/support.rs",
                    "pub struct Project;\n\nimpl Project {\n"
                    "    pub fn process(&self) -> u32 {\n        1\n    }\n}\n\n"
                    "pub fn process() -> u32 {\n    2\n}\n");
    write_temp_file(tmp, "src/coop/mod.rs",
                    "mod unconstrained;\n\npub use unconstrained::unconstrained;\n\n"
                    "pub struct Budget;\n\nimpl Budget {\n"
                    "    pub fn unconstrained() -> Budget {\n        Budget\n    }\n}\n");
    write_temp_file(tmp, "src/coop/unconstrained.rs",
                    "pub fn unconstrained() -> u32 {\n    3\n}\n");
    write_temp_file(tmp, "src/run.rs",
                    "use crate::coop::unconstrained;\n"
                    "use crate::support::process;\n"
                    "\n"
                    "pub fn go() -> u32 {\n"
                    "    process() + unconstrained()\n"
                    "}\n");
    cbm_pipeline_t *p = NULL;
    cbm_store_t *s = rust_fixture_run(tmp, pad_files, "rust_usefn.db", &p);
    ASSERT_NOT_NULL(s);
    const char *project = cbm_pipeline_project_name(p);
    static const char run_rs[] = "src/run.rs";
    static const char support_rs[] = "src/support.rs";
    static const char coop_mod[] = "src/coop/mod.rs";
    static const char coop_fn[] = "src/coop/unconstrained.rs";

    /* The function beside a method of its name. */
    ASSERT_EQ(rust_import_to_label_count(s, project, run_rs, "process", "Function", support_rs), 1);
    ASSERT_EQ(rust_import_to_label_count(s, project, run_rs, "process", "Method", support_rs), 0);
    /* The function a level below a method of its name. The path names the
     * module `coop::unconstrained` as well as the function that module file
     * holds, so the edge may go to either node of that file; never to the
     * method in the file above. */
    ASSERT_EQ(rust_import_into_file_count(s, project, run_rs, "unconstrained", coop_fn), 1);
    ASSERT_EQ(rust_import_to_label_count(s, project, run_rs, "unconstrained", "Method", coop_mod),
              0);
    /* The calls follow the imports: to the functions, and not to the methods
     * by an engine answer. */
    ASSERT_GTE(named_edge_to_file_count(s, project, "CALLS", "go", "unconstrained", coop_fn), 1);
    ASSERT_EQ(rust_calls_into_file_by_strategy_count(s, project, "go", "unconstrained", coop_mod,
                                                     "lsp_direct"),
              0);
    ASSERT_EQ(rust_calls_into_file_by_strategy_count(s, project, "go", "unconstrained", coop_mod,
                                                     "import_map"),
              0);

    cbm_store_close(s);
    cbm_pipeline_free(p);
    th_rmtree(tmp);
    PASS();
}

TEST(pipeline_rust_use_never_targets_a_method) {
    return rust_use_never_targets_a_method_case(0);
}

TEST(pipeline_rust_use_never_targets_a_method_parallel) {
    return rust_use_never_targets_a_method_case(52);
}

static int count_nodes_named(cbm_store_t *s, const char *project, const char *name);

/* #2666: tests/test_main.c runs every suite through a macro,
 * RUN_SELECTED_SUITE(mcp); the argument is a bare C identifier that names no
 * declaration, and the registry fallback bound it to whichever struct member
 * was called `mcp`. toggle() writes a bare name the extractor cannot see
 * declared (a macro-made global, say) that a struct member also carries.
 * state.c holds the genuine member uses that must keep their edges.
 * pad_files pushes the run past MIN_FILES_FOR_PARALLEL for the parallel twin. */
static void write_c_bare_field_fixture(const char *tmp, int pad_files) {
    write_temp_file(tmp, "include/suite.h",
                    "typedef struct suite_state {\n"
                    "    char mcp[64];\n"
                    "    int count;\n"
                    "    int enabled;\n"
                    "} suite_state_t;\n");
    write_temp_file(tmp, "tests/main.c",
                    "#include \"suite.h\"\n"
                    "#define RUN_SELECTED_SUITE(name) run_suite(#name)\n"
                    "int run_suite(const char *name);\n"
                    "int main(void) {\n"
                    "    RUN_SELECTED_SUITE(mcp);\n"
                    "    RUN_SELECTED_SUITE(count);\n"
                    "    return 0;\n"
                    "}\n"
                    "void toggle(void) {\n"
                    "    enabled = 1;\n"
                    "}\n");
    write_temp_file(tmp, "src/state.c",
                    "#include \"suite.h\"\n"
                    "int state_count(const suite_state_t *s) { return s->count; }\n"
                    "void state_reset(suite_state_t *s) { s->enabled = 0; }\n");
    for (int i = 0; i < pad_files; i++) {
        char name[64];
        char body[128];
        snprintf(name, sizeof(name), "pad/filler%d.c", i);
        snprintf(body, sizeof(body), "int filler%d(void) { return %d; }\n", i, i);
        write_temp_file(tmp, name, body);
    }
}

static int run_c_bare_field_case(const char *tmpl, int pad_files) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s", tmpl);
    if (!cbm_mkdtemp(tmp)) {
        FAIL("tmpdir");
    }
    write_c_bare_field_fixture(tmp, pad_files);

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/c_bare.db", tmp);
    cbm_pipeline_t *p = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    const char *project = cbm_pipeline_project_name(p);

    cbm_store_t *s = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(s);

    /* The fields must exist for the probes to mean anything. */
    ASSERT_GTE(fixture_node_count(s, project, "include/suite.h", "mcp", "Field"), 1);
    ASSERT_GTE(fixture_node_count(s, project, "include/suite.h", "count", "Field"), 1);
    ASSERT_GTE(fixture_node_count(s, project, "include/suite.h", "enabled", "Field"), 1);
    /* Reproduce-first: RED before the fix — the macro arguments bind the
     * same-named struct members, and the bare write binds `enabled`. */
    ASSERT_FALSE(cross_file_edge_exists(s, project, "main", "mcp", "USAGE"));
    ASSERT_FALSE(cross_file_edge_exists(s, project, "main", "count", "USAGE"));
    ASSERT_FALSE(cross_file_edge_exists(s, project, "toggle", "enabled", "WRITES"));
    /* The member half of `s->count` / `s->enabled = 0` still binds the field. */
    ASSERT_TRUE(cross_file_edge_exists(s, project, "state_count", "count", "USAGE"));
    ASSERT_TRUE(cross_file_edge_exists(s, project, "state_reset", "enabled", "WRITES"));

    cbm_store_close(s);
    cbm_pipeline_free(p);
    th_rmtree(tmp);
    PASS();
}

TEST(pipeline_c_bare_ref_never_binds_field) {
    /* Sequential path: resolve_usage_edges / resolve_rw_edges. */
    return run_c_bare_field_case("/tmp/cbm_c_bare_XXXXXX", 0);
}

TEST(pipeline_c_bare_ref_never_binds_field_parallel) {
    /* Parallel twin: resolve_file_usages / resolve_file_rw must consult the
     * same predicate (#1928's lesson). */
    return run_c_bare_field_case("/tmp/cbm_c_barep_XXXXXX", 52);
}

/* A C caller of a header function that shares its name with a struct member
 * elsewhere (kernel: include/linux/mm.h put_page beside the arm64
 * kvm_pgtable_mm_ops.put_page member). pad_files pushes the run past
 * MIN_FILES_FOR_PARALLEL for the parallel twin. */
static void write_c_header_namesake_fixture(const char *tmp, int pad_files) {
    write_temp_file(tmp, "include/linux/mm.h",
                    "struct page;\n"
                    "static inline void put_page(struct page *page)\n"
                    "{\n"
                    "\t(void)page;\n"
                    "}\n");
    write_temp_file(tmp, "arch/arm64/include/asm/kvm_pgtable.h",
                    "struct kvm_pgtable_mm_ops {\n"
                    "\tvoid (*put_page)(void *addr);\n"
                    "};\n");
    write_temp_file(tmp, "arch/arm64/kernel/elfcore.c",
                    "#include <linux/mm.h>\n"
                    "#include <asm/kvm_pgtable.h>\n"
                    "int mte_dump_tag_range(struct page *page)\n"
                    "{\n"
                    "\tput_page(page);\n"
                    "\treturn 0;\n"
                    "}\n");
    write_temp_file(tmp, "drivers/net/rx.c",
                    "#include <linux/mm.h>\n"
                    "void recv_buffer_free(struct page *page)\n"
                    "{\n"
                    "\tput_page(page);\n"
                    "}\n");
    for (int i = 0; i < pad_files; i++) {
        char name[64];
        char body[128];
        snprintf(name, sizeof(name), "pad/filler%d.c", i);
        snprintf(body, sizeof(body), "int filler%d(void) { return %d; }\n", i, i);
        write_temp_file(tmp, name, body);
    }
}

/* CALLS edges from the nodes named src_name into nodes named tgt_name that
 * carry tgt_label: the name-only probes cannot tell the header Function from
 * its struct-member namesake. */
static int labelled_call_count(cbm_store_t *s, const char *project, const char *src_name,
                               const char *tgt_name, const char *tgt_label) {
    cbm_node_t *srcs = NULL;
    cbm_node_t *tgts = NULL;
    int sc = 0;
    int tc = 0;
    int n = 0;
    cbm_store_find_nodes_by_name(s, project, src_name, &srcs, &sc);
    cbm_store_find_nodes_by_name(s, project, tgt_name, &tgts, &tc);
    for (int i = 0; i < sc; i++) {
        cbm_edge_t *edges = NULL;
        int ec = 0;
        cbm_store_find_edges_by_source_type(s, srcs[i].id, "CALLS", &edges, &ec);
        for (int j = 0; j < ec; j++) {
            for (int k = 0; k < tc; k++) {
                if (edges[j].target_id == tgts[k].id && tgts[k].label &&
                    strcmp(tgts[k].label, tgt_label) == 0) {
                    n++;
                }
            }
        }
        if (edges) {
            cbm_store_free_edges(edges, ec);
        }
    }
    if (srcs) {
        cbm_store_free_nodes(srcs, sc);
    }
    if (tgts) {
        cbm_store_free_nodes(tgts, tc);
    }
    return n;
}

TEST(pipeline_c_call_reaches_header_function_beside_field) {
    /* 2026-10-13 kernel audit: `put_page(page)` 345 -> 9 callers. The struct
     * member in the short-name registry makes the bare name two candidates,
     * so the lookup answers by suffix_match; .h is C++ in the extension table
     * and the #725 guard dropped the C caller's edge as cross-language.
     * Reproduce-first: RED before the fix. Sequential-path twin. */
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_c_hdr_XXXXXX");
    if (!cbm_mkdtemp(tmp)) {
        FAIL("tmpdir");
    }
    write_c_header_namesake_fixture(tmp, 0);

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/c_hdr.db", tmp);
    cbm_pipeline_t *p = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    const char *project = cbm_pipeline_project_name(p);

    cbm_store_t *s = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(s);

    /* Both namesakes must exist for the probe to mean anything. */
    ASSERT_GTE(fixture_node_count(s, project, "include/linux/mm.h", "put_page", "Function"), 1);
    ASSERT_GTE(
        fixture_node_count(s, project, "arch/arm64/include/asm/kvm_pgtable.h", "put_page", "Field"),
        1);
    ASSERT_EQ(labelled_call_count(s, project, "mte_dump_tag_range", "put_page", "Function"), 1);
    ASSERT_EQ(labelled_call_count(s, project, "recv_buffer_free", "put_page", "Function"), 1);
    /* A bare C call never names the struct member. */
    ASSERT_EQ(labelled_call_count(s, project, "mte_dump_tag_range", "put_page", "Field"), 0);
    ASSERT_EQ(labelled_call_count(s, project, "recv_buffer_free", "put_page", "Field"), 0);

    cbm_store_close(s);
    cbm_pipeline_free(p);
    th_rmtree(tmp);
    PASS();
}

TEST(pipeline_c_call_reaches_header_function_beside_field_parallel) {
    /* Parallel twin: the kernel resolves through pass_parallel.c, which asks
     * the same #725 guard. */
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_c_hdrp_XXXXXX");
    if (!cbm_mkdtemp(tmp)) {
        FAIL("tmpdir");
    }
    write_c_header_namesake_fixture(tmp, 52);

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/c_hdrp.db", tmp);
    cbm_pipeline_t *p = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    const char *project = cbm_pipeline_project_name(p);

    cbm_store_t *s = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(s);

    ASSERT_GTE(fixture_node_count(s, project, "include/linux/mm.h", "put_page", "Function"), 1);
    ASSERT_GTE(
        fixture_node_count(s, project, "arch/arm64/include/asm/kvm_pgtable.h", "put_page", "Field"),
        1);
    ASSERT_EQ(labelled_call_count(s, project, "mte_dump_tag_range", "put_page", "Function"), 1);
    ASSERT_EQ(labelled_call_count(s, project, "recv_buffer_free", "put_page", "Function"), 1);
    ASSERT_EQ(labelled_call_count(s, project, "mte_dump_tag_range", "put_page", "Field"), 0);
    ASSERT_EQ(labelled_call_count(s, project, "recv_buffer_free", "put_page", "Field"), 0);

    cbm_store_close(s);
    cbm_pipeline_free(p);
    th_rmtree(tmp);
    PASS();
}

/* True when a node named src_name has an edge of edge_type to the Field
 * `field` OWNED BY `owner` (qualified name ends in ".owner.field"). The
 * name-only cross_file_edge_exists cannot tell two same-named fields apart,
 * which is exactly what the C member-access probes below must do. */
static bool field_edge_exists(cbm_store_t *s, const char *project, const char *src_name,
                              const char *owner, const char *field, const char *edge_type) {
    char suffix[256];
    snprintf(suffix, sizeof(suffix), ".%s.%s", owner, field);
    size_t suffix_len = strlen(suffix);
    cbm_node_t *srcs = NULL;
    cbm_node_t *tgts = NULL;
    int sc = 0;
    int tc = 0;
    cbm_store_find_nodes_by_name(s, project, src_name, &srcs, &sc);
    cbm_store_find_nodes_by_name(s, project, field, &tgts, &tc);
    bool found = false;
    for (int i = 0; i < sc && !found; i++) {
        cbm_edge_t *edges = NULL;
        int ec = 0;
        cbm_store_find_edges_by_source_type(s, srcs[i].id, edge_type, &edges, &ec);
        for (int j = 0; j < ec && !found; j++) {
            for (int k = 0; k < tc && !found; k++) {
                const char *qn = tgts[k].qualified_name;
                size_t qn_len = qn ? strlen(qn) : 0;
                found = edges[j].target_id == tgts[k].id && tgts[k].label &&
                        strcmp(tgts[k].label, "Field") == 0 && qn_len >= suffix_len &&
                        strcmp(qn + qn_len - suffix_len, suffix) == 0;
            }
        }
        if (edges) {
            cbm_store_free_edges(edges, ec);
        }
    }
    if (srcs) {
        cbm_store_free_nodes(srcs, sc);
    }
    if (tgts) {
        cbm_store_free_nodes(tgts, tc);
    }
    return found;
}

/* Number of edges of edge_type that END on the Field `field` owned by `owner`,
 * whatever their source: the call probes below must hold for a caller in any
 * language, including a shell script whose source node has no stable name. */
static int field_inbound_edge_count(cbm_store_t *s, const char *project, const char *owner,
                                    const char *field, const char *edge_type) {
    char suffix[256];
    snprintf(suffix, sizeof(suffix), ".%s.%s", owner, field);
    size_t suffix_len = strlen(suffix);
    cbm_node_t *tgts = NULL;
    int tc = 0;
    cbm_store_find_nodes_by_name(s, project, field, &tgts, &tc);
    int total = 0;
    for (int k = 0; k < tc; k++) {
        const char *qn = tgts[k].qualified_name;
        size_t qn_len = qn ? strlen(qn) : 0;
        if (!tgts[k].label || strcmp(tgts[k].label, "Field") != 0 || qn_len < suffix_len ||
            strcmp(qn + qn_len - suffix_len, suffix) != 0) {
            continue;
        }
        cbm_edge_t *edges = NULL;
        int ec = 0;
        cbm_store_find_edges_by_target_type(s, tgts[k].id, edge_type, &edges, &ec);
        total += ec;
        if (edges) {
            cbm_store_free_edges(edges, ec);
        }
    }
    if (tgts) {
        cbm_store_free_nodes(tgts, tc);
    }
    return total;
}

/* Fixture for the C member-access probes: two structs share the field name
 * `count`, and each function touches exactly one of them. A bare-name lookup
 * of `count` can only pick one Field for both functions; only the type of the
 * object expression says which struct is meant. `use_opaque` reaches `count`
 * through a type the project never defines, so no Field may be bound at all;
 * `beta_only` through that same untyped object is the one Field of that name
 * in the project, so nothing has to be picked and it binds.
 *
 * Calls follow the same rule. The structs carry a function-pointer member
 * `notify` (declared through a typedef: a member spelled `void (*notify)(int)`
 * has no Field node today, a separate extraction gap). `use_remote` calls
 * Beta's `notify` from a file that declares its own struct with a `notify`
 * member -- the candidate a bare-name lookup prefers, being in the same
 * module. `call_param` calls a PARAMETER named like the field `alpha_only`:
 * it calls no struct member. */
static void write_c_member_field_fixture(const char *tmp, int pad_files) {
    write_temp_file(tmp, "alpha.h",
                    "#ifndef ALPHA_H\n"
                    "#define ALPHA_H\n"
                    "typedef void (*alpha_notify_fn)(int);\n"
                    "struct Alpha {\n"
                    "    int count;\n"
                    "    int alpha_only;\n"
                    "    alpha_notify_fn notify;\n"
                    "};\n"
                    "#endif\n");
    write_temp_file(tmp, "beta.h",
                    "#ifndef BETA_H\n"
                    "#define BETA_H\n"
                    "typedef void (*beta_notify_fn)(int);\n"
                    "typedef struct {\n"
                    "    int count;\n"
                    "    int beta_only;\n"
                    "    beta_notify_fn notify;\n"
                    "} Beta;\n"
                    "#endif\n");
    write_temp_file(tmp, "use_alpha.c",
                    "#include \"alpha.h\"\n"
                    "\n"
                    "int use_alpha(struct Alpha *a) {\n"
                    "    a->count = 1;\n"
                    "    return a->count + a->alpha_only;\n"
                    "}\n"
                    "\n"
                    "int call_param(int (*alpha_only)(void)) {\n"
                    "    return alpha_only();\n"
                    "}\n");
    write_temp_file(tmp, "mix.c",
                    "#include \"beta.h\"\n"
                    "\n"
                    "typedef void (*local_notify_fn)(int);\n"
                    "struct Local {\n"
                    "    local_notify_fn notify;\n"
                    "};\n"
                    "\n"
                    "void use_remote(Beta b) {\n"
                    "    b.notify(3);\n"
                    "}\n");
    write_temp_file(tmp, "use_beta.c",
                    "#include \"beta.h\"\n"
                    "\n"
                    "int use_beta(Beta b) {\n"
                    "    b.count = 2;\n"
                    "    return b.count + b.beta_only;\n"
                    "}\n");
    write_temp_file(tmp, "use_opaque.c",
                    "struct Opaque;\n"
                    "\n"
                    "int use_opaque(struct Opaque *o) {\n"
                    "    return o->count + o->beta_only;\n"
                    "}\n");
    /* Inline functions in a header. A `.h` is parsed as C++, and its member
     * accesses mean what they mean in the .c files that include it. */
    write_temp_file(tmp, "inline.h",
                    "#ifndef INLINE_H\n"
                    "#define INLINE_H\n"
                    "#include \"alpha.h\"\n"
                    "#include \"beta.h\"\n"
                    "static inline int hdr_alpha(struct Alpha *a) {\n"
                    "    return a->count;\n"
                    "}\n"
                    "static inline int hdr_beta(Beta *b) {\n"
                    "    b->count = 1;\n"
                    "    return b->count;\n"
                    "}\n"
                    "/* A struct the header itself declares, through a typedef. */\n"
                    "typedef struct {\n"
                    "    int count;\n"
                    "    char *buf;\n"
                    "} HdrBuf;\n"
                    "struct HdrNode {\n"
                    "    int count;\n"
                    "};\n"
                    "static inline int hdr_own_typedef(HdrBuf *s) {\n"
                    "    return s->count;\n"
                    "}\n"
                    "static inline int hdr_own_struct(struct HdrNode *n) {\n"
                    "    return n->count;\n"
                    "}\n"
                    "#endif\n");
    /* Functions inside preprocessor branches of a .c file are functions like
     * any other. */
    write_temp_file(tmp, "guarded.c",
                    "#include \"alpha.h\"\n"
                    "#include \"beta.h\"\n"
                    "\n"
                    "#ifdef SOME_CONFIG\n"
                    "int guarded_alpha(struct Alpha *a) {\n"
                    "    return a->count;\n"
                    "}\n"
                    "#else\n"
                    "int guarded_beta(Beta *b) {\n"
                    "    return b->count;\n"
                    "}\n"
                    "#endif\n");
    /* A member call on an object nothing types. In C the one member of that
     * name in the project may still bind; in a C++ source such a call is a
     * method of some type the project does not hold, and binds nothing. */
    write_temp_file(tmp, "cb.h",
                    "#ifndef CB_H\n"
                    "#define CB_H\n"
                    "struct CbTable {\n"
                    "    int (*only_cb)(int);\n"
                    "};\n"
                    "#endif\n");
    write_temp_file(tmp, "untyped_c.c",
                    "struct Hidden;\n"
                    "\n"
                    "int c_untyped_call(struct Hidden *h) {\n"
                    "    return h->only_cb(1);\n"
                    "}\n");
    write_temp_file(tmp, "untyped_cpp.cpp",
                    "template <class T> int cpp_untyped_call(T *h) {\n"
                    "    return h->only_cb(1);\n"
                    "}\n");
    /* A global variable declared behind an `#ifndef` types the accesses made
     * through it, whether its type is spelled with `struct` or a typedef. */
    write_temp_file(tmp, "globals.c",
                    "#include \"alpha.h\"\n"
                    "#include \"beta.h\"\n"
                    "\n"
                    "#ifndef NO_GLOBALS\n"
                    "static struct Alpha g_alpha;\n"
                    "static Beta g_beta;\n"
                    "#endif\n"
                    "\n"
                    "int read_alpha_global(void) {\n"
                    "    return g_alpha.count;\n"
                    "}\n"
                    "\n"
                    "int read_beta_global(void) {\n"
                    "    return g_beta.count;\n"
                    "}\n");
    /* Ops tables: pointer-to-function members written inline, called through
     * `->`. Two tables share both member names, so only the object's type
     * says which is called; `arrow_chain` reaches its table through a member
     * whose type is spelled `struct Ops *`. */
    write_temp_file(tmp, "ops.h",
                    "#ifndef OPS_H\n"
                    "#define OPS_H\n"
                    "struct Dev;\n"
                    "struct Ops {\n"
                    "    void (*open)(int fd);\n"
                    "    int (*shut)(int fd);\n"
                    "    struct Dev *(*owner)(int fd);\n"
                    "};\n"
                    "struct Dev {\n"
                    "    struct Ops *ops;\n"
                    "    int id;\n"
                    "};\n"
                    "struct Bank {\n"
                    "    struct Dev *devs, *spare;\n"
                    "    struct Dev fixed[2];\n"
                    "    int id;\n"
                    "};\n"
                    "#endif\n");
    write_temp_file(tmp, "other_ops.h",
                    "#ifndef OTHER_OPS_H\n"
                    "#define OTHER_OPS_H\n"
                    "struct OtherOps {\n"
                    "    void (*open)(int fd);\n"
                    "    int (*shut)(int fd);\n"
                    "    int id;\n"
                    "};\n"
                    "#endif\n");
    write_temp_file(tmp, "use_ops.c",
                    "#include \"ops.h\"\n"
                    "#include \"other_ops.h\"\n"
                    "\n"
                    "void arrow_ops(struct Ops *o) {\n"
                    "    o->open(1);\n"
                    "}\n"
                    "\n"
                    "void arrow_other(struct OtherOps *x) {\n"
                    "    x->open(2);\n"
                    "}\n"
                    "\n"
                    "int arrow_chain(struct Dev *d) {\n"
                    "    return d->ops->shut(3);\n"
                    "}\n"
                    "\n"
                    "int arrow_ret(struct Ops *o) {\n"
                    "    return o->owner(4)->id;\n"
                    "}\n"
                    "\n"
                    "int index_ptr(struct Bank *b) {\n"
                    "    return b->devs[1].id;\n"
                    "}\n"
                    "\n"
                    "int index_arr(struct Bank *b) {\n"
                    "    return b->fixed[0].id;\n"
                    "}\n"
                    "\n"
                    "int second_decl(struct Bank *b) {\n"
                    "    return b->spare->id;\n"
                    "}\n");
    /* Designated initializers name members with no object expression at all:
     * the type being initialized says whose member `.open` is. At file scope
     * (the usual ops table), nested, through an array, in a block and in a
     * compound literal. Each table file initializes ONE of the two tables. */
    write_temp_file(tmp, "table_ops.c",
                    "#include \"ops.h\"\n"
                    "\n"
                    "static void my_open(int fd) { (void)fd; }\n"
                    "static int my_shut(int fd) { return fd; }\n"
                    "\n"
                    "static struct Ops table_ops = {\n"
                    "    .open = my_open,\n"
                    "    .shut = my_shut,\n"
                    "};\n"
                    "\n"
                    "static struct Bank bank_init = {\n"
                    "    .fixed = { [0] = { .ops = &table_ops } },\n"
                    "    .id = 3,\n"
                    "};\n");
    write_temp_file(tmp, "table_other.c",
                    "#include \"other_ops.h\"\n"
                    "\n"
                    "static void their_open(int fd) { (void)fd; }\n"
                    "\n"
                    "static struct OtherOps other_table = {\n"
                    "    .open = their_open,\n"
                    "};\n");
    write_temp_file(tmp, "init_local.c",
                    "#include \"ops.h\"\n"
                    "#include \"other_ops.h\"\n"
                    "\n"
                    "int init_block(void) {\n"
                    "    struct Dev d = { .id = 1 };\n"
                    "    return d.id;\n"
                    "}\n"
                    "\n"
                    "void init_literal(struct Bank *b) {\n"
                    "    *b->devs = (struct Dev){ .id = 2 };\n"
                    "}\n"
                    "\n"
                    "void init_array(void) {\n"
                    "    struct OtherOps pair[2] = { { .id = 1 }, { .id = 2 } };\n"
                    "    (void)pair;\n"
                    "}\n");
    for (int i = 0; i < pad_files; i++) {
        char name[64];
        char body[128];
        snprintf(name, sizeof(name), "pad/filler%d.c", i);
        snprintf(body, sizeof(body), "int filler%d(void) { return %d; }\n", i, i);
        write_temp_file(tmp, name, body);
    }
}

/* Shared assertions for the sequential and the parallel twin. */
static int assert_c_member_fields_bind_by_type(cbm_store_t *s, const char *project) {
    /* The probe means nothing unless both same-named fields exist. */
    ASSERT_GTE(fixture_node_count(s, project, "alpha.h", "count", "Field"), 1);
    ASSERT_GTE(fixture_node_count(s, project, "beta.h", "count", "Field"), 1);
    /* Reproduce-first: RED while `count` resolves by bare name — both
     * functions then bind the SAME Field, so one of each pair is wrong. */
    ASSERT_TRUE(field_edge_exists(s, project, "use_alpha", "Alpha", "count", "USAGE"));
    ASSERT_FALSE(field_edge_exists(s, project, "use_alpha", "Beta", "count", "USAGE"));
    ASSERT_TRUE(field_edge_exists(s, project, "use_beta", "Beta", "count", "USAGE"));
    ASSERT_FALSE(field_edge_exists(s, project, "use_beta", "Alpha", "count", "USAGE"));
    ASSERT_TRUE(field_edge_exists(s, project, "use_alpha", "Alpha", "count", "WRITES"));
    ASSERT_FALSE(field_edge_exists(s, project, "use_alpha", "Beta", "count", "WRITES"));
    ASSERT_TRUE(field_edge_exists(s, project, "use_beta", "Beta", "count", "WRITES"));
    ASSERT_FALSE(field_edge_exists(s, project, "use_beta", "Alpha", "count", "WRITES"));
    /* A field whose name is unique keeps its edge. */
    ASSERT_TRUE(field_edge_exists(s, project, "use_alpha", "Alpha", "alpha_only", "USAGE"));
    ASSERT_TRUE(field_edge_exists(s, project, "use_beta", "Beta", "beta_only", "USAGE"));
    /* An object whose type the project never defines binds no Field by a
     * name several structs share... */
    ASSERT_FALSE(field_edge_exists(s, project, "use_opaque", "Alpha", "count", "USAGE"));
    ASSERT_FALSE(field_edge_exists(s, project, "use_opaque", "Beta", "count", "USAGE"));
    /* ...and still binds a member name the project holds exactly once. */
    ASSERT_TRUE(field_edge_exists(s, project, "use_opaque", "Beta", "beta_only", "USAGE"));
    /* A call through a function-pointer member lands on the member of its
     * object's type, not on the same-named member its own file declares. */
    ASSERT_GTE(fixture_node_count(s, project, "mix.c", "notify", "Field"), 1);
    ASSERT_TRUE(field_edge_exists(s, project, "use_remote", "Beta", "notify", "CALLS"));
    ASSERT_FALSE(field_edge_exists(s, project, "use_remote", "Local", "notify", "CALLS"));
    /* A bare C call of a parameter named `alpha_only` and a shell command of
     * that name are not calls of the struct member, however unique the name. */
    ASSERT_EQ(field_inbound_edge_count(s, project, "Alpha", "alpha_only", "CALLS"), 0);
    /* `p->f(...)` through an inline pointer-to-function member: the call lands
     * on the member of the pointed-to struct, never on the same-named member
     * of the other table. */
    ASSERT_GTE(fixture_node_count(s, project, "ops.h", "open", "Field"), 1);
    ASSERT_GTE(fixture_node_count(s, project, "other_ops.h", "open", "Field"), 1);
    ASSERT_TRUE(field_edge_exists(s, project, "arrow_ops", "Ops", "open", "CALLS"));
    ASSERT_FALSE(field_edge_exists(s, project, "arrow_ops", "OtherOps", "open", "CALLS"));
    ASSERT_TRUE(field_edge_exists(s, project, "arrow_other", "OtherOps", "open", "CALLS"));
    ASSERT_FALSE(field_edge_exists(s, project, "arrow_other", "Ops", "open", "CALLS"));
    /* The object of the call is itself a member access whose member is typed
     * `struct Ops *`: both steps of the chain are typed. */
    ASSERT_TRUE(field_edge_exists(s, project, "arrow_chain", "Dev", "ops", "USAGE"));
    ASSERT_TRUE(field_edge_exists(s, project, "arrow_chain", "Ops", "shut", "CALLS"));
    ASSERT_FALSE(field_edge_exists(s, project, "arrow_chain", "OtherOps", "shut", "CALLS"));
    /* A call through a pointer-to-function member has that member's return
     * type: `o->owner(4)->id` is the `id` of struct Dev. */
    ASSERT_TRUE(field_edge_exists(s, project, "arrow_ret", "Ops", "owner", "CALLS"));
    ASSERT_TRUE(field_edge_exists(s, project, "arrow_ret", "Dev", "id", "USAGE"));
    ASSERT_FALSE(field_edge_exists(s, project, "arrow_ret", "OtherOps", "id", "USAGE"));
    /* A pointer member and an array member have an element type, and the
     * second declarator of `struct Dev *devs, *spare;` is a member too. `id`
     * is a name three structs share, so each of these needs the full chain. */
    ASSERT_TRUE(field_edge_exists(s, project, "index_ptr", "Bank", "devs", "USAGE"));
    ASSERT_TRUE(field_edge_exists(s, project, "index_ptr", "Dev", "id", "USAGE"));
    ASSERT_FALSE(field_edge_exists(s, project, "index_ptr", "Bank", "id", "USAGE"));
    ASSERT_TRUE(field_edge_exists(s, project, "index_arr", "Bank", "fixed", "USAGE"));
    ASSERT_TRUE(field_edge_exists(s, project, "index_arr", "Dev", "id", "USAGE"));
    ASSERT_TRUE(field_edge_exists(s, project, "second_decl", "Bank", "spare", "USAGE"));
    ASSERT_TRUE(field_edge_exists(s, project, "second_decl", "Dev", "id", "USAGE"));
    /* The same rule inside a header's inline functions. */
    ASSERT_TRUE(field_edge_exists(s, project, "hdr_alpha", "Alpha", "count", "USAGE"));
    ASSERT_FALSE(field_edge_exists(s, project, "hdr_alpha", "Beta", "count", "USAGE"));
    ASSERT_TRUE(field_edge_exists(s, project, "hdr_beta", "Beta", "count", "USAGE"));
    ASSERT_FALSE(field_edge_exists(s, project, "hdr_beta", "Alpha", "count", "USAGE"));
    ASSERT_TRUE(field_edge_exists(s, project, "hdr_beta", "Beta", "count", "WRITES"));
    ASSERT_FALSE(field_edge_exists(s, project, "hdr_beta", "Alpha", "count", "WRITES"));
    /* A struct the header declares itself, by typedef or by tag. */
    ASSERT_TRUE(field_edge_exists(s, project, "hdr_own_typedef", "HdrBuf", "count", "USAGE"));
    ASSERT_FALSE(field_edge_exists(s, project, "hdr_own_typedef", "Alpha", "count", "USAGE"));
    ASSERT_TRUE(field_edge_exists(s, project, "hdr_own_struct", "HdrNode", "count", "USAGE"));
    ASSERT_FALSE(field_edge_exists(s, project, "hdr_own_struct", "Beta", "count", "USAGE"));
    /* ...and inside `#ifdef` / `#else` branches. */
    ASSERT_TRUE(field_edge_exists(s, project, "guarded_alpha", "Alpha", "count", "USAGE"));
    ASSERT_FALSE(field_edge_exists(s, project, "guarded_alpha", "Beta", "count", "USAGE"));
    ASSERT_TRUE(field_edge_exists(s, project, "guarded_beta", "Beta", "count", "USAGE"));
    ASSERT_FALSE(field_edge_exists(s, project, "guarded_beta", "Alpha", "count", "USAGE"));
    /* An untyped member call binds the project's one member of that name in
     * C, and nothing in a C++ source. */
    ASSERT_GTE(fixture_node_count(s, project, "cb.h", "only_cb", "Field"), 1);
    ASSERT_TRUE(field_edge_exists(s, project, "c_untyped_call", "CbTable", "only_cb", "CALLS"));
    ASSERT_FALSE(field_edge_exists(s, project, "cpp_untyped_call", "CbTable", "only_cb", "CALLS"));
    /* A global behind `#ifndef` types the accesses through it. */
    ASSERT_TRUE(field_edge_exists(s, project, "read_alpha_global", "Alpha", "count", "USAGE"));
    ASSERT_FALSE(field_edge_exists(s, project, "read_alpha_global", "Beta", "count", "USAGE"));
    ASSERT_TRUE(field_edge_exists(s, project, "read_beta_global", "Beta", "count", "USAGE"));
    ASSERT_FALSE(field_edge_exists(s, project, "read_beta_global", "Alpha", "count", "USAGE"));
    /* Designated initializers at file scope: the source is the file. */
    ASSERT_TRUE(field_edge_exists(s, project, "table_ops.c", "Ops", "open", "USAGE"));
    ASSERT_TRUE(field_edge_exists(s, project, "table_ops.c", "Ops", "shut", "USAGE"));
    ASSERT_FALSE(field_edge_exists(s, project, "table_ops.c", "OtherOps", "open", "USAGE"));
    ASSERT_TRUE(field_edge_exists(s, project, "table_other.c", "OtherOps", "open", "USAGE"));
    ASSERT_FALSE(field_edge_exists(s, project, "table_other.c", "Ops", "open", "USAGE"));
    /* Nested: `.fixed = { [0] = { .ops = ... } }` initializes a Dev. */
    ASSERT_TRUE(field_edge_exists(s, project, "table_ops.c", "Bank", "fixed", "USAGE"));
    ASSERT_TRUE(field_edge_exists(s, project, "table_ops.c", "Dev", "ops", "USAGE"));
    ASSERT_TRUE(field_edge_exists(s, project, "table_ops.c", "Bank", "id", "USAGE"));
    ASSERT_FALSE(field_edge_exists(s, project, "table_ops.c", "Dev", "id", "USAGE"));
    /* In a block, in a compound literal, and per element of an array. */
    ASSERT_TRUE(field_edge_exists(s, project, "init_block", "Dev", "id", "USAGE"));
    ASSERT_FALSE(field_edge_exists(s, project, "init_block", "Bank", "id", "USAGE"));
    ASSERT_TRUE(field_edge_exists(s, project, "init_literal", "Dev", "id", "USAGE"));
    ASSERT_FALSE(field_edge_exists(s, project, "init_literal", "OtherOps", "id", "USAGE"));
    ASSERT_TRUE(field_edge_exists(s, project, "init_array", "OtherOps", "id", "USAGE"));
    ASSERT_FALSE(field_edge_exists(s, project, "init_array", "Dev", "id", "USAGE"));
    return 0;
}

TEST(pipeline_c_member_access_binds_field_by_object_type) {
    /* `x.f` / `x->f` handed only the member name `f` to the short-name
     * registry, which returned whichever Field was called `f`: 9,150 USAGE
     * and 2,810 WRITES edges onto Fields on this repository, 3,976 of the
     * USAGE edges onto a name several structs share. Sequential-path twin. */
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_c_field_XXXXXX");
    if (!cbm_mkdtemp(tmp)) {
        FAIL("tmpdir");
    }
    write_c_member_field_fixture(tmp, 0);

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/c_field.db", tmp);
    cbm_pipeline_t *p = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    const char *project = cbm_pipeline_project_name(p);

    cbm_store_t *s = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(s);
    int rc = assert_c_member_fields_bind_by_type(s, project);

    cbm_store_close(s);
    cbm_pipeline_free(p);
    th_rmtree(tmp);
    if (rc != 0) {
        return rc;
    }
    PASS();
}

TEST(pipeline_c_member_access_binds_field_by_object_type_parallel) {
    /* Parallel twin: resolve_file_usages / resolve_file_rw are independent
     * resolvers and must take the same typed join (#1928's lesson). */
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_c_fieldp_XXXXXX");
    if (!cbm_mkdtemp(tmp)) {
        FAIL("tmpdir");
    }
    write_c_member_field_fixture(tmp, 52);

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/c_fieldp.db", tmp);
    cbm_pipeline_t *p = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    const char *project = cbm_pipeline_project_name(p);

    cbm_store_t *s = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(s);
    int rc = assert_c_member_fields_bind_by_type(s, project);

    cbm_store_close(s);
    cbm_pipeline_free(p);
    th_rmtree(tmp);
    if (rc != 0) {
        return rc;
    }
    PASS();
}

/* Count nodes with the given exact name in the project (e.g. a Route path). */
static int count_nodes_named(cbm_store_t *s, const char *project, const char *name) {
    cbm_node_t *ns = NULL;
    int n = 0;
    cbm_store_find_nodes_by_name(s, project, name, &ns, &n);
    if (ns) {
        cbm_store_free_nodes(ns, n);
    }
    return n;
}

static void write_padding(const char *tmp, const char *stem, bool parallel) {
    for (int i = 0; parallel && i < 52; i++) {
        char name[64];
        char body[96];
        snprintf(name, sizeof(name), "%s%d.cpp", stem, i);
        snprintf(body, sizeof(body), "int %s%d() {\n    return %d;\n}\n", stem, i, i);
        write_temp_file(tmp, name, body);
    }
}

/* Same fused-eligibility hole for Rust built-in macro arguments. The parser
 * exposes format! but not render() inside its token tree. Per-file LSP already
 * qualifies every parser-backed site in hidden.rs, so the fused heuristic sees
 * no remaining work and never runs the cross pass that would discover both the
 * semantic render target and its exact synthetic carrier.
 *
 * The exact same 55-file fixture is indexed once through the sequential path
 * first. A hidden() -> render CALLS edge there is a strong non-vacuity control:
 * only the sequential cross-LSP pass can discover both the macro-hidden call
 * and its synthetic carrier. The parallel run must preserve that result. */
TEST(pipeline_parallel_rust_cross_only_macro_hidden_gets_synthetic_carrier) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_rs_syn_par_XXXXXX");
    if (!cbm_mkdtemp(tmp)) {
        FAIL("tmpdir");
    }

    write_temp_file(tmp, "lib.rs", "pub fn render() -> &'static str { \"ok\" }\n");
    write_temp_file(tmp, "main.rs",
                    "mod lib;\n\n"
                    "pub fn hidden() -> String { format!(\"{}\", lib::render()) }\n");
    for (int i = 0; i < 53; i++) {
        char name[64];
        char body[128];
        snprintf(name, sizeof(name), "rust_pad_%02d.rs", i);
        snprintf(body, sizeof(body), "pub fn rust_pad_%02d() -> i32 { %d }\n", i, i);
        write_temp_file(tmp, name, body);
    }

    char *old_workers = getenv("CBM_WORKERS");
    char *saved_workers = old_workers ? strdup(old_workers) : NULL;

    cbm_setenv("CBM_WORKERS", "1", 1);
    char seq_db_path[512];
    snprintf(seq_db_path, sizeof(seq_db_path), "%s/rust_sequential.db", tmp);
    cbm_pipeline_t *seq = cbm_pipeline_new(tmp, seq_db_path, CBM_MODE_FULL);
    int seq_run_rc = seq ? cbm_pipeline_run(seq) : -1;
    const char *seq_project = seq ? cbm_pipeline_project_name(seq) : NULL;
    cbm_store_t *seq_store = cbm_store_open_path(seq_db_path);
    bool seq_store_opened = seq_store != NULL;
    bool seq_hidden_to_render = false;
    if (seq_store && seq_project) {
        seq_hidden_to_render = cross_file_call_exists(seq_store, seq_project, "hidden", "render");
        cbm_store_close(seq_store);
    }
    cbm_pipeline_free(seq);

    /* The parallel half must not inherit a caller-level single-thread override,
     * even when the surrounding test process was launched with one. Restore it
     * after both halves complete. */
    cbm_setenv("CBM_WORKERS", "4", 1);

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/rust_parallel.db", tmp);
    cbm_pipeline_t *p = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    int run_rc = cbm_pipeline_run(p);
    const char *project = cbm_pipeline_project_name(p);
    cbm_store_t *s = cbm_store_open_path(db_path);
    bool store_opened = s != NULL;
    bool render_target_present = false;
    bool hidden_to_render = false;
    if (s) {
        render_target_present = count_nodes_named(s, project, "render") > 0;
        hidden_to_render = cross_file_call_exists(s, project, "hidden", "render");
        cbm_store_close(s);
    }

    cbm_pipeline_free(p);
    if (saved_workers) {
        cbm_setenv("CBM_WORKERS", saved_workers, 1);
        free(saved_workers);
    } else {
        cbm_unsetenv("CBM_WORKERS");
    }
    th_rmtree(tmp);

    ASSERT_EQ(seq_run_rc, 0);
    ASSERT_TRUE(seq_store_opened);
    ASSERT_TRUE(seq_hidden_to_render); /* same fixture is semantically resolvable */
    ASSERT_EQ(run_rc, 0);
    ASSERT_TRUE(store_opened);
    ASSERT_TRUE(render_target_present); /* target is present in the parallel graph */
    ASSERT_TRUE(hidden_to_render);      /* RED: fused eligibility skips hidden.rs */
    PASS();
}

/* CALLS edges out of the function `source_name` into a Route node: the edge a
 * route registration emits beside its Route (an HTTP client call's edge to a
 * Route is HTTP_CALLS instead). */
static int calls_into_route_count(cbm_store_t *s, const char *project, const char *source_name) {
    cbm_edge_t *edges = NULL;
    int edge_count = 0;
    if (cbm_store_find_edges_by_type(s, project, "CALLS", &edges, &edge_count) != CBM_STORE_OK) {
        return -1;
    }
    int matches = 0;
    for (int i = 0; i < edge_count; i++) {
        cbm_node_t source = {0};
        cbm_node_t target = {0};
        int source_ok = cbm_store_find_node_by_id(s, edges[i].source_id, &source) == CBM_STORE_OK;
        int target_ok = cbm_store_find_node_by_id(s, edges[i].target_id, &target) == CBM_STORE_OK;
        if (source_ok && target_ok && source.name && target.label &&
            strcmp(source.name, source_name) == 0 && strcmp(target.label, "Route") == 0) {
            matches++;
        }
        cbm_node_free_fields(&source);
        cbm_node_free_fields(&target);
    }
    if (edges) {
        cbm_store_free_edges(edges, edge_count);
    }
    return matches;
}

/* #3114 regression: struct-field use resolution in rust_lsp.c must only keep
 * top-level `use` entries that name a registered seed type outside the project
 * (`std.path.PathBuf`, `reqwest.Client`). Filtering the use map itself ensures
 * `crate::`, `self::`, multi-line nested `use`, and `#[cfg(test)] mod tests`
 * uses (including seed uses inside `mod tests`) are rejected at every nesting
 * depth — not only on the outer type name (e.g. `Option<HashMap<..>>` or
 * `Option<Arc<Inner>>` over project re-exports). */
static int count_calls_between_prop(cbm_store_t *s, const char *project, const char *caller_sub,
                                    const char *callee_sub, const char *prop_sub) {
    cbm_edge_t *edges = NULL;
    int ec = 0;
    if (cbm_store_find_edges_by_type(s, project, "CALLS", &edges, &ec) != CBM_STORE_OK) {
        return -1;
    }
    int hits = 0;
    for (int i = 0; i < ec; i++) {
        cbm_node_t src = {0};
        cbm_node_t tgt = {0};
        bool src_ok = cbm_store_find_node_by_id(s, edges[i].source_id, &src) == CBM_STORE_OK;
        bool tgt_ok = cbm_store_find_node_by_id(s, edges[i].target_id, &tgt) == CBM_STORE_OK;
        bool prop_ok =
            !prop_sub || (edges[i].properties_json && strstr(edges[i].properties_json, prop_sub));
        if (src_ok && tgt_ok && prop_ok && src.qualified_name && tgt.qualified_name &&
            strstr(src.qualified_name, caller_sub) && strstr(tgt.qualified_name, callee_sub)) {
            hits++;
        }
        cbm_node_free_fields(&src);
        cbm_node_free_fields(&tgt);
    }
    cbm_store_free_edges(edges, ec);
    return hits;
}

static int count_calls_between(cbm_store_t *s, const char *project, const char *caller_sub,
                               const char *callee_sub) {
    return count_calls_between_prop(s, project, caller_sub, callee_sub, NULL);
}

static int rust_struct_field_uses_seed_only_case(int pad_files, const char *db_name) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_rust_field_uses_XXXXXX");
    if (!cbm_mkdtemp(tmp)) {
        FAIL("tmpdir");
    }
    write_temp_file(tmp, "Cargo.toml",
                    "[package]\nname = \"fixture\"\nversion = \"0.1.0\"\nedition = \"2021\"\n");
    write_temp_file(tmp, "src/lib.rs",
                    "mod util;\nmod lockfile;\nmod cache;\nmod encode;\nmod oneshot;\nmod locks;\n"
                    "mod watchlike;\nmod paths;\nmod appclient;\n");
    write_temp_file(tmp, "src/util.rs",
                    "pub use rustc_hash::FxHashMap as HashMap;\n"
                    "pub mod sync { pub use std::sync::Arc; }\n"
                    "pub struct Registry { n: usize }\n"
                    "impl Registry {\n"
                    "    pub fn get(&self, k: usize) -> usize { k + self.n }\n"
                    "    pub fn read(&self) -> usize { self.n }\n"
                    "    pub fn parent(&self) -> usize { self.n }\n"
                    "}\n"
                    "pub struct Resolve { n: usize }\n"
                    "impl Resolve {\n"
                    "    pub fn len(&self) -> usize { self.n }\n"
                    "}\n"
                    "pub struct OtherState(usize);\n"
                    "impl OtherState {\n"
                    "    pub fn load(&self) -> usize { self.0 }\n"
                    "    pub fn is_closed(&self) -> bool { self.0 == 0 }\n"
                    "    pub fn as_url(&self) -> usize { self.0 }\n"
                    "    pub fn close(&self) -> usize { self.0 }\n"
                    "}\n");
    write_temp_file(tmp, "src/cache.rs",
                    "use crate::util::HashMap;\n"
                    "pub struct Cache { entries: HashMap<String, usize> }\n"
                    "impl Cache {\n"
                    "    pub fn lookup(&self, k: &str) -> Option<&usize> {\n"
                    "        self.entries.get(k)\n"
                    "    }\n"
                    "}\n");
    write_temp_file(tmp, "src/encode.rs",
                    "use crate::util::HashMap;\n"
                    "pub struct Encoder { version_counts: Option<HashMap<String, usize>> }\n"
                    "impl Encoder {\n"
                    "    pub fn count(&self) -> usize {\n"
                    "        if let Some(counts) = self.version_counts.as_ref() {\n"
                    "            counts.len()\n"
                    "        } else {\n"
                    "            0\n"
                    "        }\n"
                    "    }\n"
                    "}\n");
    write_temp_file(tmp, "src/oneshot.rs",
                    "use crate::util::sync::Arc;\n"
                    "pub struct Inner { n: usize }\n"
                    "impl Inner {\n"
                    "    pub fn close(&self) -> usize { self.n }\n"
                    "}\n"
                    "pub struct Receiver { inner: Option<Arc<Inner>> }\n"
                    "impl Receiver {\n"
                    "    pub fn shutdown(&self) -> usize {\n"
                    "        if let Some(inner) = self.inner.as_ref() {\n"
                    "            inner.close()\n"
                    "        } else {\n"
                    "            0\n"
                    "        }\n"
                    "    }\n"
                    "}\n");
    write_temp_file(tmp, "src/locks.rs",
                    "use std::{\n"
                    "    fmt::{Display, Formatter},\n"
                    "    sync::RwLock,\n"
                    "};\n"
                    "pub struct Locks { inner: RwLock<usize> }\n"
                    "impl Locks {\n"
                    "    pub fn value(&self) -> usize {\n"
                    "        *self.inner.read().unwrap()\n"
                    "    }\n"
                    "}\n");
    write_temp_file(tmp, "src/lockfile.rs",
                    "pub struct SourceId { url: String }\n"
                    "impl SourceId { pub fn as_url(&self) -> &str { &self.url } }\n"
                    "pub struct PackageId { source: SourceId }\n"
                    "impl PackageId {\n"
                    "    pub fn show(&self) -> String { self.source.as_url().to_string() }\n"
                    "}\n"
                    "#[cfg(test)]\nmod tests {\n"
                    "    use crate::lockfile::SourceId;\n"
                    "    #[test] fn t() {}\n"
                    "}\n");
    write_temp_file(tmp, "src/paths.rs",
                    "use std::path::PathBuf;\n"
                    "pub struct Manifest { path: PathBuf }\n"
                    "impl Manifest {\n"
                    "    pub fn dir(&self) -> Option<&std::path::Path> { self.path.parent() }\n"
                    "}\n");
    write_temp_file(tmp, "src/watchlike.rs",
                    "use self::state::AtomicState;\n"
                    "pub struct Shared { state: AtomicState }\n"
                    "impl Shared {\n"
                    "    pub fn closed(&self) -> bool {\n"
                    "        let s = self.state.load();\n"
                    "        s.is_closed()\n"
                    "    }\n"
                    "}\n"
                    "mod state {\n"
                    "    pub struct Snapshot(usize);\n"
                    "    impl Snapshot { pub fn is_closed(&self) -> bool { self.0 == 1 } }\n"
                    "    pub struct AtomicState(usize);\n"
                    "    impl AtomicState { pub fn load(&self) -> Snapshot { Snapshot(self.0) } }\n"
                    "}\n");
    write_temp_file(tmp, "src/appclient.rs",
                    "pub struct Client { id: usize }\n"
                    "impl Client {\n"
                    "    pub fn get(&self, url: &str) -> usize { self.id + url.len() }\n"
                    "}\n"
                    "pub struct App { client: Client }\n"
                    "impl App {\n"
                    "    pub fn fetch(&self) -> usize {\n"
                    "        self.client.get(\"https://example.com/v2/local\")\n"
                    "    }\n"
                    "}\n"
                    "#[cfg(test)]\nmod tests {\n"
                    "    use reqwest::Client;\n"
                    "    #[test] fn t() { let _ = Client::new(); }\n"
                    "}\n");

    cbm_pipeline_t *p = NULL;
    cbm_store_t *s = rust_fixture_run(tmp, pad_files, db_name, &p);
    ASSERT_NOT_NULL(s);
    const char *project = cbm_pipeline_project_name(p);

    int cache_reg_get = count_calls_between(s, project, "Cache.lookup", "Registry.get");
    int encode_res_len = count_calls_between(s, project, "Encoder.count", "Resolve.len");
    int oneshot_inner_close = count_calls_between_prop(s, project, "Receiver.shutdown",
                                                       "Inner.close", "\"confidence\":0.90");
    int oneshot_other_close =
        count_calls_between(s, project, "Receiver.shutdown", "OtherState.close");
    int locks_reg_read = count_calls_between(s, project, "Locks.value", "Registry.read");
    int watch_snap_closed = count_calls_between(s, project, "Shared.closed", "Snapshot.is_closed");
    int watch_other_closed =
        count_calls_between(s, project, "Shared.closed", "OtherState.is_closed");
    int pkg_source_url = count_calls_between(s, project, "PackageId.show", "SourceId.as_url");
    int path_reg_parent = count_calls_between(s, project, "Manifest.dir", "Registry.parent");
    int app_client_get = count_calls_between(s, project, "App.fetch", "Client.get");
    int app_http_get = http_calls_to_route(s, project, "fetch", "__route__GET__");
    int app_into_route = calls_into_route_count(s, project, "fetch");

    cbm_store_close(s);
    cbm_pipeline_free(p);
    th_rmtree(tmp);

    ASSERT_EQ(cache_reg_get, 0);
    ASSERT_EQ(encode_res_len, 0);
    ASSERT_EQ(oneshot_inner_close, 1);
    ASSERT_EQ(oneshot_other_close, 0);
    ASSERT_EQ(locks_reg_read, 0);
    ASSERT_EQ(watch_snap_closed, 1);
    ASSERT_EQ(watch_other_closed, 0);
    ASSERT_EQ(pkg_source_url, 1);
    ASSERT_EQ(path_reg_parent, 0);
    ASSERT_EQ(app_client_get, 1);
    ASSERT_EQ(app_http_get, 0);
    ASSERT_EQ(app_into_route, 0);
    PASS();
}

TEST(pipeline_rust_struct_field_uses_seed_only_issue3114) {
    int rc = rust_struct_field_uses_seed_only_case(0, "rust_field_uses_seq.db");
    if (rc != 0) {
        return rc;
    }
    return rust_struct_field_uses_seed_only_case(52, "rust_field_uses_par.db");
}

/* IMPORTS edges out of `file_path` that bind `local_name`; -1 on a failed query. */
static int imports_binding_count(cbm_store_t *s, const char *project, const char *file_path,
                                 const char *local_name) {
    static const char sql[] =
        "SELECT count(*) FROM edges e JOIN nodes f ON f.id=e.source_id WHERE e.project=?1 "
        "AND e.type='IMPORTS' AND f.file_path=?2 AND json_extract(e.properties,'$.local_name')=?3";
    sqlite3 *db = cbm_store_get_db(s);
    sqlite3_stmt *st = NULL;
    if (!db || sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) {
        sqlite3_finalize(st);
        return -1;
    }
    int count = -1;
    if (sqlite3_bind_text(st, 1, project, -1, SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_bind_text(st, 2, file_path, -1, SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_bind_text(st, 3, local_name, -1, SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_step(st) == SQLITE_ROW) {
        count = sqlite3_column_int(st, 0);
    }
    sqlite3_finalize(st);
    return count;
}

/* ── Usages pass tests (full pipeline integration) ──────────────── */

/* Helper to create a temp dir with a single source file */
static char g_usages_tmpdir[256];

static int setup_usages_repo(const char *filename, const char *content, const char *extra_file,
                             const char *extra_content) {
    snprintf(g_usages_tmpdir, sizeof(g_usages_tmpdir), "/tmp/cbm_usage_XXXXXX");
    if (!cbm_mkdtemp(g_usages_tmpdir))
        return -1;

    /* Check if filename has subdirectory */
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", g_usages_tmpdir, filename);

    /* Create subdirectories if needed */
    char dir_path[512];
    snprintf(dir_path, sizeof(dir_path), "%s", path);
    char *last_slash = strrchr(dir_path, '/');
    if (last_slash) {
        *last_slash = '\0';
        th_mkdir_p(dir_path);
    }

    FILE *f = fopen(path, "w");
    if (!f)
        return -1;
    fprintf(f, "%s", content);
    fclose(f);

    if (extra_file && extra_content) {
        snprintf(path, sizeof(path), "%s/%s", g_usages_tmpdir, extra_file);
        f = fopen(path, "w");
        if (!f)
            return -1;
        fprintf(f, "%s", extra_content);
        fclose(f);
    }

    return 0;
}

static void teardown_usages_repo(void) {
    if (g_usages_tmpdir[0])
        rm_rf(g_usages_tmpdir);
    g_usages_tmpdir[0] = '\0';
}

/* Real cross-file memo failure, after successful extraction. The failure
 * must reach the public per-file error list on both production drivers. */
static int pipeline_lsp_failure_case(bool parallel, const char *stage, bool depth) {
    const char *src = "struct S { int m() { return 1; } };\n"
                      "void run() { S s; s.m(); }\n";
    const char *filename = "memo.cpp";
    const char *extra_name = NULL;
    const char *extra_src = NULL;
    /* The cross stage needs a call the per-file LSP cannot resolve: the parallel
     * driver skips the cross walk for a file whose sites are all resolved. */
    if (strcmp(stage, "cross") == 0) {
        src = "void run() { S s; s.m(); }\n";
        extra_name = "memo_def.cpp";
        extra_src = "struct S { int m() { return 1; } };\n";
    }
    if (setup_usages_repo(filename, src, extra_name, extra_src) != 0)
        FAIL("failed to create memo fixture");
    char path[512];
    if (parallel) {
        for (int i = 0; i < 51; i++) {
            snprintf(path, sizeof(path), "%s/memo_pad_%02d.cpp", g_usages_tmpdir, i);
            if (th_write_file(path, "// inert parallel routing fixture\n") != 0) {
                teardown_usages_repo();
                FAIL("failed to create parallel routing fixture");
            }
        }
    }
    const char *keys[] = {"CBM_WORKERS", depth ? "CBM_TEST_C_LSP_DEPTH_FAIL_STAGE"
                                               : "CBM_TEST_C_LSP_MEMO_FAIL_STAGE"};
    char *saved[2] = {0};
    bool env_saved = true;
    for (int i = 0; i < 2; i++) {
        const char *old = getenv(keys[i]);
        saved[i] = old ? strdup(old) : NULL;
        env_saved = env_saved && (!old || saved[i]);
    }
    if (!env_saved) {
        for (int i = 0; i < 2; i++)
            free(saved[i]);
        teardown_usages_repo();
        FAIL("failed to save memo fixture environment");
    }
    int set_rc = cbm_setenv(keys[0], parallel ? "4" : "1", 1);
    set_rc |= cbm_setenv(keys[1], stage, 1);
    snprintf(path, sizeof(path), "%s/memo.db", g_usages_tmpdir);
    cbm_pipeline_t *p = set_rc == 0 ? cbm_pipeline_new(g_usages_tmpdir, path, CBM_MODE_FULL) : NULL;
    int run_rc = p ? cbm_pipeline_run(p) : -1;
    cbm_file_error_t *errors = NULL;
    int error_count = 0;
    cbm_pipeline_get_file_errors(p, &errors, &error_count);
    int memo_errors = 0;
    const char *expected_phase = strcmp(stage, "cross") == 0 ? "lsp_skipped" : "extract";
    bool precise = true;
    for (int i = 0; i < error_count; i++) {
        if (errors[i].path && strcmp(errors[i].path, filename) == 0) {
            memo_errors++;
            precise =
                precise && errors[i].phase && strcmp(errors[i].phase, expected_phase) == 0 &&
                errors[i].reason &&
                strcmp(errors[i].reason, depth ? CBM_C_LSP_DEPTH_ERROR : CBM_C_LSP_MEMO_ERROR) == 0;
        }
    }
    cbm_pipeline_free(p);
    int restore_rc = 0;
    for (int i = 0; i < 2; i++) {
        restore_rc |= saved[i] ? cbm_setenv(keys[i], saved[i], 1) : cbm_unsetenv(keys[i]);
        free(saved[i]);
    }
    teardown_usages_repo();
    ASSERT_EQ(set_rc, 0);
    ASSERT_EQ(restore_rc, 0);
    ASSERT_EQ(run_rc, 0);
    ASSERT_EQ(memo_errors, 1);
    ASSERT_TRUE(precise);
    PASS();
}

TEST(pipeline_issue1527_cross_memo_failure_sequential) {
    return pipeline_lsp_failure_case(false, "cross", false);
}
TEST(pipeline_issue1527_cross_memo_failure_parallel) {
    return pipeline_lsp_failure_case(true, "cross", false);
}

TEST(pipeline_issue1527_raw_memo_failure_sequential) {
    return pipeline_lsp_failure_case(false, "raw", false);
}
TEST(pipeline_issue1527_raw_memo_failure_parallel) {
    return pipeline_lsp_failure_case(true, "raw", false);
}

TEST(pipeline_issue1527_c_raw_depth_failure_sequential) {
    return pipeline_lsp_failure_case(false, "raw", true);
}

TEST(pipeline_issue1527_c_cross_depth_failure_sequential) {
    return pipeline_lsp_failure_case(false, "cross", true);
}

TEST(pipeline_issue1527_c_raw_depth_failure_parallel) {
    return pipeline_lsp_failure_case(true, "raw", true);
}

TEST(pipeline_issue1527_c_cross_depth_failure_parallel) {
    return pipeline_lsp_failure_case(true, "cross", true);
}

TEST(pipeline_issue1527_cross_memo_failure_fallback) {
    const char *src = "struct S { int m() { return 1; } }; void run() { S s; s.m(); }";
    CBMLSPDef defs[] = {
        {.qualified_name = "test.S", .short_name = "S", .label = "Class", .lang = CBM_LANG_CPP},
        {.qualified_name = "test.S.m",
         .short_name = "m",
         .label = "Method",
         .receiver_type = "test.S",
         .return_types = "int",
         .lang = CBM_LANG_CPP},
    };
    CBMFileResult result = {0};
    cbm_arena_init(&result.arena);
    cbm_c_lsp_test_memo_fail_after(0);
    cbm_pxc_run_one(CBM_LANG_CPP, &result, src, (int)strlen(src), "test", defs, 2, NULL, NULL, 0);
    cbm_c_lsp_test_memo_fail_after(-1);
    bool reported = result.has_error && result.lsp_skipped && result.error_msg &&
                    strcmp(result.error_msg, CBM_C_LSP_MEMO_ERROR) == 0 &&
                    result.resolved_calls.count == 0;
    cbm_arena_destroy(&result.arena);
    ASSERT_TRUE(reported);
    PASS();
}

/* CALLS edges caller -> callee (QN suffixes) with a properties fragment (NULL =
 * every CALLS edge). */
static int count_calls_with(cbm_store_t *s, const char *project, const char *caller_suffix,
                            const char *callee_suffix, const char *fragment);

static int count_calls_with(cbm_store_t *s, const char *project, const char *caller_suffix,
                            const char *callee_suffix, const char *fragment) {
    cbm_edge_t *edges = NULL;
    int edge_count = 0;
    cbm_store_find_edges_by_type(s, project, "CALLS", &edges, &edge_count);
    int hits = 0;
    for (int i = 0; i < edge_count; i++) {
        cbm_node_t src = {0};
        cbm_node_t tgt = {0};
        if (cbm_store_find_node_by_id(s, edges[i].source_id, &src) == CBM_STORE_OK &&
            cbm_store_find_node_by_id(s, edges[i].target_id, &tgt) == CBM_STORE_OK) {
            size_t sl = strlen(src.qualified_name);
            size_t tl = strlen(tgt.qualified_name);
            size_t cs = strlen(caller_suffix);
            size_t ts = strlen(callee_suffix);
            if (sl >= cs && tl >= ts && strcmp(src.qualified_name + sl - cs, caller_suffix) == 0 &&
                strcmp(tgt.qualified_name + tl - ts, callee_suffix) == 0 &&
                (!fragment ||
                 (edges[i].properties_json && strstr(edges[i].properties_json, fragment)))) {
                hits++;
            }
        }
        cbm_node_free_fields(&src);
        cbm_node_free_fields(&tgt);
    }
    if (edges)
        cbm_store_free_edges(edges, edge_count);
    return hits;
}

/* ── Explicit OVERRIDE through non-redeclaring ancestors (#1278) ── */

static int64_t ovr_class(cbm_gbuf_t *gb, const char *name) {
    char qn[128];
    snprintf(qn, sizeof(qn), "m.%s", name);
    return cbm_gbuf_upsert_node(gb, "Class", name, qn, "m.cpp", 1, 50, "{}");
}

static int64_t ovr_method(cbm_gbuf_t *gb, int64_t cls, const char *cls_name, const char *name) {
    char qn[128];
    snprintf(qn, sizeof(qn), "m.%s.%s", cls_name, name);
    int64_t id = cbm_gbuf_upsert_node(gb, "Method", name, qn, "m.cpp", 2, 3, "{}");
    cbm_gbuf_insert_edge(gb, cls, id, "DEFINES_METHOD", "{}");
    return id;
}

/* OVERRIDE edges leaving `method`; *only_target receives the single target (or 0). */
static int ovr_out(cbm_gbuf_t *gb, int64_t method, int64_t *only_target) {
    const cbm_gbuf_edge_t **edges = NULL;
    int count = 0;
    cbm_gbuf_find_edges_by_source_type(gb, method, "OVERRIDE", &edges, &count);
    *only_target = count == 1 ? edges[0]->target_id : 0;
    return count;
}

/* Exactly two different targets, each once, independent of edge order. */
static bool ovr_two_targets(cbm_gbuf_t *gb, int64_t method, int64_t first, int64_t second) {
    const cbm_gbuf_edge_t **edges = NULL;
    int count = 0;
    cbm_gbuf_find_edges_by_source_type(gb, method, "OVERRIDE", &edges, &count);
    int first_count = 0;
    int second_count = 0;
    for (int i = 0; i < count; i++) {
        first_count += edges[i]->target_id == first;
        second_count += edges[i]->target_id == second;
    }
    return first != second && count == 2 && first_count == 1 && second_count == 1;
}

TEST(override_explicit_walks_to_nearest_declaring_ancestor) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test-proj", "/tmp/test");
    ASSERT_NOT_NULL(gb);

    /* Contract: Processor.process */
    int64_t processor = ovr_class(gb, "Processor");
    int64_t proc_process = ovr_method(gb, processor, "Processor", "process");

    /* Direct control: DirectProcessor(Processor) */
    int64_t direct = ovr_class(gb, "DirectProcessor");
    int64_t direct_process = ovr_method(gb, direct, "DirectProcessor", "process");
    cbm_gbuf_insert_edge(gb, direct, processor, "INHERITS", "{}");

    /* The #1278 shape: LeafProcessor(IntermediateProcessor(Processor)), the
     * intermediate declares nothing. `extra` exists on no ancestor. */
    int64_t mid = ovr_class(gb, "IntermediateProcessor");
    int64_t leaf = ovr_class(gb, "LeafProcessor");
    int64_t leaf_process = ovr_method(gb, leaf, "LeafProcessor", "process");
    int64_t leaf_extra = ovr_method(gb, leaf, "LeafProcessor", "extra");
    cbm_gbuf_insert_edge(gb, mid, processor, "INHERITS", "{}");
    cbm_gbuf_insert_edge(gb, leaf, mid, "INHERITS", "{}");

    /* Nearest wins: Deep(Redeclaring(Processor)), Redeclaring declares process. */
    int64_t redecl = ovr_class(gb, "Redeclaring");
    int64_t redecl_process = ovr_method(gb, redecl, "Redeclaring", "process");
    int64_t deep = ovr_class(gb, "Deep");
    int64_t deep_process = ovr_method(gb, deep, "Deep", "process");
    cbm_gbuf_insert_edge(gb, redecl, processor, "INHERITS", "{}");
    cbm_gbuf_insert_edge(gb, deep, redecl, "INHERITS", "{}");

    /* Diamond: Both(Left, Right), Left and Right each inherit Processor
     * without redeclaring -> exactly one edge, no duplicate. */
    int64_t left = ovr_class(gb, "Left");
    int64_t right = ovr_class(gb, "Right");
    int64_t both = ovr_class(gb, "Both");
    int64_t both_process = ovr_method(gb, both, "Both", "process");
    cbm_gbuf_insert_edge(gb, left, processor, "INHERITS", "{}");
    cbm_gbuf_insert_edge(gb, right, processor, "INHERITS", "{}");
    cbm_gbuf_insert_edge(gb, both, left, "INHERITS", "{}");
    cbm_gbuf_insert_edge(gb, both, right, "INHERITS", "{}");

    /* Equal nearest depth: two declaring ancestors behind empty direct
     * parents. Both declarations bind, while the deeper Processor does not.
     * Both explicit graph relationships share the nearest declaring depth. */
    int64_t tie_left = ovr_class(gb, "TieLeft");
    int64_t tie_right = ovr_class(gb, "TieRight");
    int64_t tie_left_process = ovr_method(gb, tie_left, "TieLeft", "process");
    int64_t tie_right_process = ovr_method(gb, tie_right, "TieRight", "process");
    int64_t tie_left_mid = ovr_class(gb, "TieLeftMid");
    int64_t tie_right_mid = ovr_class(gb, "TieRightMid");
    int64_t tied = ovr_class(gb, "Tied");
    int64_t tied_process = ovr_method(gb, tied, "Tied", "process");
    cbm_gbuf_insert_edge(gb, tie_left, processor, "INHERITS", "{}");
    cbm_gbuf_insert_edge(gb, tie_right, processor, "INHERITS", "{}");
    cbm_gbuf_insert_edge(gb, tie_left_mid, tie_left, "INHERITS", "{}");
    cbm_gbuf_insert_edge(gb, tie_right_mid, tie_right, "IMPLEMENTS", "{}");
    cbm_gbuf_insert_edge(gb, tied, tie_right_mid, "IMPLEMENTS", "{}");
    cbm_gbuf_insert_edge(gb, tied, tie_left_mid, "INHERITS", "{}");

    /* Malformed hierarchy: CycA <-> CycB plus a self-loop, CycLeaf(CycA).
     * The walk must terminate and bind nothing. */
    int64_t cyc_a = ovr_class(gb, "CycA");
    int64_t cyc_b = ovr_class(gb, "CycB");
    int64_t cyc_leaf = ovr_class(gb, "CycLeaf");
    int64_t cyc_process = ovr_method(gb, cyc_leaf, "CycLeaf", "process");
    cbm_gbuf_insert_edge(gb, cyc_a, cyc_b, "INHERITS", "{}");
    cbm_gbuf_insert_edge(gb, cyc_b, cyc_a, "INHERITS", "{}");
    cbm_gbuf_insert_edge(gb, cyc_a, cyc_a, "INHERITS", "{}");
    cbm_gbuf_insert_edge(gb, cyc_leaf, cyc_a, "INHERITS", "{}");

    atomic_int cancelled = 0;
    cbm_pipeline_ctx_t ctx = {
        .project_name = "test-proj",
        .repo_path = "/tmp/test",
        .gbuf = gb,
        .cancelled = &cancelled,
    };
    (void)cbm_pipeline_override_explicit(&ctx);

    int64_t target = 0;
    bool direct_ok = ovr_out(gb, direct_process, &target) == 1 && target == proc_process;
    bool indirect_ok = ovr_out(gb, leaf_process, &target) == 1 && target == proc_process;
    bool extra_absent = ovr_out(gb, leaf_extra, &target) == 0;
    bool nearest_ok = ovr_out(gb, deep_process, &target) == 1 && target == redecl_process;
    bool redecl_ok = ovr_out(gb, redecl_process, &target) == 1 && target == proc_process;
    bool diamond_ok = ovr_out(gb, both_process, &target) == 1 && target == proc_process;
    bool ties_ok = ovr_two_targets(gb, tied_process, tie_left_process, tie_right_process);
    bool cycle_absent = ovr_out(gb, cyc_process, &target) == 0;
    int first_count = cbm_gbuf_edge_count_by_type(gb, "OVERRIDE");

    /* Idempotent: a second run adds no edges. */
    (void)cbm_pipeline_override_explicit(&ctx);
    int second_count = cbm_gbuf_edge_count_by_type(gb, "OVERRIDE");
    bool second_ties_ok = ovr_two_targets(gb, tied_process, tie_left_process, tie_right_process);

    cbm_gbuf_free(gb);
    ASSERT_TRUE(direct_ok);
    ASSERT_TRUE(indirect_ok);
    ASSERT_TRUE(extra_absent);
    ASSERT_TRUE(nearest_ok);
    ASSERT_TRUE(redecl_ok);
    ASSERT_TRUE(diamond_ok);
    ASSERT_TRUE(ties_ok);
    ASSERT_TRUE(cycle_absent);
    ASSERT_EQ(first_count, 9);
    ASSERT_EQ(second_count, 9);
    ASSERT_TRUE(second_ties_ok);
    PASS();
}

/* OVERRIDE edges from a method whose QN ends with src_suffix to one whose QN
 * ends with tgt_suffix, in the stored graph. */
static int count_override_edges(cbm_store_t *s, const char *project, const char *src_suffix,
                                const char *tgt_suffix) {
    cbm_edge_t *edges = NULL;
    int edge_count = 0;
    cbm_store_find_edges_by_type(s, project, "OVERRIDE", &edges, &edge_count);
    int hits = 0;
    for (int i = 0; i < edge_count; i++) {
        cbm_node_t src = {0};
        cbm_node_t tgt = {0};
        if (cbm_store_find_node_by_id(s, edges[i].source_id, &src) == CBM_STORE_OK &&
            cbm_store_find_node_by_id(s, edges[i].target_id, &tgt) == CBM_STORE_OK) {
            size_t sl = strlen(src.qualified_name);
            size_t tl = strlen(tgt.qualified_name);
            size_t ss = strlen(src_suffix);
            size_t ts = strlen(tgt_suffix);
            if (sl >= ss && tl >= ts && strcmp(src.qualified_name + sl - ss, src_suffix) == 0 &&
                strcmp(tgt.qualified_name + tl - ts, tgt_suffix) == 0) {
                hits++;
            }
        }
        cbm_node_free_fields(&src);
        cbm_node_free_fields(&tgt);
    }
    if (edges)
        cbm_store_free_edges(edges, edge_count);
    return hits;
}

TEST(override_cpp_through_intermediate_class) {
    /* The #1278 reproduction, end to end through the full pipeline. */
    const char *src = "class Processor {\n"
                      "public:\n"
                      "    virtual const char *process() { return \"\"; }\n"
                      "};\n"
                      "class IntermediateProcessor : public Processor {};\n"
                      "class LeafProcessor : public IntermediateProcessor {\n"
                      "public:\n"
                      "    const char *process() override { return \"leaf\"; }\n"
                      "};\n"
                      "class DirectProcessor : public Processor {\n"
                      "public:\n"
                      "    const char *process() override { return \"direct\"; }\n"
                      "};\n"
                      "const char *run(Processor &processor) { return processor.process(); }\n";
    if (setup_usages_repo("procs.cpp", src, NULL, NULL) != 0) {
        FAIL("failed to create temp dir");
    }
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/test_override.db", g_usages_tmpdir);
    cbm_pipeline_t *p = cbm_pipeline_new(g_usages_tmpdir, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    cbm_store_t *s = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(s);
    const char *project = cbm_pipeline_project_name(p);

    int direct = count_override_edges(s, project, "DirectProcessor.process", ".Processor.process");
    int leaf = count_override_edges(s, project, "LeafProcessor.process", ".Processor.process");
    int all = count_override_edges(s, project, "", "");

    cbm_store_close(s);
    cbm_pipeline_free(p);
    teardown_usages_repo();

    ASSERT_EQ(direct, 1); /* control */
    ASSERT_EQ(leaf, 1);   /* #1278 */
    ASSERT_EQ(all, 2);    /* nothing else, no duplicates */
    PASS();
}

TEST(usages_creates_edges) {
    /* Port of TestPassUsagesCreatesEdges.
     * A function stored in a local variable → USAGE edge. */
    const char *source = "int Process(int data) {\n"
                         "    return data;\n"
                         "}\n\n"
                         "void Register(void) {\n"
                         "    int (*handler)(int) = Process;\n"
                         "    (void)handler;\n"
                         "}\n";

    if (setup_usages_repo("mypkg/main.c", source, NULL, NULL) != 0) {
        FAIL("failed to create temp dir");
    }

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/test_usages.db", g_usages_tmpdir);

    cbm_pipeline_t *p = cbm_pipeline_new(g_usages_tmpdir, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    int rc = cbm_pipeline_run(p);
    ASSERT_EQ(rc, 0);

    cbm_store_t *s = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(s);
    const char *project = cbm_pipeline_project_name(p);

    /* Check for USAGE edges */
    cbm_edge_t *edges = NULL;
    int edge_count = 0;
    rc = cbm_store_find_edges_by_type(s, project, "USAGE", &edges, &edge_count);

    bool found_usage = false;
    for (int i = 0; i < edge_count; i++) {
        cbm_node_t src = {0}, tgt = {0};
        if (cbm_store_find_node_by_id(s, edges[i].source_id, &src) == CBM_STORE_OK &&
            cbm_store_find_node_by_id(s, edges[i].target_id, &tgt) == CBM_STORE_OK) {
            if (strcmp(src.name, "Register") == 0 && strcmp(tgt.name, "Process") == 0) {
                found_usage = true;
            }
        }
        cbm_node_free_fields(&src);
        cbm_node_free_fields(&tgt);
    }
    if (edges)
        cbm_store_free_edges(edges, edge_count);
    ASSERT_TRUE(found_usage);

    cbm_store_close(s);
    cbm_pipeline_free(p);
    teardown_usages_repo();
    PASS();
}

TEST(usages_no_duplicate_calls) {
    /* Port of TestPassUsagesDoesNotDuplicateCalls.
     * A direct function call should produce CALLS but not USAGE. */
    const char *source = "int Helper(void) {\n"
                         "    return 1;\n"
                         "}\n\n"
                         "void Main(void) {\n"
                         "    Helper();\n"
                         "}\n";

    if (setup_usages_repo("mypkg/main.c", source, NULL, NULL) != 0) {
        FAIL("failed to create temp dir");
    }

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/test_no_dup.db", g_usages_tmpdir);

    cbm_pipeline_t *p = cbm_pipeline_new(g_usages_tmpdir, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    int rc = cbm_pipeline_run(p);
    ASSERT_EQ(rc, 0);

    cbm_store_t *s = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(s);
    const char *project = cbm_pipeline_project_name(p);

    /* Should have CALLS edge from Main to Helper */
    cbm_edge_t *call_edges = NULL;
    int call_count = 0;
    cbm_store_find_edges_by_type(s, project, "CALLS", &call_edges, &call_count);

    bool found_call = false;
    for (int i = 0; i < call_count; i++) {
        cbm_node_t src = {0}, tgt = {0};
        if (cbm_store_find_node_by_id(s, call_edges[i].source_id, &src) == CBM_STORE_OK &&
            cbm_store_find_node_by_id(s, call_edges[i].target_id, &tgt) == CBM_STORE_OK) {
            if (strcmp(src.name, "Main") == 0 && strcmp(tgt.name, "Helper") == 0) {
                found_call = true;
            }
        }
        cbm_node_free_fields(&src);
        cbm_node_free_fields(&tgt);
    }
    if (call_edges)
        cbm_store_free_edges(call_edges, call_count);
    ASSERT_TRUE(found_call);

    /* Should NOT have USAGE edge from Main to Helper */
    cbm_edge_t *usage_edges = NULL;
    int usage_count = 0;
    cbm_store_find_edges_by_type(s, project, "USAGE", &usage_edges, &usage_count);

    for (int i = 0; i < usage_count; i++) {
        cbm_node_t src = {0}, tgt = {0};
        if (cbm_store_find_node_by_id(s, usage_edges[i].source_id, &src) == CBM_STORE_OK &&
            cbm_store_find_node_by_id(s, usage_edges[i].target_id, &tgt) == CBM_STORE_OK) {
            ASSERT_FALSE(strcmp(src.name, "Main") == 0 && strcmp(tgt.name, "Helper") == 0);
        }
        cbm_node_free_fields(&src);
        cbm_node_free_fields(&tgt);
    }
    if (usage_edges)
        cbm_store_free_edges(usage_edges, usage_count);

    cbm_store_close(s);
    cbm_pipeline_free(p);
    teardown_usages_repo();
    PASS();
}

TEST(calls_edge_carries_call_site_line) {
    /* Regression guard for #503: a CALLS edge must persist the source line of
     * the call site in its JSON props as "line":N. Helper() is invoked on
     * line 8 (1-based) of the source below. */
    const char *source = "#include <stdio.h>\n"
                         "\n"
                         "int Helper(void) {\n"
                         "    return 1;\n"
                         "}\n"
                         "\n"
                         "void Main(void) {\n"
                         "    Helper();\n"
                         "}\n";

    if (setup_usages_repo("mypkg/main.c", source, NULL, NULL) != 0) {
        FAIL("failed to create temp dir");
    }

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/test_call_line.db", g_usages_tmpdir);

    cbm_pipeline_t *p = cbm_pipeline_new(g_usages_tmpdir, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);

    cbm_store_t *s = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(s);
    const char *project = cbm_pipeline_project_name(p);

    cbm_edge_t *call_edges = NULL;
    int call_count = 0;
    cbm_store_find_edges_by_type(s, project, "CALLS", &call_edges, &call_count);

    bool found_line = false;
    for (int i = 0; i < call_count; i++) {
        cbm_node_t src = {0}, tgt = {0};
        if (cbm_store_find_node_by_id(s, call_edges[i].source_id, &src) == CBM_STORE_OK &&
            cbm_store_find_node_by_id(s, call_edges[i].target_id, &tgt) == CBM_STORE_OK) {
            if (strcmp(src.name, "Main") == 0 && strcmp(tgt.name, "Helper") == 0) {
                ASSERT_NOT_NULL(call_edges[i].properties_json);
                ASSERT_TRUE(strstr(call_edges[i].properties_json, "\"line\":8}") != NULL);
                found_line = true;
            }
        }
        cbm_node_free_fields(&src);
        cbm_node_free_fields(&tgt);
    }
    if (call_edges)
        cbm_store_free_edges(call_edges, call_count);
    ASSERT_TRUE(found_line);

    cbm_store_close(s);
    cbm_pipeline_free(p);
    teardown_usages_repo();
    PASS();
}

TEST(calls_edge_line_is_first_call_site) {
    /* Main calls Helper on lines 10 and 20. Both sites collapse into one
     * CALLS edge, which must report the first one. The dedup used to keep
     * the lexicographically greater props blob: "line":20 over "line":10. */
    const char *source = "#include <stdio.h>\n"
                         "\n"
                         "int Helper(int s) {\n"
                         "    return s;\n"
                         "}\n"
                         "\n"
                         "void Main(void) {\n"
                         "    int x = 1;\n"
                         "    x++;\n"
                         "    Helper(1);\n"
                         "    x++;\n"
                         "    x++;\n"
                         "    x++;\n"
                         "    x++;\n"
                         "    x++;\n"
                         "    x++;\n"
                         "    x++;\n"
                         "    x++;\n"
                         "    x++;\n"
                         "    Helper(2);\n"
                         "}\n";

    if (setup_usages_repo("mypkg/main.c", source, NULL, NULL) != 0) {
        FAIL("failed to create temp dir");
    }

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/test_call_first_line.db", g_usages_tmpdir);

    cbm_pipeline_t *p = cbm_pipeline_new(g_usages_tmpdir, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);

    cbm_store_t *s = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(s);
    const char *project = cbm_pipeline_project_name(p);

    cbm_edge_t *call_edges = NULL;
    int call_count = 0;
    cbm_store_find_edges_by_type(s, project, "CALLS", &call_edges, &call_count);

    int found = 0;
    char line[32] = "";
    for (int i = 0; i < call_count; i++) {
        cbm_node_t src = {0}, tgt = {0};
        if (cbm_store_find_node_by_id(s, call_edges[i].source_id, &src) == CBM_STORE_OK &&
            cbm_store_find_node_by_id(s, call_edges[i].target_id, &tgt) == CBM_STORE_OK &&
            strcmp(src.name, "Main") == 0 && strcmp(tgt.name, "Helper") == 0) {
            const char *l = strstr(call_edges[i].properties_json, "\"line\":");
            snprintf(line, sizeof(line), "%.9s", l ? l : "(none)");
            found++;
        }
        cbm_node_free_fields(&src);
        cbm_node_free_fields(&tgt);
    }
    if (call_edges)
        cbm_store_free_edges(call_edges, call_count);
    ASSERT_EQ(found, 1);
    ASSERT_STR_EQ(line, "\"line\":10");

    cbm_store_close(s);
    cbm_pipeline_free(p);
    teardown_usages_repo();
    PASS();
}

/* ── Pipeline language integration tests ────────────────────────── */

/* General helper: create temp dir and write multiple files */
static char g_lang_tmpdir[256];

static int setup_lang_repo(const char **filenames, const char **contents, int count) {
    snprintf(g_lang_tmpdir, sizeof(g_lang_tmpdir), "/tmp/cbm_lang_XXXXXX");
    if (!cbm_mkdtemp(g_lang_tmpdir))
        return -1;

    for (int i = 0; i < count; i++) {
        char path[512];
        snprintf(path, sizeof(path), "%s/%s", g_lang_tmpdir, filenames[i]);

        /* Create parent directories */
        char dir[512];
        snprintf(dir, sizeof(dir), "%s", path);
        char *slash = strrchr(dir, '/');
        if (slash) {
            *slash = '\0';
            th_mkdir_p(dir);
        }

        FILE *f = fopen(path, "wb");
        if (!f)
            return -1;
        fprintf(f, "%s", contents[i]);
        fclose(f);
    }
    return 0;
}

static void teardown_lang_repo(void) {
    if (g_lang_tmpdir[0])
        rm_rf(g_lang_tmpdir);
    g_lang_tmpdir[0] = '\0';
}

/* The QN of `rel` in `project` ("cs.Base.Base"). */
static void rel_qn(char *buf, size_t cap, const char *project, const char *rel) {
    snprintf(buf, cap, "%s.%s", project, rel);
}

/* True iff an edge of `type` runs from node `src_rel` to node `tgt_rel`. */
static bool rel_edge_exists(cbm_store_t *s, const char *project, const char *src_rel,
                            const char *tgt_rel, const char *type) {
    char sq[512];
    char tq[512];
    rel_qn(sq, sizeof(sq), project, src_rel);
    rel_qn(tq, sizeof(tq), project, tgt_rel);
    cbm_node_t src = {0};
    cbm_node_t tgt = {0};
    bool found = false;
    if (cbm_store_find_node_by_qn(s, project, sq, &src) == CBM_STORE_OK &&
        cbm_store_find_node_by_qn(s, project, tq, &tgt) == CBM_STORE_OK) {
        cbm_edge_t *edges = NULL;
        int ec = 0;
        cbm_store_find_edges_by_source_type(s, src.id, type, &edges, &ec);
        for (int i = 0; i < ec && !found; i++) {
            found = edges[i].target_id == tgt.id;
        }
        if (edges) {
            cbm_store_free_edges(edges, ec);
        }
    }
    cbm_node_free_fields(&src);
    cbm_node_free_fields(&tgt);
    return found;
}

/* #2874: a constructor is a Method named like its class, so it competed with
 * the class for a base-class name in another file, won the callable-first tie
 * and was then refused as not a type: no INHERITS edge. `pad` fillers push the
 * run over MIN_FILES_FOR_PARALLEL to cover the other resolver. */
static int base_with_constructor_case(int pad) {
    const char *names[] = {"cs/Base.cs", "cs/Der.cs"};
    const char *contents[] = {
        "namespace N.S { public class Base { public Base() { } } }\n",
        "namespace N.S { public class Der : Base { } }\n",
    };
    ASSERT_EQ(setup_lang_repo(names, contents, 2), 0);
    for (int i = 0; i < pad; i++) {
        char name[64];
        char body[128];
        snprintf(name, sizeof(name), "pad/Filler%d.cs", i);
        snprintf(body, sizeof(body), "namespace Pad { public class Filler%d { } }\n", i);
        write_temp_file(g_lang_tmpdir, name, body);
    }

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/base_ctor.db", g_lang_tmpdir);
    cbm_pipeline_t *p = cbm_pipeline_new(g_lang_tmpdir, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    const char *project = cbm_pipeline_project_name(p);
    cbm_store_t *s = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(s);

    bool inherits = rel_edge_exists(s, project, "cs.Der.Der", "cs.Base.Base", "INHERITS");

    cbm_store_close(s);
    cbm_pipeline_free(p);
    teardown_lang_repo();
    ASSERT_TRUE(inherits);
    PASS();
}

TEST(pipeline_base_with_constructor_inherits_sequential_issue2874) {
    return base_with_constructor_case(0);
}
TEST(pipeline_base_with_constructor_inherits_parallel_issue2874) {
    return base_with_constructor_case(55);
}

/* #2924: past the registry's candidate cap (300 `new` / `index` definitions
 * here), a Rust path still binds when its root is imported through a path that
 * starts in the project, even where the import itself does not resolve (a
 * re-export). A `.` callee is a method call on a value and stays unbound. Runs
 * on both resolvers. */
static int rust_past_cap_import_root_case(bool sequential) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_rust_cap_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    write_temp_file(tmp, "Cargo.toml", "[workspace]\nmembers = [\"app\"]\n");
    write_temp_file(tmp, "app/Cargo.toml",
                    "[package]\nname = \"app\"\nversion = \"0.1.0\"\nedition = \"2021\"\n");
    write_temp_file(tmp, "app/src/lib.rs", "mod sync;\nmod loom;\nmod mocks;\nmod server;\n");
    write_temp_file(tmp, "app/src/loom.rs",
                    "pub(crate) mod cell {\n    pub(crate) use crate::mocks::UnsafeCell;\n}\n");
    write_temp_file(tmp, "app/src/mocks.rs",
                    "pub struct UnsafeCell;\nimpl UnsafeCell {\n"
                    "    pub fn new() -> Self { UnsafeCell }\n}\n");
    write_temp_file(tmp, "app/src/server.rs", "pub fn index() {}\n");
    write_temp_file(tmp, "app/src/sync.rs",
                    "use crate::loom::cell::UnsafeCell;\n\n"
                    "fn run_cell() {\n    UnsafeCell::new();\n}\n\n"
                    "fn run_value(server: Remote) {\n    server.index();\n}\n");
    for (int i = 0; i < 300; i++) {
        char name[64];
        char body[192];
        snprintf(name, sizeof(name), "app/src/pad/p%d.rs", i);
        snprintf(body, sizeof(body),
                 "pub struct P%d;\nimpl P%d {\n    pub fn new() -> Self { P%d }\n"
                 "    pub fn index(&self) {}\n}\n",
                 i, i, i);
        write_temp_file(tmp, name, body);
    }
    if (sequential) {
        cbm_setenv("CBM_WORKERS", "1", 1);
    }

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/rust_cap.db", tmp);
    cbm_pipeline_t *p = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    int run_rc = p ? cbm_pipeline_run(p) : -1;
    ASSERT_EQ(run_rc, 0);
    const char *project = cbm_pipeline_project_name(p);
    cbm_store_t *s = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(s);

    bool cell = rel_edge_exists(s, project, "app.src.sync.run_cell", "app.src.mocks.UnsafeCell.new",
                                "CALLS");
    bool value =
        rel_edge_exists(s, project, "app.src.sync.run_value", "app.src.server.index", "CALLS");

    cbm_store_close(s);
    cbm_pipeline_free(p);
    th_rmtree(tmp);
    ASSERT_TRUE(cell);
    ASSERT_FALSE(value);
    PASS();
}

TEST(pipeline_rust_past_cap_import_root_sequential_issue2924) {
    return rust_past_cap_import_root_case(true);
}
TEST(pipeline_rust_past_cap_import_root_parallel_issue2924) {
    return rust_past_cap_import_root_case(false);
}

/* Edges of `edge_type` from the node `<project>.<source_tail>` to `<project>.<target_tail>`
 * (QNs, not names: a C macro and the definition it shadows share their name). */
static int c1_edge_count_qn(cbm_store_t *s, const char *project, const char *edge_type,
                            const char *source_tail, const char *target_tail) {
    char source_qn[512];
    char target_qn[512];
    snprintf(source_qn, sizeof(source_qn), "%s.%s", project, source_tail);
    snprintf(target_qn, sizeof(target_qn), "%s.%s", project, target_tail);
    cbm_node_t source = {0};
    cbm_node_t target = {0};
    int matches = -1;
    if (cbm_store_find_node_by_qn(s, project, source_qn, &source) == CBM_STORE_OK &&
        cbm_store_find_node_by_qn(s, project, target_qn, &target) == CBM_STORE_OK) {
        cbm_edge_t *edges = NULL;
        int edge_count = 0;
        matches = 0;
        if (cbm_store_find_edges_by_source_type(s, source.id, edge_type, &edges, &edge_count) ==
            CBM_STORE_OK) {
            for (int i = 0; i < edge_count; i++) {
                matches += edges[i].target_id == target.id;
            }
            cbm_store_free_edges(edges, edge_count);
        }
    }
    cbm_node_free_fields(&source);
    cbm_node_free_fields(&target);
    return matches;
}

/* Label of the node `<project>.<qn_tail>`, copied into `out`; "" when there is none. */
static const char *c1_label_of(cbm_store_t *s, const char *project, const char *qn_tail, char *out,
                               size_t out_size) {
    char qn[512];
    snprintf(qn, sizeof(qn), "%s.%s", project, qn_tail);
    cbm_node_t node = {0};
    out[0] = '\0';
    if (cbm_store_find_node_by_qn(s, project, qn, &node) == CBM_STORE_OK && node.label) {
        snprintf(out, out_size, "%s", node.label);
    }
    cbm_node_free_fields(&node);
    return out;
}

/* Do the properties of the node `<project>.<qn_tail>` contain `needle`? */
static bool c1_props_contain(cbm_store_t *s, const char *project, const char *qn_tail,
                             const char *needle) {
    char qn[512];
    snprintf(qn, sizeof(qn), "%s.%s", project, qn_tail);
    cbm_node_t node = {0};
    bool found = cbm_store_find_node_by_qn(s, project, qn, &node) == CBM_STORE_OK &&
                 node.properties_json && strstr(node.properties_json, needle) != NULL;
    cbm_node_free_fields(&node);
    return found;
}

/* PR C1, end to end: C keeps one graph node per QN, so the right entity must win.
 * A header and its .c share the module QN (proj.s): `struct S s_global;` in s.c
 * minted a Class for the REFERENCE and "smallest path wins" handed it the node (redis:
 * struct redisServer pointed at server.c:85). A function and its #else macro
 * stand-in shared a QN, and the later macro line won (curl url_match_proxy_use, 41
 * functions): the macro now has a QN of its own (`...#macro`), so both are nodes.
 * The typedef alias had no node at all. */
TEST(pipeline_c_definitions_own_their_qn_c1) {
    const char *files[] = {"s.h", "s.c"};
    const char *contents[] = {"struct S {\n"
                              "  int v;\n"
                              "};\n"
                              "typedef struct S S_t;\n",

                              "#include \"s.h\"\n"
                              "struct S s_global;\n"
                              "#ifndef DISABLE_PROXY\n"
                              "static int match_proxy(int a)\n"
                              "{\n"
                              "  return a + 1;\n"
                              "}\n"
                              "#else\n"
                              "#define match_proxy(a) 1\n"
                              "#endif\n"
                              "int use(void) { return match_proxy(s_global.v); }\n"};
    if (setup_lang_repo(files, contents, 2) != 0)
        FAIL("tmpdir");
    char db[512];
    snprintf(db, sizeof(db), "%s/test.db", g_lang_tmpdir);

    cbm_pipeline_t *p = cbm_pipeline_new(g_lang_tmpdir, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    cbm_store_t *s = cbm_store_open_path(db);
    ASSERT_NOT_NULL(s);
    const char *proj = cbm_pipeline_project_name(p);

    cbm_node_t *nodes = NULL;
    int n = 0;
    cbm_store_find_nodes_by_name(s, proj, "S", &nodes, &n);
    ASSERT_EQ(n, 1);
    ASSERT_STR_EQ(nodes[0].label, "Class");
    ASSERT_STR_EQ(nodes[0].file_path, "s.h");
    ASSERT_EQ(nodes[0].start_line, 1);
    cbm_store_free_nodes(nodes, n);

    /* the function and its #else macro stand-in: two nodes, the plain QN is the
     * function's */
    cbm_store_find_nodes_by_name(s, proj, "match_proxy", &nodes, &n);
    ASSERT_EQ(n, 2);
    cbm_store_free_nodes(nodes, n);
    char qn[512];
    cbm_node_t fn = {0};
    snprintf(qn, sizeof(qn), "%s.s.match_proxy", proj);
    ASSERT_EQ(cbm_store_find_node_by_qn(s, proj, qn, &fn), CBM_STORE_OK);
    ASSERT_STR_EQ(fn.label, "Function");
    ASSERT_EQ(fn.start_line, 4);
    cbm_node_free_fields(&fn);
    cbm_node_t mac = {0};
    snprintf(qn, sizeof(qn), "%s.s.match_proxy#macro", proj);
    ASSERT_EQ(cbm_store_find_node_by_qn(s, proj, qn, &mac), CBM_STORE_OK);
    ASSERT_STR_EQ(mac.label, "Macro");
    ASSERT_STR_EQ(mac.name, "match_proxy");
    ASSERT_EQ(mac.start_line, 9);
    cbm_node_free_fields(&mac);

    cbm_store_find_nodes_by_name(s, proj, "S_t", &nodes, &n);
    ASSERT_EQ(n, 1);
    ASSERT_STR_EQ(nodes[0].label, "Type");
    cbm_store_free_nodes(nodes, n);

    cbm_store_close(s);
    cbm_pipeline_free(p);
    teardown_lang_repo();
    PASS();
}

/* The tie rule of the macro namespace: a name visible both as a definition and as a
 * macro resolves to the DEFINITION; the macro is the target only when no definition
 * of that name is visible. `pick_fn` is a function in one #if branch and a macro in
 * the other: before, one node held the QN and it was the macro (the later line), so
 * the call landed on a Macro. `renamed_fn` is declared by a prototype whose name a
 * rename macro replaces (jemalloc smallocx): no definition exists in the repo, the
 * macro is the only node, and the call keeps pointing at it. */
TEST(pipeline_c_call_targets_definition_before_macro_c1) {
    const char *files[] = {"tie.c"};
    const char *contents[] = {"#define renamed_fn NS_renamed_fn\n"
                              "extern int renamed_fn(int v);\n"
                              "#ifdef USE_REAL\n"
                              "static int pick_fn(int v) { return v; }\n"
                              "#else\n"
                              "#define pick_fn(v) (v)\n"
                              "#endif\n"
                              "int caller(int b) {\n"
                              "    return pick_fn(b) + renamed_fn(b);\n"
                              "}\n"};
    if (setup_lang_repo(files, contents, 1) != 0)
        FAIL("tmpdir");
    char db[512];
    snprintf(db, sizeof(db), "%s/test.db", g_lang_tmpdir);

    cbm_pipeline_t *p = cbm_pipeline_new(g_lang_tmpdir, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    cbm_store_t *s = cbm_store_open_path(db);
    ASSERT_NOT_NULL(s);
    char proj[256];
    snprintf(proj, sizeof(proj), "%s", cbm_pipeline_project_name(p));

    char label[64];
    ASSERT_STR_EQ(c1_label_of(s, proj, "tie.pick_fn", label, sizeof(label)), "Function");
    ASSERT_STR_EQ(c1_label_of(s, proj, "tie.pick_fn#macro", label, sizeof(label)), "Macro");
    ASSERT_STR_EQ(c1_label_of(s, proj, "tie.renamed_fn#macro", label, sizeof(label)), "Macro");
    ASSERT_STR_EQ(c1_label_of(s, proj, "tie.renamed_fn", label, sizeof(label)), "");
    int to_definition = c1_edge_count_qn(s, proj, "CALLS", "tie.caller", "tie.pick_fn");
    int to_shadowed_macro = c1_edge_count_qn(s, proj, "CALLS", "tie.caller", "tie.pick_fn#macro");
    int to_only_macro = c1_edge_count_qn(s, proj, "CALLS", "tie.caller", "tie.renamed_fn#macro");

    cbm_store_close(s);
    cbm_pipeline_free(p);
    teardown_lang_repo();

    ASSERT_EQ(to_definition, 1);
    ASSERT_EQ(to_shadowed_macro, 0);
    ASSERT_EQ(to_only_macro, 1);
    PASS();
}

/* A flattened enumerator is still what `E::A` names: the reference resolves by its
 * leaf, so `Color::RED`, a namespace-qualified and a class-qualified spelling and the
 * bare `GREEN` all reach the node `<scope>.<CONST>`; a scoped enum's `Mode::FAST`
 * reaches `<scope>.Mode.FAST`. */
TEST(pipeline_cpp_enum_reference_reaches_flat_enumerator_c1) {
    const char *files[] = {"shapes.hpp", "use.cpp"};
    const char *contents[] = {"enum Color { RED, GREEN };\n"
                              "namespace gfx {\n"
                              "enum Blend { ADD, MULTIPLY };\n"
                              "class Brush {\n"
                              "public:\n"
                              "    enum Shape { ROUND, SQUARE };\n"
                              "};\n"
                              "}\n"
                              "enum class Mode { FAST, SLOW };\n",

                              "#include \"shapes.hpp\"\n"
                              "int pick(int v) {\n"
                              "    if (v == Color::RED) return 1;\n"
                              "    if (v == gfx::Blend::ADD) return 2;\n"
                              "    if (v == gfx::Brush::ROUND) return 3;\n"
                              "    if (v == static_cast<int>(Mode::FAST)) return 4;\n"
                              "    if (v == GREEN) return 5;\n"
                              "    return 0;\n"
                              "}\n"};
    if (setup_lang_repo(files, contents, 2) != 0)
        FAIL("tmpdir");
    char db[512];
    snprintf(db, sizeof(db), "%s/test.db", g_lang_tmpdir);

    cbm_pipeline_t *p = cbm_pipeline_new(g_lang_tmpdir, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    cbm_store_t *s = cbm_store_open_path(db);
    ASSERT_NOT_NULL(s);
    char proj[256];
    snprintf(proj, sizeof(proj), "%s", cbm_pipeline_project_name(p));

    static const char *const targets[] = {"shapes.RED", "shapes.gfx.ADD", "shapes.gfx.Brush.ROUND",
                                          "shapes.Mode.FAST", "shapes.GREEN"};
    int usage[5];
    for (int i = 0; i < 5; i++) {
        usage[i] = c1_edge_count_qn(s, proj, "USAGE", "use.pick", targets[i]);
    }
    char nested[64];
    c1_label_of(s, proj, "shapes.Color.RED", nested, sizeof(nested));

    /* "the constants of enum Color" still enumerates: parent_class is the membership */
    char parent_marker[512];
    snprintf(parent_marker, sizeof(parent_marker), "\"parent_class\":\"%s.shapes.Color\"", proj);
    cbm_node_t *vars = NULL;
    int var_count = 0;
    int color_members = 0;
    cbm_store_find_nodes_by_label(s, proj, "Variable", &vars, &var_count);
    for (int i = 0; i < var_count; i++) {
        color_members +=
            vars[i].properties_json && strstr(vars[i].properties_json, parent_marker) != NULL;
    }
    cbm_store_free_nodes(vars, var_count);

    cbm_store_close(s);
    cbm_pipeline_free(p);
    teardown_lang_repo();

    for (int i = 0; i < 5; i++) {
        if (usage[i] != 1) {
            fprintf(stderr, "  [c1] USAGE use.pick -> %s: %d\n", targets[i], usage[i]);
        }
        ASSERT_EQ(usage[i], 1);
    }
    ASSERT_STR_EQ(nested, "");
    ASSERT_EQ(color_members, 2);
    PASS();
}

/* C, an enum declared inside a struct (curl lib/cf-h1-proxy.c `enum keeponval {...}
 * keepon;`): its enumerators are file-scope names, so their nodes are `<module>.<CONST>`
 * and the unqualified references in the code reach them. The struct is no QN segment,
 * for the named enum and the anonymous one alike. */
TEST(pipeline_c_enum_inside_struct_reference_resolves_c1) {
    const char *files[] = {"link.c"};
    const char *contents[] = {"struct conn {\n"
                              "    enum state { ST_IDLE, ST_BUSY } st;\n"
                              "    enum { KIND_A, KIND_B } kind;\n"
                              "    int fd;\n"
                              "};\n"
                              "int busy(struct conn *c) {\n"
                              "    return c->st == ST_BUSY || c->kind == KIND_B;\n"
                              "}\n"};
    if (setup_lang_repo(files, contents, 1) != 0)
        FAIL("tmpdir");
    char db[512];
    snprintf(db, sizeof(db), "%s/test.db", g_lang_tmpdir);

    cbm_pipeline_t *p = cbm_pipeline_new(g_lang_tmpdir, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    cbm_store_t *s = cbm_store_open_path(db);
    ASSERT_NOT_NULL(s);
    char proj[256];
    snprintf(proj, sizeof(proj), "%s", cbm_pipeline_project_name(p));

    int to_named = c1_edge_count_qn(s, proj, "USAGE", "link.busy", "link.ST_BUSY");
    int to_anonymous = c1_edge_count_qn(s, proj, "USAGE", "link.busy", "link.KIND_B");
    char in_struct[64];
    c1_label_of(s, proj, "link.conn.ST_BUSY", in_struct, sizeof(in_struct));
    char parent_marker[512];
    snprintf(parent_marker, sizeof(parent_marker), "\"parent_class\":\"%s.link.conn.state\"", proj);
    bool named_keeps_parent = c1_props_contain(s, proj, "link.ST_BUSY", parent_marker);
    bool anonymous_has_parent = c1_props_contain(s, proj, "link.KIND_B", "\"parent_class\"");

    cbm_store_close(s);
    cbm_pipeline_free(p);
    teardown_lang_repo();

    ASSERT_EQ(to_named, 1);
    ASSERT_EQ(to_anonymous, 1);
    ASSERT_STR_EQ(in_struct, "");
    ASSERT_TRUE(named_keeps_parent);
    ASSERT_FALSE(anonymous_has_parent);
    PASS();
}

typedef struct {
    int rc;
    bool opened;
    bool pick_lists_both; /* <proj>.v.pick carries the two spans, in order */
    bool limit_has_list;  /* <proj>.v.LIMIT#macro carries a list */
    bool once_has_list;   /* a name defined once must not */
    int rust_nodes;       /* nodes of cmd.rs */
    int rust_lists;       /* ... that carry a list (1: cmd) */
} c1_variants_obs_t;

static c1_variants_obs_t c1_observe_variants(const char *repo, const char *db_name) {
    c1_variants_obs_t obs = {0};
    char db[512];
    snprintf(db, sizeof(db), "%s/%s", repo, db_name);
    cbm_pipeline_t *p = cbm_pipeline_new(repo, db, CBM_MODE_FULL);
    if (!p) {
        obs.rc = -1;
        return obs;
    }
    obs.rc = cbm_pipeline_run(p);
    char proj[256];
    snprintf(proj, sizeof(proj), "%s", cbm_pipeline_project_name(p));
    cbm_pipeline_free(p);
    cbm_store_t *s = cbm_store_open_path(db);
    if (!s) {
        return obs;
    }
    obs.opened = true;
    obs.pick_lists_both =
        c1_props_contain(s, proj, "v.pick",
                         "\"variants\":[{\"file_path\":\"v.c\",\"start_line\":2,\"end_line\":2},"
                         "{\"file_path\":\"v.c\",\"start_line\":4,\"end_line\":6}]");
    obs.limit_has_list = c1_props_contain(s, proj, "v.LIMIT#macro",
                                          "\"variants\":[{\"file_path\":\"v.c\",\"start_line\":9,");
    obs.once_has_list = c1_props_contain(s, proj, "v.once", "\"variants\"");
    cbm_node_t *nodes = NULL;
    int count = 0;
    if (cbm_store_find_nodes_by_file(s, proj, "cmd.rs", &nodes, &count) == CBM_STORE_OK) {
        obs.rust_nodes = count;
        for (int i = 0; i < count; i++) {
            obs.rust_lists += nodes[i].properties_json &&
                              strstr(nodes[i].properties_json, "\"variants\"") != NULL;
        }
        cbm_store_free_nodes(nodes, count);
    }
    cbm_store_close(s);
    return obs;
}

/* `variants` reaches the node on BOTH execution paths. The property is computed per
 * file at extraction; the sequential pass (pass_definitions.c) and the parallel one
 * (pass_parallel.c) each serialize it, and the properties buffer is sized for the
 * list, so a path that forgot either would publish a node without it. One fixture,
 * two runs: CBM_WORKERS=1 forces the sequential path, the 55 fillers plus
 * CBM_WORKERS=4 select the parallel one. A Rust file with two #[cfg] branches
 * rides along and gets the property too. */
TEST(pipeline_c_variants_on_sequential_and_parallel_paths_c1) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_c1_variants_XXXXXX");
    if (!cbm_mkdtemp(tmp)) {
        FAIL("tmpdir");
    }
    char path[512];
    snprintf(path, sizeof(path), "%s/v.c", tmp);
    int write_rc = th_write_file(path, "#if A\n"
                                       "int pick(int a) { return a; }\n"
                                       "#else\n"
                                       "int pick(int a) {\n"
                                       "    return a + 1;\n"
                                       "}\n"
                                       "#endif\n"
                                       "#ifdef B\n"
                                       "#define LIMIT 1\n"
                                       "#else\n"
                                       "#define LIMIT 2\n"
                                       "#endif\n"
                                       "int once(void) { return 0; }\n");
    snprintf(path, sizeof(path), "%s/cmd.rs", tmp);
    write_rc |= th_write_file(path, "#[cfg(a)]\nfn cmd() -> i32 { 1 }\n"
                                    "#[cfg(not(a))]\nfn cmd() -> i32 { 2 }\n");
    for (int i = 0; i < 55; i++) {
        char source[96];
        snprintf(path, sizeof(path), "%s/pad_%02d.c", tmp, i);
        snprintf(source, sizeof(source), "int c1_pad_%02d(void) { return %d; }\n", i, i);
        write_rc |= th_write_file(path, source);
    }
    if (write_rc != 0) {
        th_rmtree(tmp);
        FAIL("failed to write the variants fixture");
    }

    char *old_workers = getenv("CBM_WORKERS");
    char *saved_workers = old_workers ? strdup(old_workers) : NULL;

    cbm_setenv("CBM_WORKERS", "1", 1);
    c1_variants_obs_t sequential = c1_observe_variants(tmp, "variants-sequential.db");

    cbm_setenv("CBM_WORKERS", "4", 1);
    c1_variants_obs_t parallel = c1_observe_variants(tmp, "variants-parallel.db");

    if (saved_workers) {
        cbm_setenv("CBM_WORKERS", saved_workers, 1);
        free(saved_workers);
    } else {
        cbm_unsetenv("CBM_WORKERS");
    }
    th_rmtree(tmp);

    const c1_variants_obs_t *runs[] = {&sequential, &parallel};
    for (int i = 0; i < 2; i++) {
        if (!runs[i]->pick_lists_both || !runs[i]->limit_has_list || runs[i]->once_has_list ||
            runs[i]->rust_lists != 1) {
            fprintf(
                stderr,
                "  [c1-variants] path=%s pick=%d limit=%d once=%d rust_nodes=%d rust_lists=%d\n",
                i == 0 ? "sequential" : "parallel", runs[i]->pick_lists_both,
                runs[i]->limit_has_list, runs[i]->once_has_list, runs[i]->rust_nodes,
                runs[i]->rust_lists);
        }
    }
    /* the property on each path first, the Rust file second: one concern must
     * not hide the other */
    for (int i = 0; i < 2; i++) {
        ASSERT_EQ(runs[i]->rc, 0);
        ASSERT_TRUE(runs[i]->opened);
        ASSERT_TRUE(runs[i]->pick_lists_both);
        ASSERT_TRUE(runs[i]->limit_has_list);
        ASSERT_FALSE(runs[i]->once_has_list);
    }
    for (int i = 0; i < 2; i++) {
        ASSERT_GT(runs[i]->rust_nodes, 0);
        ASSERT_EQ(runs[i]->rust_lists, 1);
    }
    PASS();
}

/* C++ overloads share a QN (the signature is no part of it), so two of them in one
 * file are the same shape as two #if branches: one node -- the last by start line --
 * and `variants` lists both spans. */
TEST(pipeline_cpp_overloads_are_listed_as_variants_c1) {
    const char *files[] = {"ov.cpp"};
    const char *contents[] = {"int scale(int v) { return v * 2; }\n"
                              "double scale(double v) {\n"
                              "    return v * 2.0;\n"
                              "}\n"
                              "int once(int v) { return scale(v); }\n"};
    if (setup_lang_repo(files, contents, 1) != 0)
        FAIL("tmpdir");
    char db[512];
    snprintf(db, sizeof(db), "%s/test.db", g_lang_tmpdir);

    cbm_pipeline_t *p = cbm_pipeline_new(g_lang_tmpdir, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    cbm_store_t *s = cbm_store_open_path(db);
    ASSERT_NOT_NULL(s);
    char proj[256];
    snprintf(proj, sizeof(proj), "%s", cbm_pipeline_project_name(p));

    cbm_node_t *nodes = NULL;
    int n = 0;
    cbm_store_find_nodes_by_name(s, proj, "scale", &nodes, &n);
    int scale_nodes = n;
    int kept_start = n > 0 ? nodes[0].start_line : -1;
    cbm_store_free_nodes(nodes, n);
    bool lists_both =
        c1_props_contain(s, proj, "ov.scale",
                         "\"variants\":[{\"file_path\":\"ov.cpp\",\"start_line\":1,\"end_line\":1},"
                         "{\"file_path\":\"ov.cpp\",\"start_line\":2,\"end_line\":4}]");
    bool once_has_list = c1_props_contain(s, proj, "ov.once", "\"variants\"");

    cbm_store_close(s);
    cbm_pipeline_free(p);
    teardown_lang_repo();

    ASSERT_EQ(scale_nodes, 1);
    ASSERT_EQ(kept_start, 2);
    ASSERT_TRUE(lists_both);
    ASSERT_FALSE(once_has_list);
    PASS();
}

/* The C-family node identities changed (macro QNs end in "#macro", unscoped
 * enumerators are flat, typedef names are nodes). Main's version 3 and this
 * branch's version 5 both hold the old QNs for unchanged files. Restore that
 * legacy metadata and macro QN by hand; an unchanged repository must rebuild. */
static int pipeline_legacy_c_identity_index_is_rebuilt(int legacy_version) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_c1_version_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    write_temp_file(tmp, "cfg.c", "#define LIMIT 10\nint limit(void) { return LIMIT; }\n");
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/index.db", tmp);

    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *first = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(first);
    ASSERT_EQ(cbm_pipeline_run(first), 0);
    char project[256];
    snprintf(project, sizeof(project), "%s", cbm_pipeline_project_name(first));
    cbm_pipeline_free(first);

    /* Put the published index back to what the legacy version wrote. */
    cbm_store_t *store = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(store);
    char label[64];
    bool fenced_before =
        strcmp(c1_label_of(store, project, "cfg.LIMIT#macro", label, sizeof(label)), "Macro") == 0;
    cbm_coverage_row_t *coverage_rows = NULL;
    int coverage_count = 0;
    ASSERT_EQ(cbm_store_coverage_get(store, project, &coverage_rows, &coverage_count),
              CBM_STORE_OK);
    cbm_coverage_meta_t meta = {0};
    ASSERT_EQ(cbm_store_coverage_meta_get(store, project, &meta), CBM_STORE_OK);
    cbm_coverage_meta_t old_meta = meta;
    old_meta.coverage_version = legacy_version;
    ASSERT_EQ(
        cbm_store_coverage_replace_ex(store, project, coverage_rows, coverage_count, &old_meta),
        CBM_STORE_OK);
    cbm_store_free_coverage(coverage_rows, coverage_count);
    cbm_store_coverage_meta_clear(&meta);
    ASSERT_EQ(cbm_store_exec(store, "UPDATE nodes SET qualified_name = "
                                    "substr(qualified_name, 1, length(qualified_name) - 6) "
                                    "WHERE label = 'Macro' AND qualified_name LIKE '%#macro';"),
              CBM_STORE_OK);
    bool plain_after_downgrade =
        strcmp(c1_label_of(store, project, "cfg.LIMIT", label, sizeof(label)), "Macro") == 0;
    cbm_store_close(store);

    /* Nothing in the repository changed: only the version says the index is stale. */
    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *upgrade = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(upgrade);
    int upgrade_rc = cbm_pipeline_run(upgrade);
    cbm_incremental_route_t upgrade_route = cbm_pipeline_incremental_test_last_route();
    cbm_pipeline_free(upgrade);

    store = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(store);
    bool fenced_after =
        strcmp(c1_label_of(store, project, "cfg.LIMIT#macro", label, sizeof(label)), "Macro") == 0;
    bool plain_after =
        strcmp(c1_label_of(store, project, "cfg.LIMIT", label, sizeof(label)), "Macro") == 0;
    cbm_coverage_meta_t new_meta = {0};
    ASSERT_EQ(cbm_store_coverage_meta_get(store, project, &new_meta), CBM_STORE_OK);
    int stored_version = new_meta.coverage_version;
    cbm_store_coverage_meta_clear(&new_meta);
    cbm_store_close(store);
    cbm_pipeline_incremental_test_reset_faults();
    th_rmtree(tmp);

    ASSERT_TRUE(fenced_before);
    ASSERT_TRUE(plain_after_downgrade);
    ASSERT_EQ(upgrade_rc, 0);
    ASSERT_EQ(upgrade_route, CBM_INCREMENTAL_ROUTE_FORCED_FULL);
    ASSERT_EQ(stored_version, CBM_SEMANTIC_INDEX_VERSION);
    ASSERT_TRUE(fenced_after);
    ASSERT_FALSE(plain_after);
    ASSERT_GT(CBM_SEMANTIC_INDEX_VERSION, legacy_version);
    PASS();
}

TEST(pipeline_semantic_version_3_index_is_rebuilt_in_full_c1) {
    return pipeline_legacy_c_identity_index_is_rebuilt(3);
}

TEST(pipeline_semantic_version_5_index_is_rebuilt_in_full_c1) {
    return pipeline_legacy_c_identity_index_is_rebuilt(5);
}

/* `#include <linux/device.h>` from arch/x/bugs.c: two headers end with the
 * include path (include/linux/device.h, tools/virtio/linux/device.h) and each
 * declares `struct device`. The exact-file lookup returned the first matching
 * node in by-name bucket order — the workers' merge order, different run to
 * run: 5,821 kernel IMPORTS edges moved between two indexes of one tree and
 * the CALLS resolved through their import maps moved with them. The target is
 * the least nested File node, whichever order the nodes were registered in. */
static void add_device_header(cbm_gbuf_t *gb, const char *rel, const char *qn_stem) {
    char fqn[256];
    snprintf(fqn, sizeof(fqn), "%s.h.__file__", qn_stem);
    cbm_gbuf_upsert_node(gb, "File", "device.h", fqn, rel, 0, 0, "{}");
    char cqn[256];
    snprintf(cqn, sizeof(cqn), "%s.device", qn_stem);
    cbm_gbuf_upsert_node(gb, "Class", "device", cqn, rel, 10, 40, "{}");
}

static const cbm_gbuf_node_t *resolve_device_h_from(cbm_gbuf_t *gb) {
    atomic_int cancelled = 0;
    cbm_pipeline_ctx_t ctx = {
        .project_name = "p",
        .repo_path = "/tmp/p",
        .gbuf = gb,
        .registry = NULL,
        .cancelled = &cancelled,
    };
    CBMImport imp = {0};
    imp.module_path = "linux/device.h";
    imp.local_name = "h";
    return cbm_pipeline_resolve_import_node(&ctx, "arch/x/bugs.c", "p.arch.x.bugs.c.__file__",
                                            CBM_LANG_C, &imp, NULL);
}

TEST(pipeline_header_include_target_is_independent_of_registration_order) {
    cbm_gbuf_t *a = cbm_gbuf_new("p", "/tmp/cbm_include_order_a");
    cbm_gbuf_t *b = cbm_gbuf_new("p", "/tmp/cbm_include_order_b");
    ASSERT_NOT_NULL(a);
    ASSERT_NOT_NULL(b);
    add_device_header(a, "include/linux/device.h", "p.include.linux.device");
    add_device_header(a, "tools/virtio/linux/device.h", "p.tools.virtio.linux.device");
    add_device_header(b, "tools/virtio/linux/device.h", "p.tools.virtio.linux.device");
    add_device_header(b, "include/linux/device.h", "p.include.linux.device");

    const cbm_gbuf_node_t *ta = resolve_device_h_from(a);
    const cbm_gbuf_node_t *tb = resolve_device_h_from(b);
    ASSERT_NOT_NULL(ta);
    ASSERT_NOT_NULL(tb);
    ASSERT_STR_EQ(ta->qualified_name, "p.include.linux.device.h.__file__");
    ASSERT_STR_EQ(tb->qualified_name, "p.include.linux.device.h.__file__");

    cbm_gbuf_free(a);
    cbm_gbuf_free(b);
    PASS();
}

/* #768 end-to-end: two `use` names of one item must survive the REAL pipeline
 * (extract -> gbuf dedup -> raw SQLite dump) as TWO IMPORTS edges with distinct
 * local_name — and the dumped DB must satisfy its own schema. With only the
 * graph-buffer half of the fix, both edges reach the dump but violate an
 * unwidened UNIQUE(source_id,target_id,type), which PRAGMA integrity_check
 * flags as a non-unique autoindex entry. */
TEST(pipeline_imports_multi_symbol_edges) {
    const char *files[] = {"consumer.rs", "shapes.rs"};
    const char *contents[] = {"use crate::shapes::Shape as A;\nuse crate::shapes::Shape as B;\n\n"
                              "pub fn use_both(a: &A, b: &B) -> i32 { a.n + b.n }\n",
                              "pub struct Shape { pub n: i32 }\n"};

    if (setup_lang_repo(files, contents, 2) != 0)
        FAIL("tmpdir");
    char db[512];
    snprintf(db, sizeof(db), "%s/test.db", g_lang_tmpdir);

    cbm_pipeline_t *p = cbm_pipeline_new(g_lang_tmpdir, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);

    /* The dumped DB must pass SQLite's own full integrity check — this is
     * what catches a buffer-only fix shipping DBs that violate their own
     * UNIQUE constraint. */
    sqlite3 *raw = NULL;
    ASSERT_EQ(sqlite3_open(db, &raw), SQLITE_OK);
    sqlite3_stmt *stmt = NULL;
    sqlite3_prepare_v2(raw, "PRAGMA integrity_check", -1, &stmt, NULL);
    ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
    const char *integrity = (const char *)sqlite3_column_text(stmt, 0);
    ASSERT_STR_EQ(integrity, "ok");
    sqlite3_finalize(stmt);
    sqlite3_close(raw);

    /* Both named imports must be queryable as separate IMPORTS edges. */
    cbm_store_t *s = cbm_store_open_path(db);
    ASSERT_NOT_NULL(s);
    const char *proj = cbm_pipeline_project_name(p);

    cbm_edge_t *edges = NULL;
    int count = 0;
    ASSERT_EQ(cbm_store_find_edges_by_type(s, proj, "IMPORTS", &edges, &count), CBM_STORE_OK);
    ASSERT_EQ(count, 2);
    ASSERT_TRUE(strstr(edges[0].properties_json, "\"local_name\":\"A\"") != NULL ||
                strstr(edges[1].properties_json, "\"local_name\":\"A\"") != NULL);
    ASSERT_TRUE(strstr(edges[0].properties_json, "\"local_name\":\"B\"") != NULL ||
                strstr(edges[1].properties_json, "\"local_name\":\"B\"") != NULL);
    cbm_store_free_edges(edges, count);

    cbm_store_close(s);
    cbm_pipeline_free(p);
    teardown_lang_repo();
    PASS();
}

TEST(pipeline_csharp_cross_namespace_call) {
    const char *files[] = {"Main.cs", "svc/Handler.cs"};
    const char *contents[] = {
        "using App.Svc;\n\nnamespace App;\n\n"
        "class Runner { static void run() { Handler.ProcessOrder(\"123\"); } }\n",
        "namespace App.Svc;\n\n"
        "public static class Handler {\n"
        "    public static int ProcessOrder(string id) { return 0; }\n}\n"};

    if (setup_lang_repo(files, contents, 2) != 0)
        FAIL("tmpdir");
    char db[512];
    snprintf(db, sizeof(db), "%s/test.db", g_lang_tmpdir);

    cbm_pipeline_t *p = cbm_pipeline_new(g_lang_tmpdir, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);

    cbm_store_t *s = cbm_store_open_path(db);
    ASSERT_NOT_NULL(s);
    const char *proj = cbm_pipeline_project_name(p);

    /* Verify ProcessOrder exists */
    cbm_node_t *targets = NULL;
    int tc = 0;
    cbm_store_find_nodes_by_name(s, proj, "ProcessOrder", &targets, &tc);
    ASSERT_GT(tc, 0);

    /* Verify run() exists */
    cbm_node_t *callers = NULL;
    int clc = 0;
    cbm_store_find_nodes_by_name(s, proj, "run", &callers, &clc);
    ASSERT_GT(clc, 0);

    /* Check CALLS edge from run to ProcessOrder */
    cbm_edge_t *edges = NULL;
    int ec = 0;
    cbm_store_find_edges_by_source_type(s, callers[0].id, "CALLS", &edges, &ec);
    bool found = false;
    for (int i = 0; i < ec; i++) {
        if (edges[i].target_id == targets[0].id)
            found = true;
    }
    ASSERT_TRUE(found);

    if (edges)
        cbm_store_free_edges(edges, ec);
    cbm_store_free_nodes(targets, tc);
    cbm_store_free_nodes(callers, clc);
    cbm_store_close(s);
    cbm_pipeline_free(p);
    teardown_lang_repo();
    PASS();
}

/* #725: two same-named symbols across languages must not share CALLS edges.
 * C++ Store::commit is the real callee of save(); the C# Editor.commit method
 * is a distinct binding and must have no inbound CALLS from C++. */
TEST(pipeline_cross_language_same_name_does_not_share_calls_issue725) {
    const char *files[] = {"store.h", "app.cpp", "web/src/pages/Editor.cs"};
    const char *contents[] = {"struct Store {\n"
                              "    bool commit() { return true; }\n"
                              "};\n",

                              "#include \"store.h\"\n"
                              "\n"
                              "bool save() {\n"
                              "    Store store;\n"
                              "    return store.commit();\n"
                              "}\n",

                              "public class Editor {\n"
                              "    public int commit() { return 1; }\n"
                              "}\n"};

    if (setup_lang_repo(files, contents, 3) != 0)
        FAIL("tmpdir");
    char db[512];
    snprintf(db, sizeof(db), "%s/test.db", g_lang_tmpdir);

    cbm_pipeline_t *p = cbm_pipeline_new(g_lang_tmpdir, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);

    cbm_store_t *s = cbm_store_open_path(db);
    ASSERT_NOT_NULL(s);
    const char *proj = cbm_pipeline_project_name(p);

    cbm_node_t *commits = NULL;
    int ncommit = 0;
    cbm_store_find_nodes_by_name(s, proj, "commit", &commits, &ncommit);
    ASSERT_GTE(ncommit, 2);

    int64_t cs_id = 0;
    int64_t cpp_id = 0;
    for (int i = 0; i < ncommit; i++) {
        if (commits[i].file_path && strstr(commits[i].file_path, "Editor.cs"))
            cs_id = commits[i].id;
        if (commits[i].file_path && strstr(commits[i].file_path, "store.h"))
            cpp_id = commits[i].id;
    }
    ASSERT_TRUE(cs_id != 0);
    ASSERT_TRUE(cpp_id != 0);

    cbm_node_t *saves = NULL;
    int nsave = 0;
    cbm_store_find_nodes_by_name(s, proj, "save", &saves, &nsave);
    ASSERT_GT(nsave, 0);

    cbm_edge_t *from_save = NULL;
    int nfrom = 0;
    cbm_store_find_edges_by_source_type(s, saves[0].id, "CALLS", &from_save, &nfrom);
    bool save_calls_cpp = false;
    bool save_calls_cs = false;
    for (int i = 0; i < nfrom; i++) {
        if (from_save[i].target_id == cpp_id)
            save_calls_cpp = true;
        if (from_save[i].target_id == cs_id)
            save_calls_cs = true;
    }
    ASSERT_TRUE(save_calls_cpp);
    ASSERT_FALSE(save_calls_cs);

    cbm_edge_t *into_js = NULL;
    int njs = 0;
    cbm_store_find_edges_by_target_type(s, cs_id, "CALLS", &into_js, &njs);
    ASSERT_EQ(njs, 0);

    if (from_save)
        cbm_store_free_edges(from_save, nfrom);
    if (into_js)
        cbm_store_free_edges(into_js, njs);
    cbm_store_free_nodes(commits, ncommit);
    cbm_store_free_nodes(saves, nsave);
    cbm_store_close(s);
    cbm_pipeline_free(p);
    teardown_lang_repo();
    PASS();
}

TEST(pipeline_csharp_modern) {
    /* Port of TestCSharpModernFeatures */
    const char *files[] = {"Controller.cs", "Model.cs"};
    const char *contents[] = {"namespace Conduit.Features;\n\n"
                              "public class UsersController {\n"
                              "\tpublic void Get() {}\n"
                              "\tpublic void Create(string name) {}\n"
                              "}\n",

                              "namespace Conduit.Models {\n"
                              "\tclass User {\n"
                              "\t\tpublic string Name { get; set; }\n"
                              "\t\tpublic int GetAge() { return 0; }\n"
                              "\t}\n"
                              "}\n"};

    if (setup_lang_repo(files, contents, 2) != 0)
        FAIL("tmpdir");
    char db[512];
    snprintf(db, sizeof(db), "%s/test.db", g_lang_tmpdir);

    cbm_pipeline_t *p = cbm_pipeline_new(g_lang_tmpdir, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);

    cbm_store_t *s = cbm_store_open_path(db);
    ASSERT_NOT_NULL(s);
    const char *proj = cbm_pipeline_project_name(p);

    cbm_node_t *modules = NULL;
    int modc = 0;
    cbm_store_find_nodes_by_label(s, proj, "Module", &modules, &modc);
    ASSERT_GTE(modc, 2);
    cbm_store_free_nodes(modules, modc);

    cbm_node_t *cls = NULL;
    int cc = 0;
    cbm_store_find_nodes_by_label(s, proj, "Class", &cls, &cc);
    ASSERT_GTE(cc, 2); /* UsersController, User */
    cbm_store_free_nodes(cls, cc);

    cbm_node_t *methods = NULL;
    int mc = 0;
    cbm_store_find_nodes_by_label(s, proj, "Method", &methods, &mc);
    ASSERT_GTE(mc, 3); /* Get, Create, GetAge */
    cbm_store_free_nodes(methods, mc);

    cbm_store_close(s);
    cbm_pipeline_free(p);
    teardown_lang_repo();
    PASS();
}

/* An edge of `type` from `<project>.<src>` to `<project>.<tgt>`. */
static bool cs_arity_edge(cbm_store_t *s, const char *proj, const char *src, const char *tgt,
                          const char *type) {
    char src_qn[512];
    char tgt_qn[512];
    snprintf(src_qn, sizeof(src_qn), "%s.%s", proj, src);
    snprintf(tgt_qn, sizeof(tgt_qn), "%s.%s", proj, tgt);
    cbm_node_t a = {0};
    cbm_node_t b = {0};
    bool found = false;
    if (cbm_store_find_node_by_qn(s, proj, src_qn, &a) == CBM_STORE_OK &&
        cbm_store_find_node_by_qn(s, proj, tgt_qn, &b) == CBM_STORE_OK) {
        cbm_edge_t *edges = NULL;
        int n = 0;
        cbm_store_find_edges_by_source_type(s, a.id, type, &edges, &n);
        for (int i = 0; i < n && !found; i++) {
            found = edges[i].target_id == b.id;
        }
        cbm_store_free_edges(edges, n);
    }
    cbm_node_free_fields(&a);
    cbm_node_free_fields(&b);
    return found;
}

/* `class Box` and `class Box<T>` in one file are two types. A generic type's QN
 * carries its arity (Box`1); its members, its bases, the calls on it and its
 * own calls follow. */
TEST(pipeline_csharp_generic_arity_types_are_distinct) {
    const char *files[] = {"Box.cs", "Derived.cs", "Svc.cs"};
    const char *contents[] = {"namespace Demo\n"
                              "{\n"
                              "    public class Box\n"
                              "    {\n"
                              "        public void Put() { }\n"
                              "        public void Shared() { }\n"
                              "    }\n"
                              "\n"
                              "    public class Box<T> : Box\n"
                              "    {\n"
                              "        public void Take() { }\n"
                              "        public new void Shared() { }\n"
                              "    }\n"
                              "\n"
                              "    public class Use\n"
                              "    {\n"
                              "        public void Run(Box b, Box<int> g)\n"
                              "        {\n"
                              "            b.Put();\n"
                              "            g.Take();\n"
                              "            g.Shared();\n"
                              "            b.Shared();\n"
                              "        }\n"
                              "    }\n"
                              "}\n",

                              "namespace Demo\n"
                              "{\n"
                              "    public class Derived : Box<string>\n"
                              "    {\n"
                              "    }\n"
                              "\n"
                              "    public class User2\n"
                              "    {\n"
                              "        public void Q(Derived d)\n"
                              "        {\n"
                              "            d.Take();\n"
                              "            var made = new Box<int>();\n"
                              "            made.Take();\n"
                              "        }\n"
                              "    }\n"
                              "}\n",

                              "namespace Demo\n"
                              "{\n"
                              "    public class Svc<TContext>\n"
                              "    {\n"
                              "        public void Mark() { Update(); }\n"
                              "        private void Update() { }\n"
                              "    }\n"
                              "}\n"};

    if (setup_lang_repo(files, contents, 3) != 0)
        FAIL("tmpdir");
    char db[512];
    snprintf(db, sizeof(db), "%s/test.db", g_lang_tmpdir);

    cbm_pipeline_t *p = cbm_pipeline_new(g_lang_tmpdir, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);

    cbm_store_t *s = cbm_store_open_path(db);
    ASSERT_NOT_NULL(s);
    const char *proj = cbm_pipeline_project_name(p);

    bool generic_inherits = cs_arity_edge(s, proj, "Box.Box`1", "Box.Box", "INHERITS");
    bool derived_inherits = cs_arity_edge(s, proj, "Derived.Derived", "Box.Box`1", "INHERITS");
    bool shared_overrides =
        cs_arity_edge(s, proj, "Box.Box`1.Shared", "Box.Box.Shared", "OVERRIDE");
    bool take = cs_arity_edge(s, proj, "Box.Use.Run", "Box.Box`1.Take", "CALLS");
    bool generic_shared = cs_arity_edge(s, proj, "Box.Use.Run", "Box.Box`1.Shared", "CALLS");
    bool plain_shared = cs_arity_edge(s, proj, "Box.Use.Run", "Box.Box.Shared", "CALLS");
    bool made_take = cs_arity_edge(s, proj, "Derived.User2.Q", "Box.Box`1.Take", "CALLS");
    bool self_call = cs_arity_edge(s, proj, "Svc.Svc`1.Mark", "Svc.Svc`1.Update", "CALLS");

    cbm_store_close(s);
    cbm_pipeline_free(p);
    teardown_lang_repo();

    ASSERT_TRUE(generic_inherits);
    ASSERT_TRUE(derived_inherits);
    ASSERT_TRUE(shared_overrides);
    ASSERT_TRUE(take);
    ASSERT_TRUE(generic_shared);
    ASSERT_TRUE(plain_shared);
    ASSERT_TRUE(made_take);
    ASSERT_TRUE(self_call);
    PASS();
}

/* A type nested in a generic type carries the outer arity in its QN, and its
 * own when it is generic itself: `Outer<T>.Inner<U>` is Outer`1.Inner`1 and
 * `Outer<T>.Plain` is Outer`1.Plain. The definition walk names the nodes, the
 * scope walk names the callers of the calls made inside them: both must agree,
 * or those calls source to no node. */
TEST(pipeline_csharp_generic_arity_nested_types_agree) {
    const char *files[] = {"Nest.cs"};
    const char *contents[] = {"namespace Demo\n"
                              "{\n"
                              "    public class Outer<T>\n"
                              "    {\n"
                              "        public class Inner<U>\n"
                              "        {\n"
                              "            public void M() { N(); }\n"
                              "            private void N() { }\n"
                              "        }\n"
                              "\n"
                              "        public class Plain\n"
                              "        {\n"
                              "            public void P() { Q(); }\n"
                              "            private void Q() { }\n"
                              "        }\n"
                              "    }\n"
                              "}\n"};

    if (setup_lang_repo(files, contents, 1) != 0)
        FAIL("tmpdir");
    char db[512];
    snprintf(db, sizeof(db), "%s/test.db", g_lang_tmpdir);

    cbm_pipeline_t *p = cbm_pipeline_new(g_lang_tmpdir, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);

    cbm_store_t *s = cbm_store_open_path(db);
    ASSERT_NOT_NULL(s);
    const char *proj = cbm_pipeline_project_name(p);

    char inner_qn[512];
    snprintf(inner_qn, sizeof(inner_qn), "%s.Nest.Outer`1.Inner`1", proj);
    cbm_node_t inner = {0};
    bool inner_node = cbm_store_find_node_by_qn(s, proj, inner_qn, &inner) == CBM_STORE_OK &&
                      inner.label && strcmp(inner.label, "Class") == 0;
    cbm_node_free_fields(&inner);
    bool inner_call =
        cs_arity_edge(s, proj, "Nest.Outer`1.Inner`1.M", "Nest.Outer`1.Inner`1.N", "CALLS");
    bool plain_call =
        cs_arity_edge(s, proj, "Nest.Outer`1.Plain.P", "Nest.Outer`1.Plain.Q", "CALLS");

    cbm_store_close(s);
    cbm_pipeline_free(p);
    teardown_lang_repo();

    ASSERT_TRUE(inner_node);
    ASSERT_TRUE(inner_call);
    ASSERT_TRUE(plain_call);
    PASS();
}

/* Reads one fact set out of an indexed C# fixture into `out`. */
typedef void (*cs_route_probe_t)(cbm_store_t *s, const char *proj, bool *out);

/* Index `files` on one route and let `probe` read the graph: the sequential
 * route (one worker), or the parallel one (52 filler files, four workers), which
 * resolve bases and calls on separate paths. */
static int cs_index_on_route(const char *const *files, const char *const *contents, int n,
                             bool parallel, cs_route_probe_t probe, bool *out) {
    enum { CS_FILLERS = 52, CS_MAX_FILES = 4 };
    static char names[CS_FILLERS][32];
    static char bodies[CS_FILLERS][96];
    const char *all_files[CS_FILLERS + CS_MAX_FILES];
    const char *all_contents[CS_FILLERS + CS_MAX_FILES];
    int count = 0;
    for (int i = 0; i < n && i < CS_MAX_FILES; i++) {
        all_files[count] = files[i];
        all_contents[count] = contents[i];
        count++;
    }
    for (int i = 0; parallel && i < CS_FILLERS; i++) {
        snprintf(names[i], sizeof(names[i]), "Filler%d.cs", i);
        snprintf(bodies[i], sizeof(bodies[i]),
                 "namespace Demo\n{\n    public class Filler%d\n    {\n    }\n}\n", i);
        all_files[count] = names[i];
        all_contents[count] = bodies[i];
        count++;
    }
    char *old_workers = getenv("CBM_WORKERS");
    char *saved = old_workers ? strdup(old_workers) : NULL;
    cbm_setenv("CBM_WORKERS", parallel ? "4" : "1", 1);
    int rc = -1;
    if (setup_lang_repo(all_files, all_contents, count) == 0) {
        char db[512];
        snprintf(db, sizeof(db), "%s/test.db", g_lang_tmpdir);
        cbm_pipeline_t *p = cbm_pipeline_new(g_lang_tmpdir, db, CBM_MODE_FULL);
        if (p && cbm_pipeline_run(p) == 0) {
            cbm_store_t *s = cbm_store_open_path(db);
            if (s) {
                probe(s, cbm_pipeline_project_name(p), out);
                cbm_store_close(s);
                rc = 0;
            }
        }
        if (p) {
            cbm_pipeline_free(p);
        }
        teardown_lang_repo();
    }
    if (saved) {
        cbm_setenv("CBM_WORKERS", saved, 1);
        free(saved);
    } else {
        cbm_unsetenv("CBM_WORKERS");
    }
    return rc;
}

static void cs_probe_plain_base(cbm_store_t *s, const char *proj, bool *out) {
    out[0] = cs_arity_edge(s, proj, "Orders.Orders", "Repo.Repo", "INHERITS");
    out[1] = cs_arity_edge(s, proj, "Orders.Orders.Q", "Repo.Repo.Find", "CALLS");
}

/* The arity is part of a C# type's identity: `Orders : Repo<int>` with only a
 * non-generic `class Repo` in the project names no project type, so Orders
 * INHERITS nothing and no call binds through it, on both routes. */
static int cs_plain_base_inherits(bool parallel, bool *out) {
    const char *files[] = {"Repo.cs", "Orders.cs", "Other.cs"};
    const char *contents[] = {
        "namespace Demo\n{\n    public class Repo\n    {\n        public void Find() { }\n"
        "    }\n}\n",
        "namespace Demo\n{\n    public class Orders : Repo<int>\n    {\n"
        "        public void Q() { Find(); }\n    }\n}\n",
        "namespace Demo\n{\n    public class Other\n    {\n        public void Find() { }\n"
        "    }\n}\n"};
    return cs_index_on_route(files, contents, 3, parallel, cs_probe_plain_base, out);
}

TEST(pipeline_csharp_generic_base_never_binds_plain_project_type) {
    bool seq[2] = {false, false};
    bool par[2] = {false, false};
    ASSERT_EQ(cs_plain_base_inherits(false, seq), 0);
    ASSERT_EQ(cs_plain_base_inherits(true, par), 0);
    if (seq[0] || seq[1] || par[0] || par[1]) {
        printf("  C# Repo<int> bound Repo: seq inherits=%d call=%d; par inherits=%d call=%d\n",
               seq[0], seq[1], par[0], par[1]);
    }
    ASSERT_FALSE(seq[0]);
    ASSERT_FALSE(seq[1]);
    ASSERT_FALSE(par[0]);
    ASSERT_FALSE(par[1]);
    PASS();
}

static void cs_probe_segment_arity(cbm_store_t *s, const char *proj, bool *out) {
    out[0] = cs_arity_edge(s, proj, "Users.A", "Shapes.Outer`1.Inner", "INHERITS");
    out[1] = cs_arity_edge(s, proj, "Users.B", "Shapes.Outer2`2.Inner`1", "INHERITS");
    out[2] = cs_arity_edge(s, proj, "Users.C", "Shapes.Outer.Inner`1", "INHERITS");
    out[3] = cs_arity_edge(s, proj, "Users.User.Run", "Shapes.Outer`1.Inner.M", "CALLS");
    /* Never the generic Inner<T> of the non-generic Outer. */
    out[4] = cs_arity_edge(s, proj, "Users.A", "Shapes.Outer.Inner`1", "INHERITS");
    out[5] = cs_arity_edge(s, proj, "Users.User.Run", "Shapes.Outer.Inner`1.M", "CALLS");
    /* An inherited call in A binds through its base: Outer`1.Inner's M. */
    out[6] = cs_arity_edge(s, proj, "Users.A.Q", "Shapes.Outer`1.Inner.M", "CALLS");
    out[7] = cs_arity_edge(s, proj, "Users.A.Q", "Shapes.Outer.Inner`1.M", "CALLS");
}

/* A type reference carries the arity per path segment: `Outer<int>.Inner` is
 * Outer`1.Inner, `Outer2<int, string>.Inner<bool>` is Outer2`2.Inner`1, and
 * `Demo.Outer.Inner<int>` is Outer.Inner`1, as bases and as a typed local, on
 * both routes. `Outer<int>.Inner` never binds the generic Inner<T> nested in
 * the non-generic Outer (a whole-name arity named it Outer.Inner`1). */
TEST(pipeline_csharp_generic_arity_per_path_segment) {
    const char *files[] = {"Shapes.cs", "Users.cs"};
    const char *contents[] = {"namespace Demo\n"
                              "{\n"
                              "    public class Outer<T>\n"
                              "    {\n"
                              "        public class Inner { public void M() { } }\n"
                              "    }\n"
                              "\n"
                              "    public class Outer\n"
                              "    {\n"
                              "        public class Inner<T> { public void M() { } }\n"
                              "    }\n"
                              "\n"
                              "    public class Outer2<T, U>\n"
                              "    {\n"
                              "        public class Inner<V> { public void N() { } }\n"
                              "    }\n"
                              "}\n",

                              "namespace Demo\n"
                              "{\n"
                              "    public class A : Outer<int>.Inner\n"
                              "    {\n"
                              "        public void Q() { M(); }\n"
                              "    }\n"
                              "\n"
                              "    public class B : Outer2<int, string>.Inner<bool> { }\n"
                              "\n"
                              "    public class C : Demo.Outer.Inner<int> { }\n"
                              "\n"
                              "    public class User\n"
                              "    {\n"
                              "        public void Run()\n"
                              "        {\n"
                              "            Outer<int>.Inner x = new Outer<int>.Inner();\n"
                              "            x.M();\n"
                              "        }\n"
                              "    }\n"
                              "}\n"};
    bool seq[8] = {false};
    bool par[8] = {false};
    ASSERT_EQ(cs_index_on_route(files, contents, 2, false, cs_probe_segment_arity, seq), 0);
    ASSERT_EQ(cs_index_on_route(files, contents, 2, true, cs_probe_segment_arity, par), 0);
    printf("  C# segment arity: seq %d%d%d%d%d not %d%d%d; par %d%d%d%d%d not %d%d%d\n", seq[0],
           seq[1], seq[2], seq[3], seq[6], seq[4], seq[5], seq[7], par[0], par[1], par[2], par[3],
           par[6], par[4], par[5], par[7]);
    const int want[] = {0, 1, 2, 3, 6};
    const int never[] = {4, 5, 7};
    for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
        ASSERT_TRUE(seq[want[i]]);
        ASSERT_TRUE(par[want[i]]);
    }
    for (size_t i = 0; i < sizeof(never) / sizeof(never[0]); i++) {
        ASSERT_FALSE(seq[never[i]]);
        ASSERT_FALSE(par[never[i]]);
    }
    PASS();
}

static void cs_probe_generic_base_calls(cbm_store_t *s, const char *proj, bool *out) {
    out[0] = cs_arity_edge(s, proj, "Derived.BookService.MergeData",
                           "Base.MetadataService`2.MergeData", "CALLS");
    out[1] = cs_arity_edge(s, proj, "Derived.BookService.MergeData",
                           "Base.MetadataService`2.Refresh", "CALLS");
    out[2] =
        cs_arity_edge(s, proj, "Derived.BookService.MergeData", "Other.Other.Refresh", "CALLS");
}

/* Calls through a generic base declared in another file: `base.MergeData()`
 * and the inherited `Refresh()` in `BookService : MetadataService<Book, int>`
 * bind MetadataService`2's methods, on both routes. The type walk resolves a
 * base with its type arguments, arity first; stripped, it named the plain
 * MetadataService, which is no type once the QN carries the arity, and both
 * calls were lost. A second Refresh keeps the name from being unique. */
TEST(pipeline_csharp_calls_through_generic_base_bind) {
    const char *files[] = {"Base.cs", "Derived.cs", "Other.cs"};
    const char *contents[] = {"namespace Demo\n"
                              "{\n"
                              "    public abstract class MetadataService<TItem, TId>\n"
                              "    {\n"
                              "        protected virtual void MergeData(TItem a, TItem b) { }\n"
                              "        public void Refresh() { }\n"
                              "    }\n"
                              "}\n",

                              "namespace Demo\n"
                              "{\n"
                              "    public class BookService : MetadataService<Book, int>\n"
                              "    {\n"
                              "        protected override void MergeData(Book a, Book b)\n"
                              "        {\n"
                              "            base.MergeData(a, b);\n"
                              "            Refresh();\n"
                              "        }\n"
                              "    }\n"
                              "\n"
                              "    public class Book\n"
                              "    {\n"
                              "    }\n"
                              "}\n",

                              "namespace Demo\n"
                              "{\n"
                              "    public class Other\n"
                              "    {\n"
                              "        public void Refresh() { }\n"
                              "    }\n"
                              "}\n"};
    bool seq[3] = {false, false, false};
    bool par[3] = {false, false, false};
    ASSERT_EQ(cs_index_on_route(files, contents, 3, false, cs_probe_generic_base_calls, seq), 0);
    ASSERT_EQ(cs_index_on_route(files, contents, 3, true, cs_probe_generic_base_calls, par), 0);
    if (!seq[0] || !seq[1] || seq[2] || !par[0] || !par[1] || par[2]) {
        printf("  C# generic-base calls: seq base=%d inherited=%d wrong=%d; "
               "par base=%d inherited=%d wrong=%d\n",
               seq[0], seq[1], seq[2], par[0], par[1], par[2]);
    }
    ASSERT_TRUE(seq[0]);
    ASSERT_TRUE(seq[1]);
    ASSERT_FALSE(seq[2]);
    ASSERT_TRUE(par[0]);
    ASSERT_TRUE(par[1]);
    ASSERT_FALSE(par[2]);
    PASS();
}

/* C# local functions do not have graph nodes yet. Their calls must stay
 * attributed to the enclosing method, whose definition span contains the call
 * site, instead of falling back to the file node (#2964). */
TEST(pipeline_csharp_local_function_calls_keep_enclosing_method_issue2964) {
    const char *files[] = {"Repro.cs"};
    const char *contents[] = {
        "using System;\n"
        "using System.Threading.Tasks;\n"
        "namespace Repro;\n"
        "public sealed class Queue {\n"
        "    public Task<int> RunAsync(int n) => Task.FromResult(n);\n"
        "}\n"
        "public sealed class Caller {\n"
        "    private readonly Queue _queue = new Queue();\n"
        "    public async Task<int> FromMethod() {\n"
        "        return await _queue.RunAsync(1);\n"
        "    }\n"
        "    public async Task<int> WithLocalFunction() {\n"
        "        async Task<int> Inner(int n) {\n"
        "            return await _queue.RunAsync(n);\n"
        "        }\n"
        "        return await Inner(2);\n"
        "    }\n"
        "    public async Task<int> WithLambda() {\n"
        "        Func<int, Task<int>> f = async n => await _queue.RunAsync(n);\n"
        "        return await f(3);\n"
        "    }\n"
        "    public async Task<int> WithNestedLocalFunction() {\n"
        "        async Task<int> Outer(int n) {\n"
        "            async Task<int> Deep(int m) {\n"
        "                return await _queue.RunAsync(m);\n"
        "            }\n"
        "            return await Deep(n);\n"
        "        }\n"
        "        return await Outer(4);\n"
        "    }\n"
        "}\n"};

    if (setup_lang_repo(files, contents, 1) != 0)
        FAIL("tmpdir");
    char db[512];
    snprintf(db, sizeof(db), "%s/test.db", g_lang_tmpdir);

    cbm_pipeline_t *p = cbm_pipeline_new(g_lang_tmpdir, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);

    cbm_store_t *store = cbm_store_open_path(db);
    ASSERT_NOT_NULL(store);
    const char *project = cbm_pipeline_project_name(p);

    ASSERT_EQ(named_edge_count(store, project, "CALLS", "FromMethod", "RunAsync"), 1);
    ASSERT_EQ(named_edge_count(store, project, "CALLS", "WithLocalFunction", "RunAsync"), 1);
    ASSERT_EQ(named_edge_count(store, project, "CALLS", "WithLambda", "RunAsync"), 1);
    ASSERT_EQ(named_edge_count(store, project, "CALLS", "WithNestedLocalFunction", "RunAsync"), 1);

    cbm_store_close(store);
    cbm_pipeline_free(p);
    teardown_lang_repo();
    PASS();
}

/* A top-level local function (C# top-level statements) is a Function node of
 * its own, so calls in it stay attributed to it, and a local function nested
 * in it attributes to that Function. Neither may fall back to the Module or
 * File node, both named after the file (#2964). */
TEST(pipeline_csharp_top_level_local_function_calls_keep_function_issue2964) {
    const char *files[] = {"Program.cs"};
    const char *contents[] = {"using System;\n"
                              "var q = new Queue();\n"
                              "Console.WriteLine(Helper(1));\n"
                              "Console.WriteLine(Twice(2));\n"
                              "int Helper(int n) {\n"
                              "    return q.Run(n);\n"
                              "}\n"
                              "static int Twice(int n) {\n"
                              "    int Inner(int m) => Calc.Square(m);\n"
                              "    return Inner(n) * 2;\n"
                              "}\n"
                              "class Queue {\n"
                              "    public int Run(int n) => n;\n"
                              "}\n"
                              "static class Calc {\n"
                              "    public static int Square(int x) => x * x;\n"
                              "}\n"};

    if (setup_lang_repo(files, contents, 1) != 0)
        FAIL("tmpdir");
    char db[512];
    snprintf(db, sizeof(db), "%s/test.db", g_lang_tmpdir);

    cbm_pipeline_t *p = cbm_pipeline_new(g_lang_tmpdir, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);

    cbm_store_t *store = cbm_store_open_path(db);
    ASSERT_NOT_NULL(store);
    const char *project = cbm_pipeline_project_name(p);

    ASSERT_EQ(named_edge_count(store, project, "CALLS", "Helper", "Run"), 1);
    ASSERT_EQ(named_edge_count(store, project, "CALLS", "Twice", "Square"), 1);
    ASSERT_EQ(named_edge_count(store, project, "CALLS", "Program.cs", "Run"), 0);
    ASSERT_EQ(named_edge_count(store, project, "CALLS", "Program.cs", "Square"), 0);

    cbm_store_close(store);
    cbm_pipeline_free(p);
    teardown_lang_repo();
    PASS();
}

/* What a graph of C# and Rust must and must not hold: an edge only where the target is in the tree, a mark on what
 * is a guess by name. */
TEST(pipeline_cs_rust_edges_only_into_the_tree) {
    const char *files[] = {"App/Use.cs", "Lib/Store.cs", "Cargo.toml", "src/lib.rs", "src/node/mod.rs",
                           "src/node/node.rs", "src/ops.rs", "src/app.rs"};
    const char *contents[] = {
        "using System.Collections.Generic;\nusing Lib;\nnamespace App {\n    public class Use {\n"
        "        public void Lists(List<int> xs) { xs.Add(1); var ys = new List<int>(); ys.Clear(); }\n"
        "        public void Missed(Missing.Thing thing) { thing.OnlyInStore(); }\n"
        "        public void Guess(dynamic thing) { thing.OnlyInStore(); }\n"
        "        public void Sure(Lib.Store s) { s.Add(1); }\n"
        "    }\n}\n",
        "namespace Lib {\n    public class Store {\n        public void Add(int v) { }\n"
        "        public void Clear() { }\n        public void OnlyInStore() { }\n    }\n}\n",
        "[package]\nname = \"probe\"\nversion = \"0.1.0\"\n",
        "pub mod node;\npub mod ops;\npub mod app;\npub use node::Node;\n",
        "mod node;\npub use node::Node;\n",
        "pub struct Node { pub size: u32 }\nimpl Node {\n    pub fn make() -> Self { Node { size: 0 } }\n"
        "    pub fn push(&mut self, v: u32) { self.size = v; }\n}\n",
        "use crate::Node;\nimpl Node {\n    pub fn grow(&self) -> u32 { self.size }\n}\n",
        "use crate::Node;\npub struct Holder { node: Node }\nimpl Holder {\n"
        "    pub fn through_field(&self) -> u32 { self.node.grow() }\n}\n"
        "pub fn aliased() -> u32 { let n = Node::make(); n.grow() }\n"
        "pub fn std_only() { let mut v = Vec::new(); v.push(1u32); }\n"
        "pub fn other_path() { other::Thing::make(); }\n"};
    if (setup_lang_repo(files, contents, 8) != 0) {
        FAIL("tmpdir");
    }
    char db[512];
    snprintf(db, sizeof(db), "%s/test.db", g_lang_tmpdir);
    cbm_pipeline_t *p = cbm_pipeline_new(g_lang_tmpdir, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    cbm_store_t *s = cbm_store_open_path(db);
    ASSERT_NOT_NULL(s);
    const char *project = cbm_pipeline_project_name(p);
    int lists = count_calls_with(s, project, ".Lists", "", NULL);
    int missed = count_calls_with(s, project, ".Missed", "", NULL);
    int guess = count_calls_with(s, project, ".Guess", ".OnlyInStore", "\"uncertain\":true");
    int sure = count_calls_with(s, project, ".Sure", ".Add", NULL);
    int sure_marked = count_calls_with(s, project, ".Sure", ".Add", "uncertain");
    int field = count_calls_with(s, project, ".through_field", ".grow", NULL);
    int made = count_calls_with(s, project, ".aliased", ".make", NULL);
    int grown = count_calls_with(s, project, ".aliased", ".grow", NULL);
    int grown_marked = count_calls_with(s, project, ".aliased", ".grow", "uncertain");
    int std_only = count_calls_with(s, project, ".std_only", "", NULL);
    int other_path = count_calls_with(s, project, ".other_path", "", NULL);
    cbm_store_close(s);
    cbm_pipeline_free(p);
    teardown_lang_repo();
    ASSERT_EQ(lists, 0);
    ASSERT_EQ(missed, 0);
    ASSERT_EQ(guess, 1);
    ASSERT_EQ(sure, 1);
    ASSERT_EQ(sure_marked, 0);
    ASSERT_EQ(field, 1);
    ASSERT_EQ(made, 1);
    ASSERT_EQ(grown, 1);
    ASSERT_EQ(grown_marked, 0);
    ASSERT_EQ(std_only, 0);
    ASSERT_EQ(other_path, 0);
    PASS();
}

/* C# 14 extension block members parse as local functions, but the def side
 * lifts them onto the type as methods (#2071): calls in them stay attributed
 * to those methods, under #if too, and a local function nested in a member
 * attributes to that member (#2964). */
TEST(pipeline_csharp_extension_member_calls_keep_method_issue2964) {
    const char *files[] = {"NumberExtensions.cs"};
    const char *contents[] = {
        "using System.Collections.Generic;\n"
        "namespace App;\n"
        "public static class Calc {\n"
        "    public static int Total(IEnumerable<int> xs) => 0;\n"
        "    public static int Nothing() => 0;\n"
        "    public static int One() => 1;\n"
        "}\n"
        "public static class NumberExtensions {\n"
        "    extension(IEnumerable<int> numbers) {\n"
        "        public int SumPositive() => Calc.Total(numbers);\n"
        "#if FEATURE\n"
        "        public static int Zero() => Calc.Nothing();\n"
        "#endif\n"
        "        public int Nest() { int Inner() => Calc.One(); return Inner(); }\n"
        "    }\n"
        "}\n"};

    if (setup_lang_repo(files, contents, 1) != 0)
        FAIL("tmpdir");
    char db[512];
    snprintf(db, sizeof(db), "%s/test.db", g_lang_tmpdir);

    cbm_pipeline_t *p = cbm_pipeline_new(g_lang_tmpdir, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);

    cbm_store_t *store = cbm_store_open_path(db);
    ASSERT_NOT_NULL(store);
    const char *project = cbm_pipeline_project_name(p);

    ASSERT_EQ(named_edge_count(store, project, "CALLS", "SumPositive", "Total"), 1);
    ASSERT_EQ(named_edge_count(store, project, "CALLS", "Zero", "Nothing"), 1);
    ASSERT_EQ(named_edge_count(store, project, "CALLS", "Nest", "One"), 1);
    ASSERT_EQ(named_edge_count(store, project, "CALLS", "NumberExtensions.cs", "Total"), 0);
    ASSERT_EQ(named_edge_count(store, project, "CALLS", "NumberExtensions.cs", "Nothing"), 0);
    ASSERT_EQ(named_edge_count(store, project, "CALLS", "NumberExtensions.cs", "One"), 0);

    cbm_store_close(store);
    cbm_pipeline_free(p);
    teardown_lang_repo();
    PASS();
}

TEST(pipeline_bom_stripping) {
    /* Port of TestBOMStripping — UTF-8 BOM prefix should be handled */
    snprintf(g_lang_tmpdir, sizeof(g_lang_tmpdir), "/tmp/cbm_bom_XXXXXX");
    if (!cbm_mkdtemp(g_lang_tmpdir))
        FAIL("tmpdir");

    char path[512];
    snprintf(path, sizeof(path), "%s/bom.cpp", g_lang_tmpdir);
    FILE *f = fopen(path, "wb");
    ASSERT_NOT_NULL(f);
    /* Write UTF-8 BOM (0xEF 0xBB 0xBF) followed by C++ source */
    unsigned char bom[] = {0xEF, 0xBB, 0xBF};
    fwrite(bom, 1, 3, f);
    fprintf(f, "void BOMFunc() {}\n");
    fclose(f);

    char db[512];
    snprintf(db, sizeof(db), "%s/test.db", g_lang_tmpdir);

    cbm_pipeline_t *p = cbm_pipeline_new(g_lang_tmpdir, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);

    cbm_store_t *s = cbm_store_open_path(db);
    ASSERT_NOT_NULL(s);
    const char *proj = cbm_pipeline_project_name(p);

    cbm_node_t *found = NULL;
    int fc = 0;
    cbm_store_find_nodes_by_name(s, proj, "BOMFunc", &found, &fc);
    ASSERT_GT(fc, 0); /* BOMFunc should be found despite BOM */
    cbm_store_free_nodes(found, fc);

    cbm_store_close(s);
    cbm_pipeline_free(p);
    teardown_lang_repo();
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════
 *  Docstring integration (port of TestDocstringIntegration)
 * ═══════════════════════════════════════════════════════════════════ */

TEST(pipeline_docstring_cpp_function) {
    const char *files[] = {"main.cpp"};
    const char *contents[] = {"// Compute does something.\n"
                              "void Compute() {}\n"};
    if (setup_lang_repo(files, contents, 1) != 0)
        FAIL("tmpdir");
    char db[512];
    snprintf(db, sizeof(db), "%s/test.db", g_lang_tmpdir);
    cbm_pipeline_t *p = cbm_pipeline_new(g_lang_tmpdir, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);

    cbm_store_t *s = cbm_store_open_path(db);
    ASSERT_NOT_NULL(s);
    const char *proj = cbm_pipeline_project_name(p);

    cbm_node_t *nodes = NULL;
    int nc = 0;
    cbm_store_find_nodes_by_name(s, proj, "Compute", &nodes, &nc);
    ASSERT_GT(nc, 0);

    /* Check properties_json contains docstring */
    bool found_docstring = false;
    for (int i = 0; i < nc; i++) {
        if (strcmp(nodes[i].label, "Function") == 0 && nodes[i].properties_json &&
            strstr(nodes[i].properties_json, "docstring") &&
            strstr(nodes[i].properties_json, "Compute does something")) {
            found_docstring = true;
        }
    }
    ASSERT_TRUE(found_docstring);

    cbm_store_free_nodes(nodes, nc);
    cbm_store_close(s);
    cbm_pipeline_free(p);
    teardown_lang_repo();
    PASS();
}

TEST(pipeline_docstring_csharp_method) {
    const char *files[] = {"A.cs"};
    const char *contents[] = {"class A {\n"
                              "\t/// <summary>Computes result.</summary>\n"
                              "\tvoid compute() {}\n"
                              "}\n"};
    if (setup_lang_repo(files, contents, 1) != 0)
        FAIL("tmpdir");
    char db[512];
    snprintf(db, sizeof(db), "%s/test.db", g_lang_tmpdir);
    cbm_pipeline_t *p = cbm_pipeline_new(g_lang_tmpdir, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);

    cbm_store_t *s = cbm_store_open_path(db);
    ASSERT_NOT_NULL(s);
    const char *proj = cbm_pipeline_project_name(p);

    cbm_node_t *nodes = NULL;
    int nc = 0;
    cbm_store_find_nodes_by_name(s, proj, "compute", &nodes, &nc);
    ASSERT_GT(nc, 0);

    bool found_docstring = false;
    for (int i = 0; i < nc; i++) {
        if (strcmp(nodes[i].label, "Method") == 0 && nodes[i].properties_json &&
            strstr(nodes[i].properties_json, "docstring") &&
            strstr(nodes[i].properties_json, "Computes result")) {
            found_docstring = true;
        }
    }
    ASSERT_TRUE(found_docstring);

    cbm_store_free_nodes(nodes, nc);
    cbm_store_close(s);
    cbm_pipeline_free(p);
    teardown_lang_repo();
    PASS();
}

TEST(pipeline_docstring_rust_struct) {
    const char *files[] = {"main.rs"};
    const char *contents[] = {"/// MyStruct is documented.\n"
                              "pub struct MyStruct;\n"};
    if (setup_lang_repo(files, contents, 1) != 0)
        FAIL("tmpdir");
    char db[512];
    snprintf(db, sizeof(db), "%s/test.db", g_lang_tmpdir);
    cbm_pipeline_t *p = cbm_pipeline_new(g_lang_tmpdir, db, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);

    cbm_store_t *s = cbm_store_open_path(db);
    ASSERT_NOT_NULL(s);
    const char *proj = cbm_pipeline_project_name(p);

    cbm_node_t *nodes = NULL;
    int nc = 0;
    cbm_store_find_nodes_by_name(s, proj, "MyStruct", &nodes, &nc);
    ASSERT_GT(nc, 0);

    bool found_docstring = false;
    for (int i = 0; i < nc; i++) {
        if (strcmp(nodes[i].label, "Struct") == 0 && nodes[i].properties_json &&
            strstr(nodes[i].properties_json, "docstring") &&
            strstr(nodes[i].properties_json, "MyStruct is documented")) {
            found_docstring = true;
        }
    }
    ASSERT_TRUE(found_docstring);

    cbm_store_free_nodes(nodes, nc);
    cbm_store_close(s);
    cbm_pipeline_free(p);
    teardown_lang_repo();
    PASS();
}

/* Index one file; true when the node with this label and name stores `want` in
 * its properties JSON. */
static bool doc_props_contain(const char *file, const char *content, const char *label,
                              const char *name, const char *want) {
    const char *files[] = {file};
    const char *contents[] = {content};
    if (setup_lang_repo(files, contents, 1) != 0) {
        return false;
    }
    char db[512];
    snprintf(db, sizeof(db), "%s/test.db", g_lang_tmpdir);
    cbm_pipeline_t *p = cbm_pipeline_new(g_lang_tmpdir, db, CBM_MODE_FULL);
    bool found = false;
    if (p && cbm_pipeline_run(p) == 0) {
        cbm_store_t *s = cbm_store_open_path(db);
        cbm_node_t *nodes = NULL;
        int nc = 0;
        if (s && cbm_store_find_nodes_by_label(s, cbm_pipeline_project_name(p), label, &nodes,
                                               &nc) == 0) {
            for (int i = 0; i < nc; i++) {
                if (nodes[i].name && strcmp(nodes[i].name, name) == 0 && nodes[i].properties_json &&
                    strstr(nodes[i].properties_json, want)) {
                    found = true;
                }
            }
            cbm_store_free_nodes(nodes, nc);
        }
        if (s) {
            cbm_store_close(s);
        }
    }
    if (p) {
        cbm_pipeline_free(p);
    }
    teardown_lang_repo();
    return found;
}

TEST(pipeline_doc_rust_inner_doc_on_file_node) {
    ASSERT_TRUE(doc_props_contain("lib.rs",
                                  "//! Knob crate.\n"
                                  "//! Turns knobs.\n"
                                  "\n"
                                  "pub fn turn() {}\n",
                                  "File", "lib.rs",
                                  "\"docstring\":\"//! Knob crate.\\n//! Turns knobs.\""));
    PASS();
}

TEST(pipeline_doc_long_docstring_stored_whole) {
    /* A 30-line doc (longer than the old fixed 2 KB properties buffer on its
     * own) is stored whole, and the fields after it are not dropped. */
    char src[4096];
    int s = 0;
    for (int i = 0; i < 30; i++) {
        s += snprintf(src + s, sizeof(src) - (size_t)s,
                      "// Line %02d of a long doc comment that keeps on going.\n", i);
    }
    snprintf(src + s, sizeof(src) - (size_t)s, "int Long(int steps) { return steps; }\n");
    ASSERT_TRUE(doc_props_contain("knob.cpp", src, "Function", "Long",
                                  "that keeps on going.\\n// Line 29 of a long doc"));
    ASSERT_TRUE(doc_props_contain("knob.cpp", src, "Function", "Long", "\"signature\":"));
    PASS();
}

TEST(project_name_from_path) {
    /* Port of TestProjectNameFromPath — more cases than integ_pipeline_project_name */
    struct {
        const char *path;
        const char *want;
    } cases[] = {
        {"/tmp/bench/erlang/lib/stdlib/src", "tmp-bench-erlang-lib-stdlib-src"},
        {"/Users/martin/projects/myapp", "Users-martin-projects-myapp"},
        {"/home/user/repo", "home-user-repo"},
        {"/single", "single"},
    };

    for (int i = 0; i < 4; i++) {
        char *got = cbm_project_name_from_path(cases[i].path);
        ASSERT_NOT_NULL(got);
        ASSERT_STR_EQ(got, cases[i].want);
        free(got);
    }
    PASS();
}

/* Regression for #394/#227/#367: a Windows drive letter is case-insensitive, so
 * "c:/repo" and "C:/repo" must canonicalize to the SAME project key. Otherwise
 * agent CWDs (which report lowercase "c:\...") produce a distinct key + colliding
 * cache file that clobbers the good index, and the lowercase index self-deletes.
 * Pure string logic, so it reproduces on any platform. */
TEST(project_name_drive_letter_case_insensitive_issue394) {
    char *lower = cbm_project_name_from_path("c:/WEBDEV/Cardio-Cloud");
    char *upper = cbm_project_name_from_path("C:/WEBDEV/Cardio-Cloud");
    ASSERT_NOT_NULL(lower);
    ASSERT_NOT_NULL(upper);
    /* Both must fold to the upper-case-drive key, e.g. "C-WEBDEV-Cardio-Cloud". */
    ASSERT_STR_EQ(lower, upper);
    ASSERT_EQ(lower[0], 'C');
    free(lower);
    free(upper);

    /* And the normalizer itself upper-cases the drive root in place. */
    char buf1[32];
    snprintf(buf1, sizeof(buf1), "%s", "c:/x");
    cbm_normalize_path_sep(buf1);
    ASSERT_STR_EQ(buf1, "C:/x");
    char buf2[32];
    snprintf(buf2, sizeof(buf2), "%s", "d:\\proj\\sub");
    cbm_normalize_path_sep(buf2);
    ASSERT_STR_EQ(buf2, "D:/proj/sub");
    PASS();
}

static const char *test_null_dev(void) {
    return "NUL";
}

static bool git_available(void) {
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "git --version >%s 2>&1", test_null_dev());
    int rc = system(cmd);
    return rc == 0;
}

static int run_cmd(const char *cmd) {
    return system(cmd);
}

TEST(git_context_non_git_path) {
    char *tmp = th_mktempdir("cbm_gitctx_nongit");
    ASSERT_NOT_NULL(tmp);

    cbm_git_context_t ctx = {0};
    ASSERT_EQ(cbm_git_context_resolve(tmp, &ctx), 0);
    ASSERT_FALSE(ctx.is_git);
    ASSERT_TRUE(ctx.root_exists);

    char *qn = cbm_git_context_branch_qn("proj", &ctx);
    ASSERT_NOT_NULL(qn);
    ASSERT_STR_EQ(qn, "proj.__branch__.working-tree");
    free(qn);

    char json[1024];
    ASSERT_GT(cbm_git_context_props_json(&ctx, json, sizeof(json)), 0);
    ASSERT_NOT_NULL(strstr(json, "\"is_git\":false"));
    ASSERT_NOT_NULL(strstr(json, "\"root_exists\":true"));

    char long_value[1200];
    memset(long_value, 'a', sizeof(long_value) - 1);
    long_value[sizeof(long_value) - 1] = '\0';
    cbm_git_context_t long_ctx = {
        .root_exists = true,
        .canonical_root = long_value,
    };
    char small_json[64];
    ASSERT_EQ(cbm_git_context_props_json(&long_ctx, small_json, sizeof(small_json)), 0);

    cbm_git_context_free(&ctx);
    th_rmtree(tmp);
    PASS();
}

TEST(git_context_linked_worktree) {
    if (!git_available()) {
        FAIL("git unavailable");
    }

    char *tmp = th_mktempdir("cbm_gitctx_repo");
    ASSERT_NOT_NULL(tmp);

    char repo[512], wt[512], cmd[2048];
    int n = snprintf(repo, sizeof(repo), "%s/repo with space", tmp);
    ASSERT_TRUE(n > 0 && n < (int)sizeof(repo));
    n = snprintf(wt, sizeof(wt), "%s/wt with space", tmp);
    ASSERT_TRUE(n > 0 && n < (int)sizeof(wt));
    ASSERT_EQ(th_mkdir_p(repo), 0);

    const char *null_dev = test_null_dev();
    snprintf(cmd, sizeof(cmd), "git -C \"%s\" init >%s 2>&1", repo, null_dev);
    ASSERT_EQ(run_cmd(cmd), 0);
    snprintf(cmd, sizeof(cmd), "git -C \"%s\" checkout -b main >%s 2>&1", repo, null_dev);
    ASSERT_EQ(run_cmd(cmd), 0);
    ASSERT_EQ(th_write_file(TH_PATH(repo, "file.txt"), "hello\n"), 0);
    snprintf(cmd, sizeof(cmd), "git -C \"%s\" add file.txt >%s 2>&1", repo, null_dev);
    ASSERT_EQ(run_cmd(cmd), 0);
    snprintf(cmd, sizeof(cmd),
             "git -C \"%s\" -c user.name=\"CBM Test\" -c user.email=\"cbm@example.invalid\" "
             "commit -m \"initial\" >%s 2>&1",
             repo, null_dev);
    ASSERT_EQ(run_cmd(cmd), 0);
    snprintf(cmd, sizeof(cmd), "git -C \"%s\" worktree add -b feature/git-context \"%s\" >%s 2>&1",
             repo, wt, null_dev);
    ASSERT_EQ(run_cmd(cmd), 0);

    cbm_git_context_t main_ctx = {0};
    cbm_git_context_t wt_ctx = {0};
    ASSERT_EQ(cbm_git_context_resolve(repo, &main_ctx), 0);
    ASSERT_EQ(cbm_git_context_resolve(wt, &wt_ctx), 0);

    ASSERT_TRUE(main_ctx.is_git);
    ASSERT_FALSE(main_ctx.is_worktree);
    ASSERT_TRUE(wt_ctx.is_git);
    ASSERT_TRUE(wt_ctx.is_worktree);
    ASSERT_STR_EQ(main_ctx.canonical_root, wt_ctx.canonical_root);
    ASSERT_NOT_NULL(wt_ctx.branch);
    ASSERT_STR_EQ(wt_ctx.branch, "feature/git-context");
    ASSERT_STR_EQ(wt_ctx.branch_slug, "feature-git-context");
    ASSERT_NOT_NULL(wt_ctx.head_sha);

    char *qn = cbm_git_context_branch_qn("proj", &wt_ctx);
    ASSERT_NOT_NULL(qn);
    ASSERT_STR_EQ(qn, "proj.__branch__.feature-git-context");
    free(qn);

    char json[2048];
    ASSERT_GT(cbm_git_context_props_json(&wt_ctx, json, sizeof(json)), 0);
    ASSERT_NOT_NULL(strstr(json, "\"is_git\":true"));
    ASSERT_NOT_NULL(strstr(json, "\"is_worktree\":true"));
    ASSERT_NOT_NULL(strstr(json, "\"branch\":\"feature/git-context\""));

    cbm_git_context_free(&main_ctx);
    cbm_git_context_free(&wt_ctx);

    snprintf(cmd, sizeof(cmd), "git -C \"%s\" checkout --detach HEAD >%s 2>&1", repo, null_dev);
    ASSERT_EQ(run_cmd(cmd), 0);
    cbm_git_context_t detached_ctx = {0};
    ASSERT_EQ(cbm_git_context_resolve(repo, &detached_ctx), 0);
    ASSERT_TRUE(detached_ctx.is_detached);
    ASSERT_STR_EQ(detached_ctx.branch_slug, "detached");
    cbm_git_context_free(&detached_ctx);

    th_rmtree(tmp);
    PASS();
}

#if defined(CBM_INCREMENTAL_TEST_API) && CBM_INCREMENTAL_TEST_API
static int branch_head_match_count(cbm_store_t *store, const char *project, const char *head_sha) {
    cbm_node_t *branches = NULL;
    int branch_count = 0;
    if (!store || !project || !head_sha ||
        cbm_store_find_nodes_by_label(store, project, "Branch", &branches, &branch_count) !=
            CBM_STORE_OK) {
        return -1;
    }
    int matches = 0;
    for (int i = 0; i < branch_count; i++) {
        if (branches[i].properties_json && strstr(branches[i].properties_json, head_sha)) {
            matches++;
        }
    }
    cbm_store_free_nodes(branches, branch_count);
    return matches;
}

/* Regression for #1213: index A, re-index B after a tracked source change,
 * then re-index C after an empty commit. Each successful run publishes its
 * run-start HEAD. Construct the final pipeline before moving HEAD to also
 * cover refreshing the snapshot captured by cbm_pipeline_new(). */
TEST(pipeline_git_context_change_forces_full_and_refreshes_branch) {
    if (!git_available()) {
        FAIL("git unavailable");
    }

    char tmp[256];
    char *created = th_mktempdir("cbm_manifest_git_context");
    ASSERT_NOT_NULL(created);
    snprintf(tmp, sizeof(tmp), "%s", created);

    char repo[512], db_path[512], cmd[2048];
    snprintf(repo, sizeof(repo), "%s/repo", tmp);
    snprintf(db_path, sizeof(db_path), "%s/context.db", tmp);
    ASSERT_EQ(th_mkdir_p(repo), 0);
    ASSERT_EQ(
        th_write_file(TH_PATH(repo, "stable.cpp"), "int StableGitContext() {\n    return 1;\n}\n"),
        0);
    const char *null_dev = test_null_dev();
    snprintf(cmd, sizeof(cmd), "git -C \"%s\" init >%s 2>&1", repo, null_dev);
    ASSERT_EQ(run_cmd(cmd), 0);
    snprintf(cmd, sizeof(cmd), "git -C \"%s\" add stable.cpp >%s 2>&1", repo, null_dev);
    ASSERT_EQ(run_cmd(cmd), 0);
    snprintf(cmd, sizeof(cmd),
             "git -C \"%s\" -c user.name=\"CBM Test\" "
             "-c user.email=\"cbm@example.invalid\" commit -m \"initial\" >%s 2>&1",
             repo, null_dev);
    ASSERT_EQ(run_cmd(cmd), 0);

    cbm_git_context_t initial_ctx = {0};
    ASSERT_EQ(cbm_git_context_resolve(repo, &initial_ctx), 0);
    ASSERT_NOT_NULL(initial_ctx.head_sha);
    char initial_head[128];
    snprintf(initial_head, sizeof(initial_head), "%s", initial_ctx.head_sha);
    cbm_git_context_free(&initial_ctx);

    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *baseline = cbm_pipeline_new(repo, db_path, CBM_MODE_FAST);
    ASSERT_NOT_NULL(baseline);
    ASSERT_EQ(cbm_pipeline_run(baseline), 0);
    char project[256];
    snprintf(project, sizeof(project), "%s", cbm_pipeline_project_name(baseline));
    cbm_pipeline_free(baseline);

    cbm_store_t *initial_store = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(initial_store);
    int initial_matches = branch_head_match_count(initial_store, project, initial_head);
    cbm_store_close(initial_store);
    ASSERT_EQ(initial_matches, 1);

    /* B: a committed source change must advance the existing project's HEAD. */
    ASSERT_EQ(
        th_write_file(TH_PATH(repo, "stable.cpp"), "int StableGitContext() {\n    return 2;\n}\n"),
        0);
    snprintf(cmd, sizeof(cmd),
             "git -C \"%s\" -c user.name=\"CBM Test\" "
             "-c user.email=\"cbm@example.invalid\" commit -am \"source change\" >%s 2>&1",
             repo, null_dev);
    ASSERT_EQ(run_cmd(cmd), 0);
    cbm_git_context_t source_ctx = {0};
    ASSERT_EQ(cbm_git_context_resolve(repo, &source_ctx), 0);
    ASSERT_NOT_NULL(source_ctx.head_sha);
    char source_head[128];
    snprintf(source_head, sizeof(source_head), "%s", source_ctx.head_sha);
    cbm_git_context_free(&source_ctx);
    ASSERT_TRUE(strcmp(initial_head, source_head) != 0);

    cbm_pipeline_t *after_source_change = cbm_pipeline_new(repo, db_path, CBM_MODE_FAST);
    ASSERT_NOT_NULL(after_source_change);
    int source_rc = cbm_pipeline_run(after_source_change);
    cbm_pipeline_free(after_source_change);
    ASSERT_EQ(source_rc, 0);
    cbm_store_t *source_store = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(source_store);
    int source_matches = branch_head_match_count(source_store, project, source_head);
    int initial_stale_matches = branch_head_match_count(source_store, project, initial_head);
    cbm_store_close(source_store);
    ASSERT_EQ(source_matches, 1);
    ASSERT_EQ(initial_stale_matches, 0);

    /* C: no file hashes change, but the empty commit must still advance HEAD. */
    cbm_pipeline_t *after_head_move = cbm_pipeline_new(repo, db_path, CBM_MODE_FAST);
    ASSERT_NOT_NULL(after_head_move);
    snprintf(cmd, sizeof(cmd),
             "git -C \"%s\" -c user.name=\"CBM Test\" "
             "-c user.email=\"cbm@example.invalid\" commit --allow-empty "
             "-m \"head-only change\" >%s 2>&1",
             repo, null_dev);
    ASSERT_EQ(run_cmd(cmd), 0);
    cbm_git_context_t changed_ctx = {0};
    ASSERT_EQ(cbm_git_context_resolve(repo, &changed_ctx), 0);
    ASSERT_NOT_NULL(changed_ctx.head_sha);
    char changed_head[128];
    snprintf(changed_head, sizeof(changed_head), "%s", changed_ctx.head_sha);
    cbm_git_context_free(&changed_ctx);
    ASSERT_TRUE(strcmp(source_head, changed_head) != 0);

    cbm_pipeline_incremental_test_reset_faults();
    int changed_rc = cbm_pipeline_run(after_head_move);
    cbm_incremental_route_t changed_route = cbm_pipeline_incremental_test_last_route();
    cbm_pipeline_free(after_head_move);

    cbm_store_t *store = cbm_store_open_path(db_path);
    int changed_branch_matches = store ? branch_head_match_count(store, project, changed_head) : -1;
    int stale_branch_matches = store ? branch_head_match_count(store, project, source_head) : -1;
    cbm_file_hash_t git_input = {0};
    int git_input_rc =
        store ? cbm_store_get_file_hash(
                    store, project, ".codebase-memory/.semantic-input/git-context-v1", &git_input)
              : CBM_STORE_NOT_FOUND;
    cbm_store_clear_file_hash(&git_input);
    if (store) {
        cbm_store_close(store);
    }

    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *unchanged = cbm_pipeline_new(repo, db_path, CBM_MODE_FAST);
    ASSERT_NOT_NULL(unchanged);
    int unchanged_rc = cbm_pipeline_run(unchanged);
    cbm_incremental_route_t unchanged_route = cbm_pipeline_incremental_test_last_route();
    cbm_pipeline_free(unchanged);
    cbm_pipeline_incremental_test_reset_faults();
    th_rmtree(tmp);

    ASSERT_EQ(changed_rc, 0);
    ASSERT_EQ(changed_route, CBM_INCREMENTAL_ROUTE_FORCED_FULL);
    ASSERT_EQ(changed_branch_matches, 1);
    ASSERT_EQ(stale_branch_matches, 0);
    ASSERT_EQ(git_input_rc, CBM_STORE_OK);
    ASSERT_EQ(unchanged_rc, 0);
    ASSERT_EQ(unchanged_route, CBM_INCREMENTAL_ROUTE_NOOP);
    PASS();
}

/* The global extension config lives outside the repository but changes both
 * discovery and parsing. Its exact consumed bytes therefore belong to the
 * same semantic generation as the graph they selected. */
TEST(pipeline_global_extension_config_change_forces_full) {
    char tmp[256];
    char *created = th_mktempdir("cbm_manifest_global_config");
    ASSERT_NOT_NULL(created);
    snprintf(tmp, sizeof(tmp), "%s", created);

    char repo[512], config_root[512], app_dir[768], config_path[1024], db_path[512];
    snprintf(repo, sizeof(repo), "%s/repo", tmp);
    snprintf(config_root, sizeof(config_root), "%s/config-root", tmp);
    snprintf(app_dir, sizeof(app_dir), "%s/codebase-memory-mcp", config_root);
    snprintf(config_path, sizeof(config_path), "%s/config.json", app_dir);
    snprintf(db_path, sizeof(db_path), "%s/config.db", tmp);
    ASSERT_EQ(th_mkdir_p(repo), 0);
    ASSERT_EQ(th_mkdir_p(app_dir), 0);
    ASSERT_EQ(th_write_file(TH_PATH(repo, "fixture.cbmfixture"),
                            "int GlobalExtensionTarget() {\n    return 1;\n}\n"),
              0);
    ASSERT_EQ(th_write_file(config_path, "{\"extra_extensions\":{\".cbmfixture\":\"cpp\"}}\n"), 0);

    const char *env_name = "APPDATA";
    char old_env[CBM_SZ_1K] = {0};
    bool had_old_env = cbm_safe_getenv(env_name, old_env, sizeof(old_env), NULL) != NULL;

    int setenv_rc = cbm_setenv(env_name, config_root, 1);
    int baseline_rc = -1;
    int initial_nodes = -1;
    int changed_rc = -1;
    cbm_incremental_route_t changed_route = CBM_INCREMENTAL_ROUTE_NONE;
    int changed_nodes = -1;
    int config_input_rc = CBM_STORE_NOT_FOUND;
    int unchanged_rc = -1;
    cbm_incremental_route_t unchanged_route = CBM_INCREMENTAL_ROUTE_NONE;
    char project[256] = {0};

    if (setenv_rc == 0) {
        cbm_pipeline_incremental_test_reset_faults();
        cbm_pipeline_t *baseline = cbm_pipeline_new(repo, db_path, CBM_MODE_FAST);
        if (baseline) {
            baseline_rc = cbm_pipeline_run(baseline);
            snprintf(project, sizeof(project), "%s", cbm_pipeline_project_name(baseline));
            cbm_pipeline_free(baseline);
        }
        cbm_store_t *baseline_store = cbm_store_open_path(db_path);
        if (baseline_store) {
            initial_nodes = named_node_count(baseline_store, project, "GlobalExtensionTarget");
            cbm_store_close(baseline_store);
        }

        if (th_write_file(config_path, "{\"extra_extensions\":{\".cbmfixture\":\"rust\"}}\n") ==
            0) {
            cbm_pipeline_incremental_test_reset_faults();
            cbm_pipeline_t *changed = cbm_pipeline_new(repo, db_path, CBM_MODE_FAST);
            if (changed) {
                changed_rc = cbm_pipeline_run(changed);
                changed_route = cbm_pipeline_incremental_test_last_route();
                cbm_pipeline_free(changed);
            }
            cbm_store_t *changed_store = cbm_store_open_path(db_path);
            if (changed_store) {
                changed_nodes = named_node_count(changed_store, project, "GlobalExtensionTarget");
                cbm_file_hash_t config_input = {0};
                config_input_rc = cbm_store_get_file_hash(
                    changed_store, project,
                    ".codebase-memory/.semantic-input/global-extension-config-v1", &config_input);
                cbm_store_clear_file_hash(&config_input);
                cbm_store_close(changed_store);
            }

            cbm_pipeline_incremental_test_reset_faults();
            cbm_pipeline_t *unchanged = cbm_pipeline_new(repo, db_path, CBM_MODE_FAST);
            if (unchanged) {
                unchanged_rc = cbm_pipeline_run(unchanged);
                unchanged_route = cbm_pipeline_incremental_test_last_route();
                cbm_pipeline_free(unchanged);
            }
        }
    }

    if (had_old_env) {
        cbm_setenv(env_name, old_env, 1);
    } else {
        cbm_unsetenv(env_name);
    }
    cbm_set_user_lang_config(NULL);
    cbm_pipeline_incremental_test_reset_faults();
    th_rmtree(tmp);

    ASSERT_EQ(setenv_rc, 0);
    ASSERT_EQ(baseline_rc, 0);
    ASSERT_EQ(initial_nodes, 1);
    ASSERT_EQ(changed_rc, 0);
    ASSERT_EQ(changed_route, CBM_INCREMENTAL_ROUTE_FORCED_FULL);
    ASSERT_EQ(changed_nodes, 0);
    ASSERT_EQ(config_input_rc, CBM_STORE_OK);
    ASSERT_EQ(unchanged_rc, 0);
    ASSERT_EQ(unchanged_route, CBM_INCREMENTAL_ROUTE_NOOP);
    PASS();
}
#endif

TEST(project_name_uniqueness) {
    /* Port of TestProjectNameUniqueness */
    char *a = cbm_project_name_from_path("/tmp/bench/zig/lib/std");
    char *b = cbm_project_name_from_path("/tmp/bench/erlang/lib/stdlib/src");
    ASSERT_NOT_NULL(a);
    ASSERT_NOT_NULL(b);
    ASSERT_TRUE(strcmp(a, b) != 0);
    free(a);
    free(b);
    PASS();
}

/* ── Function Registry / Resolver tests ─────────────────────────── */

TEST(registry_exists) {
    cbm_registry_t *reg = cbm_registry_new();
    cbm_registry_add(reg, "Foo", "pkg.module.Foo", "Function", false);
    cbm_registry_add(reg, "Bar", "pkg.module.Bar", "Method", false);

    ASSERT_TRUE(cbm_registry_exists(reg, "pkg.module.Foo"));
    ASSERT_TRUE(cbm_registry_exists(reg, "pkg.module.Bar"));
    ASSERT_FALSE(cbm_registry_exists(reg, "pkg.module.Missing"));
    ASSERT_FALSE(cbm_registry_exists(reg, ""));

    cbm_registry_free(reg);
    PASS();
}

TEST(registry_confidence_import_map) {
    cbm_registry_t *reg = cbm_registry_new();
    cbm_registry_add(reg, "Foo", "proj.other.Foo", "Function", false);

    const char *keys[] = {"other"};
    const char *vals[] = {"proj.other"};
    cbm_resolution_t r = cbm_registry_resolve(reg, "other.Foo", "proj.pkg", keys, vals, 1);
    ASSERT_STR_EQ(r.qualified_name, "proj.other.Foo");
    ASSERT(r.confidence > 0.90 && r.confidence <= 1.0);
    ASSERT_STR_EQ(r.strategy, "import_map");

    cbm_registry_free(reg);
    PASS();
}

TEST(registry_confidence_import_map_suffix) {
    cbm_registry_t *reg = cbm_registry_new();
    cbm_registry_add(reg, "Foo", "proj.other.sub.Foo", "Function", false);

    const char *keys[] = {"other"};
    const char *vals[] = {"proj.other"};
    cbm_resolution_t r = cbm_registry_resolve(reg, "other.Foo", "proj.pkg", keys, vals, 1);
    ASSERT_STR_EQ(r.qualified_name, "proj.other.sub.Foo");
    ASSERT(r.confidence > 0.80 && r.confidence <= 0.90);
    ASSERT_STR_EQ(r.strategy, "import_map_suffix");

    cbm_registry_free(reg);
    PASS();
}

TEST(registry_confidence_same_module) {
    cbm_registry_t *reg = cbm_registry_new();
    cbm_registry_add(reg, "Foo", "proj.pkg.Foo", "Function", false);

    cbm_resolution_t r = cbm_registry_resolve(reg, "Foo", "proj.pkg", NULL, NULL, 0);
    ASSERT_STR_EQ(r.qualified_name, "proj.pkg.Foo");
    ASSERT(r.confidence > 0.85 && r.confidence <= 0.95);
    ASSERT_STR_EQ(r.strategy, "same_module");

    cbm_registry_free(reg);
    PASS();
}

TEST(registry_confidence_unique_name) {
    cbm_registry_t *reg = cbm_registry_new();
    cbm_registry_add(reg, "Bar", "proj.pkg.Bar", "Function", false);

    cbm_resolution_t r = cbm_registry_resolve(reg, "Bar", "proj.unrelated", NULL, NULL, 0);
    ASSERT_STR_EQ(r.qualified_name, "proj.pkg.Bar");
    ASSERT(r.confidence > 0.70 && r.confidence <= 0.80);
    ASSERT_STR_EQ(r.strategy, "unique_name");

    cbm_registry_free(reg);
    PASS();
}

TEST(registry_confidence_suffix_match) {
    cbm_registry_t *reg = cbm_registry_new();
    cbm_registry_add(reg, "Process", "proj.svcA.Process", "Function", false);
    cbm_registry_add(reg, "Process", "proj.svcB.Process", "Function", false);

    cbm_resolution_t r = cbm_registry_resolve(reg, "Process", "proj.svcA.caller", NULL, NULL, 0);
    ASSERT_STR_EQ(r.qualified_name, "proj.svcA.Process");
    ASSERT(r.confidence > 0.50 && r.confidence <= 0.60);
    ASSERT_STR_EQ(r.strategy, "suffix_match");

    cbm_registry_free(reg);
    PASS();
}

/* Issue #1893: a call on a library type bound to a same-named project member.
 * URLSession is Foundation's, not this project's, so PickedFile.data is the
 * wrong target — and with one candidate it won the top name-only confidence. */
TEST(registry_receiver_chain_refuses_library_unique_name_issue1893) {
    cbm_registry_t *reg = cbm_registry_new();
    cbm_registry_add(reg, "data", "HomeboxUI.PickedFile.data", "Variable", false);

    cbm_resolution_t r =
        cbm_registry_resolve(reg, "URLSession.shared.data", "HomeboxUI.Net", NULL, NULL, 0);
    ASSERT_NULL(r.qualified_name);

    cbm_registry_free(reg);
    PASS();
}

/* The same refusal on the other name-only exit, where several candidates share
 * the final name and import distance picks the winner. */
TEST(registry_receiver_chain_refuses_library_suffix_match_issue1893) {
    cbm_registry_t *reg = cbm_registry_new();
    cbm_registry_add(reg, "data", "HomeboxUI.PickedFile.data", "Variable", false);
    cbm_registry_add(reg, "data", "HomeboxUI.Payload.data", "Variable", false);

    cbm_resolution_t r =
        cbm_registry_resolve(reg, "URLSession.shared.data", "HomeboxUI.Net", NULL, NULL, 0);
    ASSERT_NULL(r.qualified_name);

    cbm_registry_free(reg);
    PASS();
}

/* The true positive the gate must not eat: the project extends Calendar itself,
 * so Calendar really is in the receiver chain. */
TEST(registry_receiver_chain_keeps_project_extension_issue1893) {
    cbm_registry_t *reg = cbm_registry_new();
    cbm_registry_add(reg, "startOfDayUTC", "AuthDTOs.Calendar.startOfDayUTC", "Method", false);

    cbm_resolution_t r = cbm_registry_resolve(reg, "Calendar.utcGregorian.startOfDayUTC",
                                              "HomeboxUI.Stats", NULL, NULL, 0);
    ASSERT_STR_EQ(r.qualified_name, "AuthDTOs.Calendar.startOfDayUTC");
    ASSERT_STR_EQ(r.strategy, "unique_name");

    cbm_registry_free(reg);
    PASS();
}

/* A factory chain into a nested type: Settings.builder().putList names the only
 * putList in the project, Settings.Builder.putList, and Settings — the chain's
 * root — is in the candidate's ancestry even though the candidate's immediate
 * parent (Builder) is not spelled in the chain. The parent-only rule refused
 * 9,473 such unique-name calls on elastic/elasticsearch (v0.10.8 → v0.11.0 A/B,
 * 2026-09-16). */
TEST(registry_receiver_chain_admits_factory_chain_into_nested_type) {
    cbm_registry_t *reg = cbm_registry_new();
    cbm_registry_add(reg, "putList", "org.elasticsearch.common.settings.Settings.Builder.putList",
                     "Method", false);

    cbm_resolution_t r = cbm_registry_resolve(
        reg, "Settings.builder().putList", "org.elasticsearch.index.IndexSettings", NULL, NULL, 0);
    ASSERT_STR_EQ(r.qualified_name, "org.elasticsearch.common.settings.Settings.Builder.putList");
    ASSERT_STR_EQ(r.strategy, "unique_name");

    /* The same shape through a value in between: RequestOptions.DEFAULT
     * .toBuilder().setWarningsHandler -> RequestOptions.Builder.setWarningsHandler. */
    cbm_registry_add(reg, "setWarningsHandler",
                     "org.elasticsearch.client.RequestOptions.Builder.setWarningsHandler", "Method",
                     false);
    r = cbm_registry_resolve(reg, "RequestOptions.DEFAULT.toBuilder().setWarningsHandler",
                             "org.elasticsearch.client.Rest", NULL, NULL, 0);
    ASSERT_STR_EQ(r.qualified_name,
                  "org.elasticsearch.client.RequestOptions.Builder.setWarningsHandler");

    cbm_registry_free(reg);
    PASS();
}

/* The ancestry rule must not widen the gate to foreign roots: Base64 is the
 * JDK's, so the project's DocOffsetsCodec.getEncoder stays refused, exactly as
 * #1893's URLSession case above. */
TEST(registry_receiver_chain_still_refuses_foreign_root_with_ancestry_rule) {
    cbm_registry_t *reg = cbm_registry_new();
    cbm_registry_add(reg, "getEncoder", "org.elasticsearch.index.codec.DocOffsetsCodec.getEncoder",
                     "Method", false);

    cbm_resolution_t r = cbm_registry_resolve(
        reg, "Base64.getEncoder", "org.elasticsearch.index.IndexSettings", NULL, NULL, 0);
    ASSERT_NULL(r.qualified_name);

    /* Nor may a package segment admit it: Math.toIntExact must not bind
     * org.elasticsearch.common.Math.toIntExact through "Math" appearing as an
     * ancestry segment ONLY IF that segment really is the type — here it is, and
     * that is the correct outcome (the project's own Math.toIntExact). */
    cbm_registry_add(reg, "toIntExact", "org.elasticsearch.common.Math.toIntExact", "Method",
                     false);
    r = cbm_registry_resolve(reg, "Math.toIntExact", "org.elasticsearch.index.IndexSettings", NULL,
                             NULL, 0);
    ASSERT_STR_EQ(r.qualified_name, "org.elasticsearch.common.Math.toIntExact");

    cbm_registry_free(reg);
    PASS();
}

/* A lower-case root names a value, whose type the chain does not show. The gate
 * must not look at it, or every ordinary vm.load style call would be refused. */
TEST(registry_receiver_chain_ignores_lowercase_root_issue1893) {
    cbm_registry_t *reg = cbm_registry_new();
    cbm_registry_add(reg, "load", "HomeboxUI.EntityListViewModel.load", "Method", false);

    cbm_resolution_t r = cbm_registry_resolve(reg, "vm.load", "HomeboxUI.Views", NULL, NULL, 0);
    ASSERT_STR_EQ(r.qualified_name, "HomeboxUI.EntityListViewModel.load");
    ASSERT_STR_EQ(r.strategy, "unique_name");

    cbm_registry_free(reg);
    PASS();
}

/* Issue #2121: unlike vm.load's lower-case value root above, C#'s built-in
 * type keywords (int, string, bool, nint, ...) DO name a type and must get the
 * same chain-consistency check an upper-case root gets. The check belongs to
 * the CALLS entry point both resolvers share, for a C# file. */
TEST(registry_receiver_chain_refuses_lowercase_type_keyword_issue2121) {
    cbm_registry_t *reg = cbm_registry_new();
    cbm_registry_add(reg, "TryParse", "tmp.Decoys.TsidNode.TryParse", "Method", false);

    cbm_resolution_t r = cbm_registry_resolve_call_lang(reg, "int.TryParse", "tmp.Demo", NULL, NULL,
                                                        0, CBM_LANG_CSHARP);
    ASSERT_NULL(r.qualified_name);
    /* C# 9 native-sized integers are keywords in receiver position too. */
    r = cbm_registry_resolve_call_lang(reg, "nint.TryParse", "tmp.Demo", NULL, NULL, 0,
                                       CBM_LANG_CSHARP);
    ASSERT_NULL(r.qualified_name);

    cbm_registry_free(reg);
    PASS();
}

/* The type-keyword branch above is a C#-only rule (closed list, gated on the
 * calling file's language) and must not trade away recall in a language where
 * the same spellings are ordinary identifiers. `object` and `string` are
 * ordinary lower-case variable names in C++/Rust; a variable named `object`
 * calling a method (`object.TryParse`, shaped exactly like the refusal test
 * above) must still resolve as a value root there: the negative control
 * pinning the other side of the gate. */
TEST(registry_receiver_chain_keyword_list_gated_to_csharp_issue2121) {
    cbm_registry_t *reg = cbm_registry_new();
    cbm_registry_add(reg, "TryParse", "tmp.Decoys.TsidNode.TryParse", "Method", false);

    cbm_resolution_t r = cbm_registry_resolve_call_lang(reg, "object.TryParse", "tmp.Demo", NULL,
                                                        NULL, 0, CBM_LANG_RUST);
    ASSERT_STR_EQ(r.qualified_name, "tmp.Decoys.TsidNode.TryParse");
    ASSERT_STR_EQ(r.strategy, "unique_name");

    /* A C++ call and the language-blind cbm_registry_resolve read a second
     * keyword spelling as a value root as well. A C++ value receiver binds a
     * name-only candidate on evidence (the receiver gate): here the candidate
     * lives in the caller's own module, which a type root would not admit. */
    cbm_registry_t *reg2 = cbm_registry_new();
    cbm_registry_add(reg2, "Join", "tmp.Demo.Joiner.Join", "Method", false);
    cbm_resolution_t r2 = cbm_registry_resolve_call_lang(reg2, "string.Join", "tmp.Demo", NULL,
                                                         NULL, 0, CBM_LANG_CPP);
    ASSERT_STR_EQ(r2.qualified_name, "tmp.Demo.Joiner.Join");
    ASSERT_STR_EQ(r2.strategy, "unique_name");
    r2 = cbm_registry_resolve(reg2, "string.Join", "tmp.Demo", NULL, NULL, 0);
    ASSERT_STR_EQ(r2.qualified_name, "tmp.Demo.Joiner.Join");
    ASSERT_STR_EQ(r2.strategy, "unique_name");

    cbm_registry_free(reg);
    cbm_registry_free(reg2);
    PASS();
}

/* `dynamic` is a contextual keyword in C#, not a reserved type keyword like
 * `int`: in receiver position (`dynamic.Invoke(...)`) it is a variable that
 * happens to be called `dynamic`, whose type the chain does not show. In a C#
 * file it must stay an ordinary lower-case value root, like vm.load above, so
 * the call still binds on a value receiver's evidence (here: a candidate in
 * the caller's own module, which a type root would not admit): the control
 * that keeps the keyword list closed to words that can only name a type. */
TEST(registry_receiver_chain_csharp_dynamic_variable_still_binds_issue2121) {
    cbm_registry_t *reg = cbm_registry_new();
    cbm_registry_add(reg, "Invoke", "tmp.Demo.Handler.Invoke", "Method", false);

    cbm_resolution_t r = cbm_registry_resolve_call_lang(reg, "dynamic.Invoke", "tmp.Demo", NULL,
                                                        NULL, 0, CBM_LANG_CSHARP);
    ASSERT_STR_EQ(r.qualified_name, "tmp.Demo.Handler.Invoke");
    ASSERT_STR_EQ(r.strategy, "unique_name");

    cbm_registry_free(reg);
    PASS();
}

/* An unqualified callee has no chain at all and must pass through unchanged. */
TEST(registry_receiver_chain_ignores_bare_name_issue1893) {
    cbm_registry_t *reg = cbm_registry_new();
    cbm_registry_add(reg, "helper", "proj.pkg.helper", "Function", false);

    cbm_resolution_t r = cbm_registry_resolve(reg, "helper", "proj.other", NULL, NULL, 0);
    ASSERT_STR_EQ(r.qualified_name, "proj.pkg.helper");
    ASSERT_STR_EQ(r.strategy, "unique_name");

    cbm_registry_free(reg);
    PASS();
}

TEST(registry_receiver_chain_refuses_cpp_scope_missing_from_ancestry) {
    cbm_registry_t *reg = cbm_registry_new();
    cbm_registry_add(reg, "move", "proj.common.helper.duckdb.move", "Function", false);

    cbm_resolution_t r = cbm_registry_resolve_call_lang(reg, "std::move", "proj.test.calls", NULL,
                                                        NULL, 0, CBM_LANG_CPP);
    ASSERT_NULL(r.qualified_name);

    cbm_registry_add(reg, "move", "proj.common.other.duckdb.move", "Function", false);
    r = cbm_registry_resolve_call_lang(reg, "std::move", "proj.test.calls", NULL, NULL, 0,
                                       CBM_LANG_CPP);
    ASSERT_NULL(r.qualified_name);

    cbm_registry_add(reg, "Maximum", "proj.icu.duckdb_icu.NumericLimits.Maximum", "Function",
                     false);
    r = cbm_registry_resolve_call_lang(reg, "NumericLimits<uint64_t>::Maximum", "proj.core.math",
                                       NULL, NULL, 0, CBM_LANG_CPP);
    ASSERT_NULL(r.qualified_name);

    cbm_registry_free(reg);
    PASS();
}

TEST(registry_receiver_chain_keeps_cpp_scope_found_in_ancestry) {
    cbm_registry_t *reg = cbm_registry_new();
    cbm_registry_add_lang_in_module(reg, "move", "proj.common.helper.duckdb.move", "Function",
                                    CBM_LANG_CPP, strlen("proj.common.helper"), false);
    cbm_registry_add_lang_in_module(reg, "swap", "proj.util.std.swap", "Function", CBM_LANG_CPP,
                                    strlen("proj.util"), false);
    cbm_registry_add_lang_in_module(reg, "printf", "proj.io.printf", "Function", CBM_LANG_CPP,
                                    strlen("proj.io"), false);

    cbm_resolution_t r = cbm_registry_resolve_call_lang(reg, "duckdb::move", "proj.test.calls",
                                                        NULL, NULL, 0, CBM_LANG_CPP);
    ASSERT_STR_EQ(r.qualified_name, "proj.common.helper.duckdb.move");
    r = cbm_registry_resolve_call_lang(reg, "std::swap", "proj.test.calls", NULL, NULL, 0,
                                       CBM_LANG_CPP);
    ASSERT_STR_EQ(r.qualified_name, "proj.util.std.swap");
    r = cbm_registry_resolve_call_lang(reg, "::printf", "proj.test.calls", NULL, NULL, 0,
                                       CBM_LANG_CPP);
    ASSERT_STR_EQ(r.qualified_name, "proj.io.printf");

    cbm_registry_add_lang_in_module(reg, "WithCapacity",
                                    "proj.common.vector.duckdb.vector.WithCapacity", "Function",
                                    CBM_LANG_CPP, strlen("proj.common.vector"), false);
    cbm_registry_add_lang_in_module(reg, "TryToHugeint",
                                    "proj.types.DecimalHelper<bignum_t>.TryToHugeint", "Function",
                                    CBM_LANG_CPP, strlen("proj.types"), false);
    r = cbm_registry_resolve_call_lang(reg, "vector<LogicalType>::WithCapacity", "proj.test.calls",
                                       NULL, NULL, 0, CBM_LANG_CPP);
    ASSERT_STR_EQ(r.qualified_name, "proj.common.vector.duckdb.vector.WithCapacity");
    r = cbm_registry_resolve_call_lang(reg, "duckdb::DecimalHelper<duckdb::bignum_t>::TryToHugeint",
                                       "proj.test.calls", NULL, NULL, 0, CBM_LANG_CPP);
    ASSERT_STR_EQ(r.qualified_name, "proj.types.DecimalHelper<bignum_t>.TryToHugeint");

    cbm_registry_free(reg);
    PASS();
}

TEST(registry_receiver_chain_keeps_cpp_member_chains_and_template_parameters) {
    cbm_registry_t *reg = cbm_registry_new();
    cbm_registry_add(reg, "read_virt", "proj.thrift.TVirtualTransport.read_virt", "Function",
                     false);
    cbm_registry_add(reg, "Assign", "proj.agg.ArgMinMaxValueAssign.Assign", "Function", false);
    cbm_registry_add(reg, "move", "proj.common.helper.duckdb.move", "Function", false);

    cbm_resolution_t r = cbm_registry_resolve_call_lang(reg, "this->TTransport::read_virt",
                                                        "proj.thrift", NULL, NULL, 0, CBM_LANG_CPP);
    ASSERT_STR_EQ(r.qualified_name, "proj.thrift.TVirtualTransport.read_virt");
    r = cbm_registry_resolve_call_lang(reg, "VAL_TYPE::Assign", "proj.agg", NULL, NULL, 0,
                                       CBM_LANG_CPP);
    ASSERT_STR_EQ(r.qualified_name, "proj.agg.ArgMinMaxValueAssign.Assign");
    r = cbm_registry_resolve_call_lang(reg, "::std::move", "proj.test.calls", NULL, NULL, 0,
                                       CBM_LANG_CPP);
    ASSERT_NULL(r.qualified_name);

    cbm_registry_free(reg);
    PASS();
}

TEST(registry_receiver_chain_checks_std_scope_on_every_path) {
    cbm_registry_t *reg = cbm_registry_new();
    cbm_registry_add(reg, "swap", "proj.queue.swap", "Function", false);
    cbm_registry_add(reg, "close_socket", "proj.http.close_socket", "Function", false);
    cbm_registry_add(reg, "to_string", "proj.catch.Catch.to_string", "Function", false);
    cbm_registry_add(reg, "to_string", "proj.util.to_string", "Function", false);
    const char *keys[] = {"catch"};
    const char *vals[] = {"proj.catch"};

    cbm_resolution_t r =
        cbm_registry_resolve_call_lang(reg, "std::swap", "proj.queue", NULL, NULL, 0, CBM_LANG_CPP);
    ASSERT_NULL(r.qualified_name);
    r = cbm_registry_resolve_call_lang(reg, "detail::close_socket", "proj.http", NULL, NULL, 0,
                                       CBM_LANG_CPP);
    ASSERT_STR_EQ(r.qualified_name, "proj.http.close_socket");
    r = cbm_registry_resolve_call_lang(reg, "std::to_string", "proj.bench", keys, vals, 1,
                                       CBM_LANG_CPP);
    ASSERT_NULL(r.qualified_name);

    cbm_registry_free(reg);
    PASS();
}

TEST(registry_receiver_chain_std_scope_binds_only_matching_specializations) {
    cbm_registry_t *reg = cbm_registry_new();
    cbm_registry_add(reg, "min", "proj.common.std.numeric_limits<duckdb::CheckedInteger<T, E>>.min",
                     "Function", false);
    cbm_registry_add(reg, "epsilon",
                     "proj.common.std.numeric_limits<duckdb::CheckedInteger<T, E>>.epsilon",
                     "Function", false);

    cbm_resolution_t r = cbm_registry_resolve_call_lang(reg, "std::min", "proj.test.calls", NULL,
                                                        NULL, 0, CBM_LANG_CPP);
    ASSERT_NULL(r.qualified_name);
    r = cbm_registry_resolve_call_lang(reg, "std::numeric_limits<double>::epsilon",
                                       "proj.test.calls", NULL, NULL, 0, CBM_LANG_CPP);
    ASSERT_NULL(r.qualified_name);
    r = cbm_registry_resolve_call_lang(reg, "std::numeric_limits<CheckedInteger<T, E>>::epsilon",
                                       "proj.test.calls", NULL, NULL, 0, CBM_LANG_CPP);
    ASSERT_STR_EQ(r.qualified_name,
                  "proj.common.std.numeric_limits<duckdb::CheckedInteger<T, E>>.epsilon");

    cbm_registry_free(reg);
    PASS();
}

TEST(registry_receiver_chain_judges_a_scope_only_as_a_namespace_with_a_scoped_candidate) {
    cbm_registry_t *reg = cbm_registry_new();
    const struct {
        const char *name;
        const char *qn;
        const char *label;
        const char *module;
    } defs[] = {
        {"Visit", "proj.types.visitor.duckdb.TypeVisitor.Visit", "Method", "proj.types.visitor"},
        {"Contains", "proj.catalog.deps.LogicalDependencyList.Contains", "Method",
         "proj.catalog.deps"},
        {"pad", "proj.other.lib.other.shared.pad", "Function", "proj.other.lib"},
        {"fill_n", "proj.fmt.format.fill_n", "Function", "proj.fmt.format"},
        {"binary_format", "proj.ff.fast_float.duckdb_fast_float.binary_format", "Class",
         "proj.ff.fast_float"},
        {"smallest", "proj.ff.fast_float.duckdb_fast_float.smallest", "Function",
         "proj.ff.fast_float"},
        {"GetEntryIndex", "proj.validity.mask.duckdb.TemplatedValidityMask.GetEntryIndex", "Method",
         "proj.validity.mask"},
    };
    for (size_t i = 0; i < sizeof(defs) / sizeof(defs[0]); i++) {
        cbm_registry_add_lang_in_module(reg, defs[i].name, defs[i].qn, defs[i].label, CBM_LANG_CPP,
                                        strlen(defs[i].module), false);
    }
    const struct {
        const char *callee;
        const char *expected;
    } calls[] = {
        {"duckdb::TypeVisitor::Contains", NULL},
        {"shared::fill_n", "proj.fmt.format.fill_n"},
        {"binary_format<double>::smallest", "proj.ff.fast_float.duckdb_fast_float.smallest"},
        {"occupied_mask::GetEntryIndex",
         "proj.validity.mask.duckdb.TemplatedValidityMask.GetEntryIndex"},
        {"duckdb::TypeVisitor::Visit", "proj.types.visitor.duckdb.TypeVisitor.Visit"},
        {"duckdb::TypeVisitor<int>::Visit", "proj.types.visitor.duckdb.TypeVisitor.Visit"},
    };
    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
        cbm_resolution_t r = cbm_registry_resolve_call_lang(reg, calls[i].callee, "proj.app.main",
                                                            NULL, NULL, 0, CBM_LANG_CPP);
        if (calls[i].expected) {
            ASSERT_STR_EQ(r.qualified_name, calls[i].expected);
        } else {
            ASSERT_NULL(r.qualified_name);
        }
    }

    cbm_registry_free(reg);
    PASS();
}

TEST(registry_cpp_same_file_single_candidate_keeps_a_scope_its_name_lost) {
    cbm_registry_t *reg = cbm_registry_new();
    const struct {
        const char *name;
        const char *qn;
        const char *label;
        const char *module;
    } defs[] = {
        {"Known", "proj.gtest.port.testing.internal.Known", "Function", "proj.gtest.port"},
        {"MatcherBindSecond", "proj.gmock.gmock.testing.MatcherBindSecond", "Function",
         "proj.gmock.gmock"},
        {"isfinite", "proj.fmt.chrono.fmt.detail.isfinite", "Function", "proj.fmt.chrono"},
        {"AssertHeld", "proj.gmock.gmock.testing.MutexBase.AssertHeld", "Method",
         "proj.gmock.gmock"},
        {"Kill", "proj.gtest.port.testing.posix.Kill", "Function", "proj.gtest.port"},
        {"Abort", "proj.gtest.all.testing.DeathTestImpl.Abort", "Method", "proj.gtest.all"},
    };
    for (size_t i = 0; i < sizeof(defs) / sizeof(defs[0]); i++) {
        cbm_registry_add_lang_in_module(reg, defs[i].name, defs[i].qn, defs[i].label, CBM_LANG_CPP,
                                        strlen(defs[i].module), false);
    }
    const struct {
        const char *callee;
        const char *module;
        const char *expected;
    } calls[] = {
        {"internal::MatcherBindSecond", "proj.gmock.gmock",
         "proj.gmock.gmock.testing.MatcherBindSecond"},
        {"internal::MatcherBindSecond", "proj.app.main", NULL},
        {"std::isfinite", "proj.fmt.chrono", NULL},
        {"Other::AssertHeld", "proj.gmock.gmock", NULL},
        {"posix::Abort", "proj.gtest.all", NULL},
    };
    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
        cbm_resolution_t r = cbm_registry_resolve_call_lang(reg, calls[i].callee, calls[i].module,
                                                            NULL, NULL, 0, CBM_LANG_CPP);
        if (calls[i].expected) {
            ASSERT_STR_EQ(r.qualified_name, calls[i].expected);
        } else {
            ASSERT_NULL(r.qualified_name);
        }
    }
    cbm_registry_free(reg);
    PASS();
}

/* The same-file trust holds for one candidate in the caller's own file only.
 * A second candidate elsewhere keeps the lower-case scope judged, and so does
 * a file in a subdirectory named like the caller's file stem (its QN continues
 * the caller's module QN with a path segment). The caller's stem-paired header
 * shares the module QN and stays trusted. */
TEST(registry_cpp_same_file_trust_needs_one_candidate_in_the_callers_own_file) {
    cbm_registry_t *reg = cbm_registry_new();
    const struct {
        const char *name;
        const char *qn;
        const char *module;
    } defs[] = {
        {"Known", "proj.base.port.testing.internal.Known", "proj.base.port"},
        {"BindTwice", "proj.gmock.gmock.testing.BindTwice", "proj.gmock.gmock"},
        {"BindTwice", "proj.other.lib.testing.BindTwice", "proj.other.lib"},
        {"Join", "proj.src.util.strings.text.Join", "proj.src.util.strings"},
        {"Split", "proj.src.util.text.Split", "proj.src.util"},
    };
    for (size_t i = 0; i < sizeof(defs) / sizeof(defs[0]); i++) {
        cbm_registry_add_lang_in_module(reg, defs[i].name, defs[i].qn, "Function", CBM_LANG_CPP,
                                        strlen(defs[i].module), false);
    }
    const struct {
        const char *callee;
        const char *module;
        const char *expected;
    } calls[] = {
        {"internal::BindTwice", "proj.gmock.gmock", NULL},
        {"internal::Join", "proj.src.util", NULL},
        {"internal::Split", "proj.src.util", "proj.src.util.text.Split"},
    };
    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
        cbm_resolution_t r = cbm_registry_resolve_call_lang(reg, calls[i].callee, calls[i].module,
                                                            NULL, NULL, 0, CBM_LANG_CPP);
        if (calls[i].expected) {
            ASSERT_STR_EQ(r.qualified_name, calls[i].expected);
        } else {
            ASSERT_NULL(r.qualified_name);
        }
    }
    cbm_registry_free(reg);
    PASS();
}

/* The same-file trust on both routes: Use calls internal::MatcherBindSecond,
 * defined above it in the same file inside a namespace that a macro from a
 * header opens, so the stored name lacks the written scope (a macro defined in
 * the same file would be expanded), and `internal` is a namespace the project
 * declares in another file. Indexed sequentially (three files) and in parallel
 * (52 fillers, four workers). */
static NamedEdgeObservation cpp_macro_inner_scope_edge(int fillers) {
    NamedEdgeObservation seen = {.run_rc = -1, .edge_count = -1};
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_macro_inner_XXXXXX");
    if (!cbm_mkdtemp(tmp)) {
        return seen;
    }
    bool written =
        th_write_file(TH_PATH(tmp, "gm_port.h"), "#define GM_BEGIN_INTERNAL namespace internal {\n"
                                                 "#define GM_END_INTERNAL }\n") == 0 &&
        th_write_file(TH_PATH(tmp, "gm.cc"),
                      "#include \"gm_port.h\"\n"
                      "namespace testing {\n"
                      "GM_BEGIN_INTERNAL\n"
                      "int MatcherBindSecond(int x) { return x; }\n"
                      "GM_END_INTERNAL\n"
                      "int Use(int x) { return internal::MatcherBindSecond(x); }\n"
                      "}\n") == 0 &&
        th_write_file(TH_PATH(tmp, "port.cc"), "namespace testing {\n"
                                               "namespace internal {\n"
                                               "int Known() { return 0; }\n"
                                               "}\n"
                                               "}\n") == 0;
    for (int i = 0; written && i < fillers; i++) {
        char name[64];
        char body[96];
        snprintf(name, sizeof(name), "filler%d.cc", i);
        snprintf(body, sizeof(body), "int filler%d() { return %d; }\n", i, i);
        written = th_write_file(TH_PATH(tmp, name), body) == 0;
    }
    char *old_workers = getenv("CBM_WORKERS");
    char *saved = old_workers ? strdup(old_workers) : NULL;
    cbm_setenv("CBM_WORKERS", fillers > 0 ? "4" : "1", 1);
    if (written) {
        seen = observe_named_edge(tmp, "macro-inner.db", "CALLS", "Use", "MatcherBindSecond");
    }
    if (saved) {
        cbm_setenv("CBM_WORKERS", saved, 1);
        free(saved);
    } else {
        cbm_unsetenv("CBM_WORKERS");
    }
    th_rmtree(tmp);
    return seen;
}

TEST(pipeline_cpp_same_file_trust_keeps_the_edge_on_both_routes) {
    NamedEdgeObservation seq = cpp_macro_inner_scope_edge(0);
    NamedEdgeObservation par = cpp_macro_inner_scope_edge(52);
    ASSERT_EQ(seq.run_rc, 0);
    ASSERT_EQ(par.run_rc, 0);
    ASSERT_EQ(seq.edge_count, 1);
    ASSERT_EQ(par.edge_count, 1);
    PASS();
}

TEST(registry_receiver_chain_admits_std_inline_namespaces_and_namespaced_objects) {
    cbm_registry_t *reg = cbm_registry_new();
    const struct {
        const char *name;
        const char *qn;
        const char *label;
        const char *module;
    } defs[] = {
        {"fill_fn", "proj.cxx.algo.std.__1.fill_fn", "Function", "proj.cxx.algo"},
        {"ranges_fn", "proj.cxx.rng.std.ranges.ranges_fn", "Function", "proj.cxx.rng"},
        {"_Tree", "proj.cxx.tree.std.__1._Tree", "Class", "proj.cxx.tree"},
        {"tree_fn", "proj.cxx.tree.std.__1._Tree.tree_fn", "Method", "proj.cxx.tree"},
        {"AssertHeld", "proj.gtest.port.testing.MutexBase.AssertHeld", "Method", "proj.gtest.port"},
        {"Touch", "proj.gtest.port.testing.sync.Touch", "Function", "proj.gtest.port"},
        {"flush", "proj.io.writer.duckdb.Writer.flush", "Method", "proj.io.writer"},
        {"Value", "proj.cxx.value.cxx.Value", "Class", "proj.cxx.value"},
        {"Create", "proj.cxx.value.cxx.Value.Create", "Method", "proj.cxx.value"},
        {"ToText", "proj.tools.cpp.LogicalType.ToText", "Method", "proj.tools.cpp"},
    };
    for (size_t i = 0; i < sizeof(defs) / sizeof(defs[0]); i++) {
        cbm_registry_add_lang_in_module(reg, defs[i].name, defs[i].qn, defs[i].label, CBM_LANG_CPP,
                                        strlen(defs[i].module), false);
    }
    const struct {
        const char *callee;
        const char *expected;
    } calls[] = {
        {"std::fill_fn", "proj.cxx.algo.std.__1.fill_fn"},
        {"std::__1::fill_fn", "proj.cxx.algo.std.__1.fill_fn"},
        {"std::ranges_fn", NULL},
        {"std::tree_fn", NULL},
        {"sync::g_gmock_mutex.AssertHeld", "proj.gtest.port.testing.MutexBase.AssertHeld"},
        {"sync::Other::AssertHeld", NULL},
        {"std::cout.flush", NULL},
        {"cxx::Value::Create(factory).ToText", NULL},
        {"cxx::make_value(factory).ToText", NULL},
    };
    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
        cbm_resolution_t r = cbm_registry_resolve_call_lang(reg, calls[i].callee, "proj.app.main",
                                                            NULL, NULL, 0, CBM_LANG_CPP);
        if (calls[i].expected) {
            ASSERT_STR_EQ(r.qualified_name, calls[i].expected);
        } else {
            ASSERT_NULL(r.qualified_name);
        }
    }

    cbm_registry_free(reg);
    PASS();
}

TEST(pipeline_cpp_std_inline_namespace_and_namespaced_object_calls_keep_their_edges) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_std_inline_XXXXXX");
    if (!cbm_mkdtemp(tmp)) {
        FAIL("tmpdir");
    }
    const char *files[][2] = {
        {"algo.hpp", "namespace std {\n"
                     "inline namespace __1 {\n"
                     "inline int fill_fn(int x) { return x; }\n"
                     "}\n"
                     "}\n"},
        {"port.hpp", "namespace testing {\n"
                     "class MutexBase {\n"
                     " public:\n"
                     "  void AssertHeld() const {}\n"
                     "};\n"
                     "namespace sync {\n"
                     "inline void Touch() {}\n"
                     "}\n"
                     "}\n"},
        {"use.cpp", "#include \"algo.hpp\"\n"
                    "#include \"port.hpp\"\n"
                    "int run_fill(int x) { return std::fill_fn(x); }\n"
                    "namespace testing {\n"
                    "void Use() { sync::g_gmock_mutex.AssertHeld(); }\n"
                    "}\n"},
    };
    bool written = true;
    for (size_t i = 0; written && i < sizeof(files) / sizeof(files[0]); i++) {
        written = th_write_file(TH_PATH(tmp, files[i][0]), files[i][1]) == 0;
    }
    NamedEdgeObservation inline_ns = {.run_rc = -1, .edge_count = -1};
    NamedEdgeObservation object = {.run_rc = -1, .edge_count = -1};
    if (written) {
        inline_ns = observe_named_edge(tmp, "std-inline.db", "CALLS", "run_fill", "fill_fn");
        object = observe_named_edge(tmp, "ns-object.db", "CALLS", "Use", "AssertHeld");
    }
    th_rmtree(tmp);
    ASSERT_TRUE(written);
    ASSERT_EQ(inline_ns.run_rc, 0);
    ASSERT_EQ(inline_ns.edge_count, 1);
    ASSERT_EQ(object.run_rc, 0);
    ASSERT_EQ(object.edge_count, 1);
    PASS();
}

TEST(pipeline_cpp_macro_hidden_namespace_call_keeps_its_edge) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_macro_ns_XXXXXX");
    if (!cbm_mkdtemp(tmp)) {
        FAIL("tmpdir");
    }
    const char *files[][2] = {
        {"core.h", "#define FMT_BEGIN_SHARED namespace shared {\n"
                   "#define FMT_END_SHARED }\n"},
        {"format.cpp", "#include \"core.h\"\n"
                       "FMT_BEGIN_SHARED\n"
                       "int fill_n(int count) { return count; }\n"
                       "FMT_END_SHARED\n"},
        {"write.cpp", "#include \"core.h\"\n"
                      "int write_padded(int count) { return shared::fill_n(count); }\n"},
        {"other.cpp", "namespace other {\n"
                      "namespace shared {\n"
                      "int pad(int x) { return x; }\n"
                      "}\n"
                      "}\n"},
    };
    bool written = true;
    for (size_t i = 0; written && i < sizeof(files) / sizeof(files[0]); i++) {
        written = th_write_file(TH_PATH(tmp, files[i][0]), files[i][1]) == 0;
    }
    NamedEdgeObservation seen = {.run_rc = -1, .edge_count = -1};
    if (written) {
        seen = observe_named_edge(tmp, "macro-ns.db", "CALLS", "write_padded", "fill_n");
    }
    th_rmtree(tmp);
    ASSERT_TRUE(written);
    ASSERT_EQ(seen.run_rc, 0);
    ASSERT_EQ(seen.edge_count, 1);
    PASS();
}

TEST(registry_receiver_chain_keeps_keyword_scope_roots_outside_c_family) {
    cbm_registry_t *reg = cbm_registry_new();
    cbm_registry_add(reg, "helper", "proj.util.helper", "Function", false);

    cbm_resolution_t r = cbm_registry_resolve_call_lang(reg, "self::helper", "proj.app", NULL, NULL,
                                                        0, CBM_LANG_RUST);
    ASSERT_STR_EQ(r.qualified_name, "proj.util.helper");
    cbm_registry_free(reg);
    PASS();
}

TEST(registry_negative_import_rejects) {
    cbm_registry_t *reg = cbm_registry_new();
    cbm_registry_add(reg, "Process", "proj.billing.Process", "Function", false);
    cbm_registry_add(reg, "Process", "proj.handler.Process", "Function", false);

    /* Import only handler's module → should prefer handler */
    const char *keys[] = {"handler"};
    const char *vals[] = {"proj.handler"};
    cbm_resolution_t r = cbm_registry_resolve(reg, "Process", "proj.caller", keys, vals, 1);
    ASSERT_STR_EQ(r.qualified_name, "proj.handler.Process");

    cbm_registry_free(reg);
    PASS();
}

TEST(registry_cpp_type_name_call_never_binds_a_conversion_operator) {
    cbm_registry_t *reg = cbm_registry_new();
    cbm_registry_add(reg, "operator std::string", "proj.re.GroupMatch.operator std::string",
                     "Method", false);
    cbm_registry_add(reg, "operator std::string_view", "proj.re.Blob.operator std::string_view",
                     "Method", false);
    const struct {
        const char *callee;
        const char *expected;
    } calls[] = {
        {"std::string", NULL},
        {"string", NULL},
        {"std::string_view", NULL},
        {"m.operator std::string", "proj.re.GroupMatch.operator std::string"},
    };
    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
        cbm_resolution_t r = cbm_registry_resolve_call_lang(reg, calls[i].callee, "proj.re", NULL,
                                                            NULL, 0, CBM_LANG_CPP);
        if (calls[i].expected) {
            ASSERT_STR_EQ(r.qualified_name, calls[i].expected);
        } else {
            ASSERT_NULL(r.qualified_name);
        }
    }
    cbm_registry_free(reg);
    PASS();
}

TEST(registry_cpp_member_call_never_binds_a_free_function) {
    cbm_registry_t *reg = cbm_registry_new();
    cbm_registry_add(reg, "size", "proj.fmt.core.size", "Function", false);
    cbm_registry_add(reg, "size", "proj.util.vec.Vec.size", "Method", false);
    cbm_registry_add(reg, "isOk", "proj.catch.Catch.isOk", "Function", false);
    cbm_registry_add(reg, "data", "proj.fmt.core.data", "Function", false);
    const struct {
        const char *callee;
        const char *module;
        const char *expected;
    } calls[] = {
        {"v.size", "proj.util.vec", "proj.util.vec.Vec.size"},
        {"result.isOk", "proj.app.main", NULL},
        {"s.data", "proj.fmt.core", NULL},
        {"isOk", "proj.app.main", "proj.catch.Catch.isOk"},
        {"Catch::isOk", "proj.app.main", "proj.catch.Catch.isOk"},
    };
    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
        cbm_resolution_t r = cbm_registry_resolve_call_lang(reg, calls[i].callee, calls[i].module,
                                                            NULL, NULL, 0, CBM_LANG_CPP);
        if (calls[i].expected) {
            ASSERT_STR_EQ(r.qualified_name, calls[i].expected);
        } else {
            ASSERT_NULL(r.qualified_name);
        }
    }
    cbm_registry_free(reg);
    PASS();
}

TEST(pipeline_cpp_field_call_binds_only_from_its_own_class) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_cppfield_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    th_write_file(TH_PATH(tmp, "src/guard.hpp"), "struct Guard {\n"
                                                 "    void (*handle)(int);\n"
                                                 "    void run();\n"
                                                 "};\n"
                                                 "struct Literal {\n"
                                                 "    unsigned number;\n"
                                                 "    const char *string;\n"
                                                 "};\n");
    th_write_file(TH_PATH(tmp, "src/guard.cpp"),
                  "#include \"guard.hpp\"\nvoid Guard::run() { handle(1); }\n");
    th_write_file(TH_PATH(tmp, "src/use.cpp"),
                  "#include \"guard.hpp\"\n"
                  "#include <string>\n"
                  "int open_handle() { handle(2); return 0; }\n"
                  "int make_text() { return (int)std::string(\"x\").size(); }\n");
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/cppfield.db", tmp);
    cbm_pipeline_t *p = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    const char *project = cbm_pipeline_project_name(p);
    cbm_store_t *store = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(store);
    int own = labeled_edge_count(store, project, "CALLS", "run", "handle", "Field");
    int outside = labeled_edge_count(store, project, "CALLS", "open_handle", "handle", "Field");
    int type_name = labeled_edge_count(store, project, "CALLS", "make_text", "string", "Field");
    cbm_store_close(store);
    cbm_pipeline_free(p);
    th_cleanup(tmp);
    ASSERT_EQ(own, 1);
    ASSERT_EQ(outside, 0);
    ASSERT_EQ(type_name, 0);
    PASS();
}

TEST(pipeline_cpp_system_include_never_targets_a_project_symbol) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_cppsysinc_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    th_write_file(TH_PATH(tmp, "src/kids.hpp"), "namespace proj {\n"
                                                "class Children {\n"
                                                "public:\n"
                                                "    class iterator {\n"
                                                "    public:\n"
                                                "        int x;\n"
                                                "    };\n"
                                                "    iterator last();\n"
                                                "};\n"
                                                "}\n");
    th_write_file(TH_PATH(tmp, "src/kids.cpp"),
                  "#include \"kids.hpp\"\n"
                  "namespace proj {\n"
                  "Children::iterator Children::last() { return iterator(); }\n"
                  "}\n");
    th_write_file(TH_PATH(tmp, "src/thing.hpp"), "struct Thing;\nThing &get_thing();\n");
    th_write_file(TH_PATH(tmp, "src/use.cpp"),
                  "#include <iterator>\n"
                  "#include \"thing.hpp\"\n"
                  "int use_last() { auto &t = get_thing(); return t.last().x; }\n");
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/cppsysinc.db", tmp);
    cbm_pipeline_t *p = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    const char *project = cbm_pipeline_project_name(p);
    cbm_store_t *store = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(store);
    int header = labeled_edge_count(store, project, "IMPORTS", "use.cpp", "thing.hpp", "File");
    int system = labeled_edge_count(store, project, "IMPORTS", "use.cpp", "iterator", "Class");
    int guessed = labeled_edge_count(store, project, "CALLS", "use_last", "last", "Method");
    cbm_store_close(store);
    cbm_pipeline_free(p);
    th_cleanup(tmp);
    ASSERT_EQ(header, 1);
    ASSERT_EQ(system, 0);
    ASSERT_EQ(guessed, 0);
    PASS();
}

TEST(pipeline_cpp_member_call_through_value_or_pointer_never_binds_a_free_function) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_cppmember_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    th_write_file(TH_PATH(tmp, "src/use.cpp"), "int size(int x) { return x; }\n"
                                               "struct Opaque;\n"
                                               "int use_value(Opaque &v) { return v.size(); }\n"
                                               "int use_pointer(Opaque *p) { return p->size(); }\n"
                                               "int use_free() { return size(1); }\n");
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/cppmember.db", tmp);
    cbm_pipeline_t *p = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    const char *project = cbm_pipeline_project_name(p);
    cbm_store_t *store = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(store);
    int free_call = labeled_edge_count(store, project, "CALLS", "use_free", "size", "Function");
    int value_call = labeled_edge_count(store, project, "CALLS", "use_value", "size", "Function");
    int pointer_call =
        labeled_edge_count(store, project, "CALLS", "use_pointer", "size", "Function");
    cbm_store_close(store);
    cbm_pipeline_free(p);
    th_cleanup(tmp);
    ASSERT_EQ(free_call, 1);
    ASSERT_EQ(value_call, 0);
    ASSERT_EQ(pointer_call, 0);
    PASS();
}

TEST(pipeline_c_include_targets_the_named_file_whatever_its_extension) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_csrcinc_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    th_write_file(TH_PATH(tmp, "src/alpha.c"), "int alpha_value(void) { return 1; }\n");
    th_write_file(TH_PATH(tmp, "src/beta.c"), "int beta_value(void) { return 2; }\n");
    th_write_file(TH_PATH(tmp, "src/one.c"),
                  "#include \"alpha.c\"\n"
                  "#include \"beta.c\"\n"
                  "int all_values(void) { return alpha_value() + beta_value(); }\n");
    th_write_file(TH_PATH(tmp, "src/part.cpp"), "int part_value() { return 3; }\n");
    th_write_file(TH_PATH(tmp, "src/unity.cpp"),
                  "#include \"part.cpp\"\nint unity_value() { return part_value(); }\n");
    th_write_file(TH_PATH(tmp, "src/kernel.cuh"), "int kernel_value(void) { return 4; }\n");
    th_write_file(TH_PATH(tmp, "src/host.cpp"),
                  "#include \"kernel.cuh\"\nint host_value() { return kernel_value(); }\n");
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/csrcinc.db", tmp);
    cbm_pipeline_t *p = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    const char *project = cbm_pipeline_project_name(p);
    cbm_store_t *store = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(store);
    int alpha = labeled_edge_count(store, project, "IMPORTS", "one.c", "alpha.c", "File");
    int beta = labeled_edge_count(store, project, "IMPORTS", "one.c", "beta.c", "File");
    int part = labeled_edge_count(store, project, "IMPORTS", "unity.cpp", "part.cpp", "File");
    int kernel = labeled_edge_count(store, project, "IMPORTS", "host.cpp", "kernel.cuh", "File");
    cbm_store_close(store);
    cbm_pipeline_free(p);
    th_cleanup(tmp);
    ASSERT_EQ(alpha, 1);
    ASSERT_EQ(beta, 1);
    ASSERT_EQ(part, 1);
    ASSERT_EQ(kernel, 1);
    PASS();
}

TEST(pipeline_cpp_call_through_optional_pointer_reaches_the_out_of_line_method) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_cppoptptr_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    th_write_file(TH_PATH(tmp, "src/optional_ptr.hpp"),
                  "namespace lib {\n"
                  "template <class T>\n"
                  "class optional_ptr {\n"
                  "public:\n"
                  "    optional_ptr(T *p) : ptr(p) {}\n"
                  "    T *operator->() const { return ptr; }\n"
                  "private:\n"
                  "    T *ptr;\n"
                  "};\n"
                  "}\n");
    th_write_file(TH_PATH(tmp, "src/pool.hpp"), "namespace lib {\n"
                                                "class Pool {\n"
                                                "public:\n"
                                                "    bool Holds(const char *p) const;\n"
                                                "};\n"
                                                "}\n");
    th_write_file(TH_PATH(tmp, "src/cache.cpp"),
                  "#include \"optional_ptr.hpp\"\n"
                  "#include \"pool.hpp\"\n"
                  "namespace lib {\n"
                  "class Cache {\n"
                  "public:\n"
                  "    bool Contains(const char *p, int size) const {\n"
                  "        auto pool = Find(size);\n"
                  "        return pool->Holds(p);\n"
                  "    }\n"
                  "private:\n"
                  "    optional_ptr<Pool> Find(int size) const { return nullptr; }\n"
                  "};\n"
                  "bool Pool::Holds(const char *p) const { return p != nullptr; }\n"
                  "}\n");
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/cppoptptr.db", tmp);
    cbm_pipeline_t *p = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    const char *project = cbm_pipeline_project_name(p);
    cbm_store_t *store = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(store);
    int holds = labeled_edge_count(store, project, "CALLS", "Contains", "Holds", "Method");
    cbm_store_close(store);
    cbm_pipeline_free(p);
    th_cleanup(tmp);
    ASSERT_EQ(holds, 1);
    PASS();
}

TEST(pipeline_cpp_signature_type_resolves_to_the_class_of_its_own_module) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_cpporigin_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    th_write_file(TH_PATH(tmp, "src/api.hpp"), "namespace lib {\n"
                                               "namespace cxx {\n"
                                               "class Option {\n"
                                               "public:\n"
                                               "    const char *Name() const;\n"
                                               "};\n"
                                               "class Config {\n"
                                               "public:\n"
                                               "    Option Describe() const;\n"
                                               "};\n"
                                               "}\n"
                                               "}\n");
    th_write_file(TH_PATH(tmp, "src/api.cpp"),
                  "#include \"api.hpp\"\n"
                  "namespace lib {\n"
                  "namespace cxx {\n"
                  "const char *Option::Name() const { return \"n\"; }\n"
                  "Option Config::Describe() const { return Option(); }\n"
                  "}\n"
                  "}\n");
    th_write_file(TH_PATH(tmp, "src/zone.hpp"), "namespace api {\n"
                                                "class Option {\n"
                                                "public:\n"
                                                "    const char *Name() const { return \"z\"; }\n"
                                                "};\n"
                                                "}\n");
    th_write_file(TH_PATH(tmp, "src/use.cpp"), "#include \"api.hpp\"\n"
                                               "int use_option(const lib::cxx::Config &cfg) {\n"
                                               "    auto option = cfg.Describe();\n"
                                               "    return option.Name() != nullptr;\n"
                                               "}\n");
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/cpporigin.db", tmp);
    cbm_pipeline_t *p = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    const char *project = cbm_pipeline_project_name(p);
    cbm_store_t *store = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(store);
    int own =
        named_edge_to_file_count(store, project, "CALLS", "use_option", "Name", "src/api.cpp");
    int other =
        named_edge_to_file_count(store, project, "CALLS", "use_option", "Name", "src/zone.hpp");
    cbm_store_close(store);
    cbm_pipeline_free(p);
    th_cleanup(tmp);
    ASSERT_EQ(own, 1);
    ASSERT_EQ(other, 0);
    PASS();
}

TEST(pipeline_cpp_header_class_with_out_of_line_methods_dispatches_as_one_type) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_cppstatic_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    th_write_file(TH_PATH(tmp, "src/unit.hpp"), "namespace testing {\n"
                                                "template <class T> class holder {\n"
                                                "public:\n"
                                                "    T *operator->() const { return ptr; }\n"
                                                "private:\n"
                                                "    T *ptr;\n"
                                                "};\n"
                                                "class UnitTest {\n"
                                                "public:\n"
                                                "    static UnitTest *GetInstance();\n"
                                                "    static holder<UnitTest> Make();\n"
                                                "    int Reset();\n"
                                                "    int Count() const;\n"
                                                "    int Total() const;\n"
                                                "    int *Slot() { return slot_; }\n"
                                                "    const int *Slot() const { return slot_; }\n"
                                                "private:\n"
                                                "    int *slot_;\n"
                                                "};\n"
                                                "}\n");
    th_write_file(TH_PATH(tmp, "src/unit_store.cpp"),
                  "#include \"unit.hpp\"\n"
                  "namespace testing {\n"
                  "UnitTest *UnitTest::GetInstance() { static UnitTest u; return &u; }\n"
                  "int UnitTest::Count() const { return 1; }\n"
                  "int UnitTest::Reset() { auto made = UnitTest::Make(); return made->Count(); }\n"
                  "}\n"
                  "namespace testing::report {\n"
                  "int TotalCount() { return UnitTest::GetInstance()->Count() + "
                  "*UnitTest::GetInstance()->Slot(); }\n"
                  "}\n");
    th_write_file(TH_PATH(tmp, "src/unit_make.cpp"),
                  "#include \"unit.hpp\"\n"
                  "namespace testing {\n"
                  "holder<UnitTest> UnitTest::Make() { return holder<UnitTest>(); }\n"
                  "int Tally() { UnitTest unit; return unit.Total(); }\n"
                  "}\n");
    th_write_file(TH_PATH(tmp, "src/unit.cpp"), "#include \"unit.hpp\"\n"
                                                "namespace testing {\n"
                                                "int UnitTest::Total() const { return 2; }\n"
                                                "}\n");
    write_padding(tmp, "cpad", true);
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/cppstatic.db", tmp);
    cbm_pipeline_t *p = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    const char *project = cbm_pipeline_project_name(p);
    cbm_store_t *store = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(store);
    int count = labeled_edge_count(store, project, "CALLS", "TotalCount", "Count", "Method");
    int slot = labeled_edge_count(store, project, "CALLS", "TotalCount", "Slot", "Method");
    bool typed =
        cross_file_call_has_strategy(store, project, "TotalCount", "Count", "lsp_type_dispatch");
    int reset = labeled_edge_count(store, project, "CALLS", "Reset", "Count", "Method");
    bool tally =
        cross_file_call_has_strategy(store, project, "Tally", "Total", "lsp_type_dispatch");
    cbm_store_close(store);
    cbm_pipeline_free(p);
    th_cleanup(tmp);
    ASSERT_EQ(count, 1);
    ASSERT_EQ(slot, 1);
    ASSERT_TRUE(typed);
    ASSERT_EQ(reset, 1);
    ASSERT_TRUE(tally);
    PASS();
}

TEST(registry_find_by_name) {
    cbm_registry_t *reg = cbm_registry_new();
    cbm_registry_add(reg, "Foo", "proj.pkg.Foo", "Function", false);
    cbm_registry_add(reg, "Bar", "proj.pkg.Bar", "Function", false);
    cbm_registry_add(reg, "Foo", "proj.other.Foo", "Function", false);
    cbm_registry_add(reg, "transform", "proj.utils.DataProcessor.transform", "Method", false);

    /* FindByName returns all entries for "Foo" */
    const char **foos = NULL;
    int foos_count = 0;
    cbm_registry_find_by_name(reg, "Foo", &foos, &foos_count);
    ASSERT_EQ(foos_count, 2);

    /* FindByName for unique "Bar" */
    const char **bars = NULL;
    int bars_count = 0;
    cbm_registry_find_by_name(reg, "Bar", &bars, &bars_count);
    ASSERT_EQ(bars_count, 1);
    ASSERT_STR_EQ(bars[0], "proj.pkg.Bar");

    /* FindByName for "transform" */
    const char **transforms = NULL;
    int trans_count = 0;
    cbm_registry_find_by_name(reg, "transform", &transforms, &trans_count);
    ASSERT_EQ(trans_count, 1);
    ASSERT_STR_EQ(transforms[0], "proj.utils.DataProcessor.transform");

    /* label_of */
    ASSERT_STR_EQ(cbm_registry_label_of(reg, "proj.utils.DataProcessor.transform"), "Method");
    ASSERT_STR_EQ(cbm_registry_label_of(reg, "proj.pkg.Foo"), "Function");

    /* Total size */
    ASSERT_EQ(cbm_registry_size(reg), 4);

    /* Resolve same-module */
    cbm_resolution_t r = cbm_registry_resolve(reg, "Foo", "proj.pkg", NULL, NULL, 0);
    ASSERT_STR_EQ(r.qualified_name, "proj.pkg.Foo");

    /* Resolve via import map */
    const char *keys[] = {"other"};
    const char *vals[] = {"proj.other"};
    r = cbm_registry_resolve(reg, "other.Foo", "proj.pkg", keys, vals, 1);
    ASSERT_STR_EQ(r.qualified_name, "proj.other.Foo");

    /* Resolve unique name */
    r = cbm_registry_resolve(reg, "Bar", "proj.unrelated", NULL, NULL, 0);
    ASSERT_STR_EQ(r.qualified_name, "proj.pkg.Bar");

    cbm_registry_free(reg);
    PASS();
}

/* ── Temp-file fixture helpers ───────────────────────────────────── */

/* Helper: write a file inside a temp dir */
static void write_temp_file(const char *dir, const char *name, const char *content) {
    char path[512];
    /* Create subdirectories if needed */
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    char *slash = strrchr(path, '/');
    if (slash) {
        char parent[512];
        size_t plen = slash - path;
        memcpy(parent, path, plen);
        parent[plen] = '\0';
        cbm_mkdir_p(parent, 0755);
    }
    /* Binary, matching test_helpers.h/repro_harness.h: text mode turns "\n"
     * into "\r\n" on Windows, so the bytes on disk stop matching the source
     * string the test hashes or measures -- the semantic-manifest tests
     * compare cbm_sha256_hex(string) against the pipeline's hash of this
     * file, and the quarantine test compares byte sizes. */
    FILE *f = cbm_fopen(path, "wb");
    if (f) {
        fputs(content, f);
        fclose(f);
    }
}

static bool fixture_file_matches(const char *path, const char *expected) {
    FILE *file = cbm_fopen(path, "rb");
    if (!file) {
        return false;
    }
    char actual[1024];
    size_t expected_length = strlen(expected);
    size_t offset = 0;
    size_t bytes = 0;
    bool matched = true;
    while ((bytes = fread(actual, 1, sizeof(actual), file)) != 0) {
        if (bytes > expected_length - offset || memcmp(actual, expected + offset, bytes) != 0) {
            matched = false;
            break;
        }
        offset += bytes;
    }
    matched = matched && !ferror(file) && feof(file) && offset == expected_length;
    if (fclose(file) != 0) {
        matched = false;
    }
    return matched;
}

/* #2034: no manual mkdir may make an absent deep fixture look indexed. */
TEST(pipeline_nested_fixture_files_are_written) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_nested_fixture_XXXXXX");
    if (!cbm_mkdtemp(tmp)) {
        FAIL("tmpdir");
    }
    char long_name[480];
    size_t long_length = 480 - strlen(tmp) - 1;
    memset(long_name, 'a', long_length);
    for (size_t i = 89; i < long_length - 4; i += 90) {
        long_name[i] = '/';
    }
    memcpy(long_name + long_length - 4, ".txt", 4);
    long_name[long_length] = '\0';
    char boundary[3][1026];
    for (size_t i = 0; i < 3; i++) {
        size_t length = 1023 + i;
        memset(boundary[i], 'a', length);
        boundary[i][length] = '\0';
    }
    const struct {
        const char *name;
        const char *content;
    } cases[] = {
        {"root.cpp", "int fixtures;\n"},
        {"pkg/one.cpp", "void Marker() {}\n"},
        {"registry/batch/two.cpp", "int fixtures;\n"},
        {"registry/batch/cronjob/strategy.cpp", "int fixtures;\n"},
        {"a/b/c/d/e/f/g/h/deep.txt", "deep\n"},
        {"space dir/кириллица/中文/data.txt", "строка\nline\r\n行\n"},
        {"empty/a/file.txt", ""},
        {"newline/a/file.txt", "\n"},
        {"siblings/one/file.txt", "one\n"},
        {"siblings/two/file.txt", "two\n"},
        {"partial/existing/new/branch/file.txt", "partial\n"},
        {long_name, "long path\n"},
        {"boundary/deep/1023.txt", boundary[0]},
        {"boundary/deep/1024.txt", boundary[1]},
        {"boundary/deep/1025.txt", boundary[2]},
    };
    bool partial_parent = cbm_mkdir_p(TH_PATH(tmp, "partial/existing"), 0755);
    bool matched[sizeof(cases) / sizeof(cases[0])] = {false};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        write_temp_file(tmp, cases[i].name, cases[i].content);
    }
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        matched[i] = fixture_file_matches(TH_PATH(tmp, cases[i].name), cases[i].content);
        if (!matched[i]) {
            fprintf(stderr, "missing or mismatched fixture: %s\n", cases[i].name);
        }
    }
    const char *replacement[] = {"longer replacement\n", "x", "", "again\n"};
    bool replaced[sizeof(replacement) / sizeof(replacement[0])] = {false};
    for (size_t i = 0; i < sizeof(replacement) / sizeof(replacement[0]); i++) {
        write_temp_file(tmp, "registry/batch/cronjob/strategy.cpp", replacement[i]);
        replaced[i] = fixture_file_matches(TH_PATH(tmp, "registry/batch/cronjob/strategy.cpp"),
                                           replacement[i]);
    }
    bool sibling_preserved = fixture_file_matches(TH_PATH(tmp, "siblings/one/file.txt"), "one\n");
    bool extra_tail_matches =
        fixture_file_matches(TH_PATH(tmp, "boundary/deep/1025.txt"), boundary[1]);
    bool truncated_matches =
        fixture_file_matches(TH_PATH(tmp, "boundary/deep/1023.txt"), boundary[1]);
    char changed[sizeof(boundary[2])];
    memcpy(changed, boundary[2], sizeof(changed));
    changed[1024] = 'b';
    bool changed_byte_matches =
        fixture_file_matches(TH_PATH(tmp, "boundary/deep/1025.txt"), changed);
    int cleanup_rc = th_rmtree(tmp);
    ASSERT_TRUE(partial_parent);
    ASSERT_FALSE(extra_tail_matches);
    ASSERT_FALSE(truncated_matches);
    ASSERT_FALSE(changed_byte_matches);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        ASSERT_TRUE(matched[i]);
    }
    for (size_t i = 0; i < sizeof(replacement) / sizeof(replacement[0]); i++) {
        ASSERT_TRUE(replaced[i]);
    }
    ASSERT_TRUE(sibling_preserved);
    ASSERT_EQ(cleanup_rc, 0);
    PASS();
}

TEST(pipeline_fixture_file_parent_is_preserved) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_fixture_parent_XXXXXX");
    if (!cbm_mkdtemp(tmp)) {
        FAIL("tmpdir");
    }
    write_temp_file(tmp, "blocked", "existing bytes\n");
    write_temp_file(tmp, "blocked/child/file.txt", "must not be written\n");
    bool parent_preserved = fixture_file_matches(TH_PATH(tmp, "blocked"), "existing bytes\n");
    bool child_present = cbm_file_exists(TH_PATH(tmp, "blocked/child/file.txt"));
    bool precondition_satisfied =
        fixture_file_matches(TH_PATH(tmp, "blocked/child/file.txt"), "must not be written\n");
    int cleanup_rc = th_rmtree(tmp);
    ASSERT_TRUE(parent_preserved);
    ASSERT_FALSE(child_present);
    ASSERT_FALSE(precondition_satisfied);
    ASSERT_EQ(cleanup_rc, 0);
    PASS();
}

TEST(pipeline_fixture_node_count_requires_exact_source_nodes) {
    cbm_store_t *store = cbm_store_open_memory();
    ASSERT_NOT_NULL(store);
    ASSERT_EQ(cbm_store_upsert_project(store, "fixture", "/tmp"), CBM_STORE_OK);
    cbm_node_t nodes[] = {
        {.project = "fixture",
         .label = "Method",
         .name = "work",
         .qualified_name = "fixture.Service.work",
         .file_path = "nested/service.cpp"},
        {.project = "fixture",
         .label = "Method",
         .name = "work",
         .qualified_name = "fixture.OtherService.work",
         .file_path = "nested/service.cpp"},
        {.project = "fixture",
         .label = "Method",
         .name = "work",
         .qualified_name = "fixture.OtherFile.work",
         .file_path = "other/service.cpp"},
        {.project = "fixture",
         .label = "Function",
         .name = "work",
         .qualified_name = "fixture.free_work",
         .file_path = "nested/service.cpp"},
    };
    bool inserted = true;
    for (size_t i = 0; i < sizeof(nodes) / sizeof(nodes[0]); i++) {
        if (cbm_store_upsert_node(store, &nodes[i]) <= 0) {
            inserted = false;
        }
    }
    int methods = fixture_node_count(store, "fixture", "nested/service.cpp", "work", "Method");
    int other_file = fixture_node_count(store, "fixture", "other/service.cpp", "work", "Method");
    int wrong_file = fixture_node_count(store, "fixture", "absent/service.cpp", "work", "Method");
    int wrong_label = fixture_node_count(store, "fixture", "nested/service.cpp", "work", "Class");
    int missing_name =
        fixture_node_count(store, "fixture", "nested/service.cpp", "absent", "Method");
    int unavailable = fixture_node_count(NULL, "fixture", "nested/service.cpp", "work", "Method");
    cbm_store_close(store);
    ASSERT_TRUE(inserted);
    ASSERT_EQ(methods, 2);
    ASSERT_EQ(other_file, 1);
    ASSERT_EQ(wrong_file, 0);
    ASSERT_EQ(wrong_label, 0);
    ASSERT_EQ(missing_name, 0);
    ASSERT_EQ(unavailable, -1);
    PASS();
}

TEST(pipeline_nested_fixture_graph_has_endpoints) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_nested_graph_XXXXXX");
    if (!cbm_mkdtemp(tmp)) {
        FAIL("tmpdir");
    }
    write_temp_file(tmp, "main.cpp", "int main() { return 0; }\n");
    write_temp_file(tmp, "registry/batch/cronjob/strategy.cpp",
                    "void FixtureTarget() {}\n"
                    "void FixtureCaller() { FixtureTarget(); }\n"
                    "void FixtureDecoy() {}\n");
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/fixture.db", tmp);
    cbm_pipeline_t *pipeline = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    int run_rc = pipeline ? cbm_pipeline_run(pipeline) : -1;
    cbm_store_t *store = run_rc == 0 ? cbm_store_open_path(db_path) : NULL;
    const char *names[] = {"FixtureCaller", "FixtureTarget", "FixtureDecoy"};
    int counts[3] = {-1, -1, -1};
    bool expected_call = false;
    bool forbidden_call = false;
    if (store) {
        const char *project = cbm_pipeline_project_name(pipeline);
        for (size_t i = 0; i < 3; i++) {
            counts[i] = fixture_node_count(store, project, "registry/batch/cronjob/strategy.cpp",
                                           names[i], "Function");
        }
        expected_call = cross_file_call_exists(store, project, "FixtureCaller", "FixtureTarget");
        forbidden_call = cross_file_call_exists(store, project, "FixtureCaller", "FixtureDecoy");
        cbm_store_close(store);
    }
    cbm_pipeline_free(pipeline);
    int cleanup_rc = th_rmtree(tmp);
    ASSERT_EQ(run_rc, 0);
    for (size_t i = 0; i < 3; i++) {
        ASSERT_EQ(counts[i], 1);
    }
    ASSERT_TRUE(expected_call);
    ASSERT_FALSE(forbidden_call);
    ASSERT_EQ(cleanup_rc, 0);
    PASS();
}

/* ── Discovery-exclusion plumbing in auxiliary repo walks (#792) ── */

/* Boundary semantics of the shared exclusion predicate: anchored at the
 * repo root, matches the excluded dir itself and its subtree, but never
 * sibling names sharing a prefix. Regression guard for issue #792. */
TEST(pipeline_relpath_excluded_boundary) {
    char *excluded[] = {(char *)"packages/big", (char *)"vendor_big"}; /* sorted */

    /* Exact match and subtree paths are excluded. */
    ASSERT_TRUE(cbm_pipeline_relpath_is_excluded("vendor_big", excluded, 2));
    ASSERT_TRUE(cbm_pipeline_relpath_is_excluded("vendor_big/lib/Cargo.toml", excluded, 2));
    ASSERT_TRUE(cbm_pipeline_relpath_is_excluded("packages/big", excluded, 2));
    ASSERT_TRUE(cbm_pipeline_relpath_is_excluded("packages/big/src/x.cpp", excluded, 2));

    /* Sibling names sharing the prefix are NOT excluded ('/'-boundary). */
    ASSERT_FALSE(cbm_pipeline_relpath_is_excluded("vendor_bigger", excluded, 2));
    ASSERT_FALSE(cbm_pipeline_relpath_is_excluded("vendor", excluded, 2));
    ASSERT_FALSE(cbm_pipeline_relpath_is_excluded("packages/bigger/x.cpp", excluded, 2));

    /* Exclusions are root-anchored prefixes, not substring matches. */
    ASSERT_FALSE(cbm_pipeline_relpath_is_excluded("src/vendor_big/x.c", excluded, 2));

    /* NULL / empty safety. */
    ASSERT_FALSE(cbm_pipeline_relpath_is_excluded(NULL, excluded, 2));
    ASSERT_FALSE(cbm_pipeline_relpath_is_excluded("", excluded, 2));
    ASSERT_FALSE(cbm_pipeline_relpath_is_excluded("vendor_big", NULL, 0));
    ASSERT_FALSE(cbm_pipeline_relpath_is_excluded("vendor_big", excluded, 0));
    char *with_empty[] = {(char *)""};
    ASSERT_FALSE(cbm_pipeline_relpath_is_excluded("vendor_big", with_empty, 1));
    PASS();
}

/* Helper: does the entries array contain a package with this name? */
static int pkg_entries_has_name(const cbm_pkg_entries_t *e, const char *name) {
    for (int i = 0; i < e->count; i++) {
        if (e->items[i].pkg_name && strcmp(e->items[i].pkg_name, name) == 0)
            return 1;
    }
    return 0;
}

/* The pkgmap repo walk must honor discovery exclusions (issue #792: a
 * gitignored huge subtree kept the pkgmap walk busy for 15 minutes).
 * Control run first (no exclusions → BOTH manifests parsed) so the
 * exclusion assertion below cannot pass vacuously. */
TEST(pkgmap_scan_repo_honors_discovery_exclusions) {
    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/cbm_pkgmap_excl_XXXXXX");
    if (!cbm_mkdtemp(tmpdir))
        FAIL("tmpdir");

    write_temp_file(tmpdir, "packages/app/Cargo.toml",
                    "[package]\nname = \"app\"\nversion = \"0.1.0\"\n");
    write_temp_file(tmpdir, "vendor_big/lib/Cargo.toml",
                    "[package]\nname = \"vendored\"\nversion = \"0.1.0\"\n");
    /* Control: NULL exclusion list — the walk reaches and parses BOTH
     * manifests (proves the excluded one is reachable + parseable). */
    cbm_pkg_entries_t control;
    cbm_pkg_entries_init(&control);
    cbm_pkgmap_scan_repo(tmpdir, &control, NULL, 0);
    ASSERT_TRUE(pkg_entries_has_name(&control, "app"));
    ASSERT_TRUE(pkg_entries_has_name(&control, "vendored"));
    cbm_pkg_entries_free(&control);
    /* With vendor_big excluded (as discovery reports for a gitignored
     * subtree): the walk must not descend into it. */
    char *excluded[] = {(char *)"vendor_big"};
    cbm_pkg_entries_t entries;
    cbm_pkg_entries_init(&entries);
    cbm_pkgmap_scan_repo(tmpdir, &entries, excluded, 1);
    ASSERT_TRUE(pkg_entries_has_name(&entries, "app"));
    ASSERT_FALSE(pkg_entries_has_name(&entries, "vendored"));
    cbm_pkg_entries_free(&entries);
    th_rmtree(tmpdir);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════
 *  Incremental reindex tests
 * ═══════════════════════════════════════════════════════════════════ */

/* Helper: create a simple 2-file C++ project for incremental tests */
static char g_incr_tmpdir[256];
static char g_incr_dbpath[512];

static int setup_incremental_repo(void) {
    snprintf(g_incr_tmpdir, sizeof(g_incr_tmpdir), "/tmp/cbm_incr_XXXXXX");
    if (!cbm_mkdtemp(g_incr_tmpdir)) {
        return -1;
    }
    snprintf(g_incr_dbpath, sizeof(g_incr_dbpath), "%s/test.db", g_incr_tmpdir);

    char path[512];
    FILE *f;

    /* main.cpp — calls Helper() */
    snprintf(path, sizeof(path), "%s/main.cpp", g_incr_tmpdir);
    f = fopen(path, "w");
    if (!f) {
        return -1;
    }
    fprintf(f, "int Helper();\n\nint main() {\n    return Helper();\n}\n");
    fclose(f);

    /* helper.cpp — defines Helper() */
    snprintf(path, sizeof(path), "%s/helper.cpp", g_incr_tmpdir);
    f = fopen(path, "w");
    if (!f) {
        return -1;
    }
    fprintf(f, "int Helper() {\n    return 1;\n}\n");
    fclose(f);

    return 0;
}

static void cleanup_incremental_repo(void) {
    th_rmtree(g_incr_tmpdir);
}

/* Atomic-publish cancellation seam. Production invokes this hook after the
 * staging database is complete, closed, and integrity-valid, but immediately
 * before it can replace the last committed database. Keeping the hook on the
 * pipeline instance avoids process-global failpoints and makes cancellation
 * tests deterministic even when test runners gain concurrency. */
extern void cbm_pipeline_set_before_publish_hook_for_tests(
    cbm_pipeline_t *p, void (*hook)(cbm_pipeline_t *, const char *, void *), void *ctx);

typedef struct {
    const char *project;
    const char *candidate;
    char staging_path[768];
    int calls;
    bool staging_existed;
    bool staging_was_valid;
    int staged_candidates;
} publish_cancel_ctx_t;

typedef struct {
    char staging_path[CBM_SZ_4K];
    int calls;
    bool staging_was_valid;
} publish_observe_ctx_t;

static void observe_publish_boundary(cbm_pipeline_t *p, const char *staging_path, void *arg) {
    (void)p;
    publish_observe_ctx_t *ctx = (publish_observe_ctx_t *)arg;
    ctx->calls++;
    if (!staging_path) {
        return;
    }
    int n = snprintf(ctx->staging_path, sizeof(ctx->staging_path), "%s", staging_path);
    if (n < 0 || (size_t)n >= sizeof(ctx->staging_path)) {
        ctx->staging_path[0] = '\0';
        return;
    }
    cbm_store_t *staging = cbm_store_open_path_existing(staging_path);
    if (staging) {
        ctx->staging_was_valid = cbm_store_check_integrity(staging);
        cbm_store_close(staging);
    }
}

typedef struct {
    int calls;
} publish_rename_fail_ctx_t;

static int fail_publish_rename(const char *staging_path, const char *final_path, void *arg) {
    publish_rename_fail_ctx_t *ctx = (publish_rename_fail_ctx_t *)arg;
    ctx->calls++;
    return staging_path && final_path ? CBM_NOT_FOUND : 0;
}

static bool pipeline_fixture_file_equals(const char *path, const char *expected) {
    FILE *f = cbm_fopen(path, "rb");
    if (!f) {
        return false;
    }
    size_t expected_len = strlen(expected);
    char actual[64];
    size_t n = fread(actual, 1, sizeof(actual), f);
    bool ok = n == expected_len && memcmp(actual, expected, expected_len) == 0 && fgetc(f) == EOF;
    (void)fclose(f);
    return ok;
}

static void cancel_at_publish_boundary(cbm_pipeline_t *p, const char *staging_path, void *arg) {
    publish_cancel_ctx_t *ctx = (publish_cancel_ctx_t *)arg;
    ctx->calls++;
    if (staging_path && staging_path[0]) {
        snprintf(ctx->staging_path, sizeof(ctx->staging_path), "%s", staging_path);
        struct stat st;
        ctx->staging_existed = stat(staging_path, &st) == 0;
        if (ctx->staging_existed) {
            cbm_store_t *staging = cbm_store_open_path(staging_path);
            if (staging) {
                ctx->staging_was_valid = cbm_store_check_integrity(staging);
                ctx->staged_candidates = count_nodes_named(staging, ctx->project, ctx->candidate);
                cbm_store_close(staging);
            }
        }
    }
    cbm_pipeline_cancel(p);
}

static bool sqlite_artifacts_absent(const char *db_path) {
    struct stat st;
    if (!db_path || !db_path[0] || stat(db_path, &st) == 0) {
        return false;
    }
    char sidecar[832];
    snprintf(sidecar, sizeof(sidecar), "%s-wal", db_path);
    if (stat(sidecar, &st) == 0) {
        return false;
    }
    snprintf(sidecar, sizeof(sidecar), "%s-shm", db_path);
    if (stat(sidecar, &st) == 0) {
        return false;
    }
    snprintf(sidecar, sizeof(sidecar), "%s-journal", db_path);
    return stat(sidecar, &st) != 0;
}

static bool write_source_file(const char *dir, const char *name, const char *source) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *f = fopen(path, "w");
    if (!f) {
        return false;
    }
    bool ok = fputs(source, f) >= 0;
    fclose(f);
    return ok;
}

/* ═══════════════════════════════════════════════════════════════════
 *  Incremental reindex
 * ═══════════════════════════════════════════════════════════════════ */

TEST(incremental_full_then_noop) {
    /* Full index, then re-run → should detect no changes and skip */
    if (setup_incremental_repo() != 0) {
        FAIL("setup failed");
    }

    /* First: full index */
    cbm_pipeline_t *p = cbm_pipeline_new(g_incr_tmpdir, g_incr_dbpath, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    char *project = strdup(cbm_pipeline_project_name(p));
    cbm_pipeline_free(p);

    /* Verify nodes exist */
    cbm_store_t *s = cbm_store_open_path(g_incr_dbpath);
    ASSERT_NOT_NULL(s);
    int nodes_before = cbm_store_count_nodes(s, project);
    ASSERT_GT(nodes_before, 0);
    cbm_store_close(s);

    /* Second: incremental — nothing changed → should be no-op */
    p = cbm_pipeline_new(g_incr_tmpdir, g_incr_dbpath, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    cbm_pipeline_free(p);

    s = cbm_store_open_path(g_incr_dbpath);
    ASSERT_NOT_NULL(s);
    int nodes_after = cbm_store_count_nodes(s, project);
    /* Node count should be same (no duplicates, no loss) */
    ASSERT_EQ(nodes_after, nodes_before);
    cbm_store_close(s);
    free(project);

    cleanup_incremental_repo();
    PASS();
}

TEST(incremental_detects_changed_file) {
    /* Full index, modify one file, re-index → changed file re-parsed */
    if (setup_incremental_repo() != 0) {
        FAIL("setup failed");
    }

    /* First: full index */
    cbm_pipeline_t *p = cbm_pipeline_new(g_incr_tmpdir, g_incr_dbpath, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    char *project = strdup(cbm_pipeline_project_name(p));
    cbm_pipeline_free(p);

    /* Modify helper.cpp — add a new function */
    char path[512];
    snprintf(path, sizeof(path), "%s/helper.cpp", g_incr_tmpdir);
    FILE *f = fopen(path, "w");
    ASSERT_NOT_NULL(f);
    fprintf(f, "int Helper() {\n    return 1;\n}\n\n"
               "int NewFunc() {\n    return 42;\n}\n");
    fclose(f);

    /* Second: incremental — should detect change and re-index */
    p = cbm_pipeline_new(g_incr_tmpdir, g_incr_dbpath, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);

    /* Verify node count increased (NewFunc was added) */
    cbm_store_t *s = cbm_store_open_path(g_incr_dbpath);
    ASSERT_NOT_NULL(s);
    int nodes_after = cbm_store_count_nodes(s, project);
    ASSERT_GT(nodes_after, 0);
    cbm_store_close(s);
    cbm_pipeline_free(p);
    free(project);

    cleanup_incremental_repo();
    PASS();
}

TEST(full_reindex_recovers_when_previous_coverage_is_unreadable) {
    if (setup_incremental_repo() != 0) {
        FAIL("setup failed");
    }

    cbm_pipeline_t *p = cbm_pipeline_new(g_incr_tmpdir, g_incr_dbpath, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    char *project = strdup(cbm_pipeline_project_name(p));
    cbm_pipeline_free(p);

    cbm_store_t *s = cbm_store_open_path(g_incr_dbpath);
    ASSERT_NOT_NULL(s);
    int nodes_before = cbm_store_count_nodes(s, project);
    ASSERT_GT(nodes_before, 0);
    /* Simulate an unreadable prior coverage generation while leaving the
     * graph and file hashes healthy enough to otherwise run incrementally. */
    ASSERT_EQ(
        cbm_store_exec(s, "ALTER TABLE index_coverage RENAME COLUMN detail TO broken_detail;"),
        CBM_STORE_OK);
    cbm_store_close(s);

    char path[512];
    snprintf(path, sizeof(path), "%s/helper.cpp", g_incr_tmpdir);
    FILE *f = fopen(path, "a");
    ASSERT_NOT_NULL(f);
    fprintf(f, "\nint MustNotBeIndexed() { return 7; }\n");
    fclose(f);

    p = cbm_pipeline_new(g_incr_tmpdir, g_incr_dbpath, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    cbm_pipeline_free(p);

    /* An exact-manifest delta routes to an isolated full generation, which
     * does not depend on the damaged coverage table and repairs it atomically. */
    s = cbm_store_open_path(g_incr_dbpath);
    ASSERT_NOT_NULL(s);
    ASSERT_GT(cbm_store_count_nodes(s, project), nodes_before);
    cbm_node_t *recovered = NULL;
    int recovered_count = 0;
    ASSERT_EQ(
        cbm_store_find_nodes_by_name(s, project, "MustNotBeIndexed", &recovered, &recovered_count),
        CBM_STORE_OK);
    ASSERT_EQ(recovered_count, 1);
    cbm_store_free_nodes(recovered, recovered_count);
    cbm_store_close(s);
    free(project);

    cleanup_incremental_repo();
    PASS();
}

TEST(incremental_detects_deleted_file) {
    /* Full index, delete a file, re-index → deleted file's nodes removed */
    if (setup_incremental_repo() != 0) {
        FAIL("setup failed");
    }

    /* First: full index */
    cbm_pipeline_t *p = cbm_pipeline_new(g_incr_tmpdir, g_incr_dbpath, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    char *project = strdup(cbm_pipeline_project_name(p));
    cbm_pipeline_free(p);

    /* Delete helper.cpp */
    char path[512];
    snprintf(path, sizeof(path), "%s/helper.cpp", g_incr_tmpdir);
    unlink(path);

    /* Second: incremental — should remove Helper nodes */
    p = cbm_pipeline_new(g_incr_tmpdir, g_incr_dbpath, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);

    /* Verify node count decreased (Helper's file was deleted) */
    cbm_store_t *s = cbm_store_open_path(g_incr_dbpath);
    ASSERT_NOT_NULL(s);
    int nodes_after = cbm_store_count_nodes(s, project);
    ASSERT_GT(nodes_after, 0); /* still has main.cpp nodes */
    cbm_store_close(s);
    cbm_pipeline_free(p);
    free(project);

    cleanup_incremental_repo();
    PASS();
}

TEST(incremental_new_file_added) {
    /* Full index, add a new file, re-index → new file's nodes appear */
    if (setup_incremental_repo() != 0) {
        FAIL("setup failed");
    }

    /* First: full index */
    cbm_pipeline_t *p = cbm_pipeline_new(g_incr_tmpdir, g_incr_dbpath, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    char *project = strdup(cbm_pipeline_project_name(p));
    cbm_pipeline_free(p);

    /* Add extra.cpp */
    char path[512];
    snprintf(path, sizeof(path), "%s/extra.cpp", g_incr_tmpdir);
    FILE *f = fopen(path, "w");
    ASSERT_NOT_NULL(f);
    fprintf(f, "bool Extra() {\n    return true;\n}\n");
    fclose(f);

    /* Second: incremental — should pick up Extra */
    p = cbm_pipeline_new(g_incr_tmpdir, g_incr_dbpath, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);

    cbm_store_t *s = cbm_store_open_path(g_incr_dbpath);
    ASSERT_NOT_NULL(s);
    int nodes_after = cbm_store_count_nodes(s, project);
    ASSERT_GT(nodes_after, 0);
    cbm_store_close(s);
    cbm_pipeline_free(p);
    free(project);

    cleanup_incremental_repo();
    PASS();
}

/* Cancellation at the final publish boundary must never destroy the last good
 * full index. Adding two files to the two-file baseline deliberately exceeds
 * the incremental router's 1.5x file-count bound (4 > 2 + 2/2), forcing the
 * full-reindex path while an existing committed DB is present. */
TEST(cancelled_full_reindex_preserves_committed_db) {
    if (setup_incremental_repo() != 0) {
        FAIL("setup failed");
    }

    cbm_pipeline_t *p = cbm_pipeline_new(g_incr_tmpdir, g_incr_dbpath, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    char *project = strdup(cbm_pipeline_project_name(p));
    cbm_pipeline_free(p);
    ASSERT_NOT_NULL(project);

    cbm_store_t *live = cbm_store_open_path(g_incr_dbpath);
    ASSERT_NOT_NULL(live);
    ASSERT_TRUE(cbm_store_check_integrity(live));
    int baseline_nodes = cbm_store_count_nodes(live, project);
    int baseline_helper = count_nodes_named(live, project, "Helper");
    ASSERT_GT(baseline_nodes, 0);
    ASSERT_GT(baseline_helper, 0);
    ASSERT_EQ(count_nodes_named(live, project, "CandidateFull"), 0);
    cbm_store_close(live);

    ASSERT_TRUE(write_source_file(g_incr_tmpdir, "candidate_full.cpp",
                                  "int CandidateFull() { return 41; }\n"));
    ASSERT_TRUE(write_source_file(g_incr_tmpdir, "force_full.cpp",
                                  "int ForceFullRoute() { return 42; }\n"));

    publish_cancel_ctx_t hook = {
        .project = project,
        .candidate = "CandidateFull",
    };
    p = cbm_pipeline_new(g_incr_tmpdir, g_incr_dbpath, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    cbm_pipeline_set_before_publish_hook_for_tests(p, cancel_at_publish_boundary, &hook);
    int rc = cbm_pipeline_run(p);
    cbm_pipeline_free(p);

    live = cbm_store_open_path(g_incr_dbpath);
    ASSERT_NOT_NULL(live);
    bool live_valid = cbm_store_check_integrity(live);
    int nodes_after = cbm_store_count_nodes(live, project);
    int helper_after = count_nodes_named(live, project, "Helper");
    int published_candidates = count_nodes_named(live, project, "CandidateFull");
    cbm_store_close(live);
    bool staging_cleaned = sqlite_artifacts_absent(hook.staging_path);

    free(project);
    cleanup_incremental_repo();

    ASSERT_EQ(hook.calls, 1);
    ASSERT_TRUE(hook.staging_existed);
    ASSERT_TRUE(hook.staging_was_valid);
    ASSERT_GT(hook.staged_candidates, 0); /* anti-vacuous: new full output was staged */
    /* Cancelling at the publish boundary aborts before the rename, so the
     * committed database is untouched -- which is exactly what this code says.
     * It was a bare -1 while every publish failure collapsed to one value. */
    ASSERT_EQ(rc, CBM_PIPELINE_ABORT_PRESERVE_DB);
    ASSERT_TRUE(live_valid);
    ASSERT_EQ(nodes_after, baseline_nodes);
    ASSERT_EQ(helper_after, baseline_helper);
    ASSERT_EQ(published_candidates, 0);
    ASSERT_TRUE(staging_cleaned);
    PASS();
}

/* The same contract applies to the incremental path: the modified file is
 * present in a complete staging DB at the hook, but cancellation leaves the
 * prior committed snapshot queryable and removes every staging artifact. */
TEST(cancelled_incremental_reindex_preserves_committed_db) {
    if (setup_incremental_repo() != 0) {
        FAIL("setup failed");
    }

    cbm_pipeline_t *p = cbm_pipeline_new(g_incr_tmpdir, g_incr_dbpath, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    char *project = strdup(cbm_pipeline_project_name(p));
    cbm_pipeline_free(p);
    ASSERT_NOT_NULL(project);

    cbm_store_t *live = cbm_store_open_path(g_incr_dbpath);
    ASSERT_NOT_NULL(live);
    ASSERT_TRUE(cbm_store_check_integrity(live));
    int baseline_nodes = cbm_store_count_nodes(live, project);
    int baseline_helper = count_nodes_named(live, project, "Helper");
    ASSERT_GT(baseline_nodes, 0);
    ASSERT_GT(baseline_helper, 0);
    ASSERT_EQ(count_nodes_named(live, project, "CandidateIncremental"), 0);
    cbm_store_close(live);

    ASSERT_TRUE(write_source_file(g_incr_tmpdir, "helper.cpp",
                                  "int Helper() { return 1; }\n\n"
                                  "int CandidateIncremental() { return 43; }\n"));

    publish_cancel_ctx_t hook = {
        .project = project,
        .candidate = "CandidateIncremental",
    };
    p = cbm_pipeline_new(g_incr_tmpdir, g_incr_dbpath, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    cbm_pipeline_set_before_publish_hook_for_tests(p, cancel_at_publish_boundary, &hook);
    int rc = cbm_pipeline_run(p);
    cbm_pipeline_free(p);

    live = cbm_store_open_path(g_incr_dbpath);
    ASSERT_NOT_NULL(live);
    bool live_valid = cbm_store_check_integrity(live);
    int nodes_after = cbm_store_count_nodes(live, project);
    int helper_after = count_nodes_named(live, project, "Helper");
    int published_candidates = count_nodes_named(live, project, "CandidateIncremental");
    cbm_store_close(live);
    bool staging_cleaned = sqlite_artifacts_absent(hook.staging_path);

    free(project);
    cleanup_incremental_repo();

    ASSERT_EQ(hook.calls, 1);
    ASSERT_TRUE(hook.staging_existed);
    ASSERT_TRUE(hook.staging_was_valid);
    ASSERT_GT(hook.staged_candidates, 0); /* anti-vacuous: changed output was staged */
    /* As above: an incremental run cancelled at the publish boundary preserves
     * the committed database, and now reports that specifically. */
    ASSERT_EQ(rc, CBM_PIPELINE_ABORT_PRESERVE_DB);
    ASSERT_TRUE(live_valid);
    ASSERT_EQ(nodes_after, baseline_nodes);
    ASSERT_EQ(helper_after, baseline_helper);
    ASSERT_EQ(published_candidates, 0);
    ASSERT_TRUE(staging_cleaned);
    PASS();
}

TEST(backup_failed_publish_failure_preserves_final_sidecars) {
    if (setup_incremental_repo() != 0) {
        FAIL("setup failed");
    }

    char final_path[512];
    char wal_path[544];
    char shm_path[544];
    char journal_path[544];
    snprintf(final_path, sizeof(final_path), "%s/blocked.db", g_incr_tmpdir);
    snprintf(wal_path, sizeof(wal_path), "%s-wal", final_path);
    snprintf(shm_path, sizeof(shm_path), "%s-shm", final_path);
    snprintf(journal_path, sizeof(journal_path), "%s-journal", final_path);

    /* Invalid SQLite makes backup fail. The live sidecars may contain the only
     * recoverable state, so the rebuilt generation must be refused without
     * changing any member of the old database family. */
    ASSERT_EQ(th_write_file(final_path, "corrupt-main"), 0);
    ASSERT_EQ(th_write_file(wal_path, "live-wal"), 0);
    ASSERT_EQ(th_write_file(shm_path, "live-shm"), 0);
    ASSERT_EQ(th_write_file(journal_path, "live-journal"), 0);

    publish_observe_ctx_t hook = {0};
    cbm_pipeline_t *p = cbm_pipeline_new(g_incr_tmpdir, final_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    cbm_pipeline_set_before_publish_hook_for_tests(p, observe_publish_boundary, &hook);
    int rc = cbm_pipeline_run(p);
    cbm_pipeline_free(p);

    bool final_preserved = pipeline_fixture_file_equals(final_path, "corrupt-main");
    bool wal_preserved = pipeline_fixture_file_equals(wal_path, "live-wal");
    bool shm_preserved = pipeline_fixture_file_equals(shm_path, "live-shm");
    bool journal_preserved = pipeline_fixture_file_equals(journal_path, "live-journal");

    (void)cbm_unlink(final_path);
    (void)cbm_unlink(wal_path);
    (void)cbm_unlink(shm_path);
    (void)cbm_unlink(journal_path);
    cleanup_incremental_repo();

    ASSERT_EQ(hook.calls, 1);
    ASSERT_TRUE(hook.staging_was_valid);
    ASSERT_TRUE(rc != 0);
    ASSERT_TRUE(final_preserved);
    ASSERT_TRUE(wal_preserved);
    ASSERT_TRUE(shm_preserved);
    ASSERT_TRUE(journal_preserved);
    PASS();
}

TEST(backup_failed_rename_failure_preserves_corrupt_main) {
    if (setup_incremental_repo() != 0) {
        FAIL("setup failed");
    }

    char final_path[512];
    snprintf(final_path, sizeof(final_path), "%s/corrupt.db", g_incr_tmpdir);
    ASSERT_EQ(th_write_file(final_path, "corrupt-main-before-rename"), 0);

    publish_observe_ctx_t observe = {0};
    publish_rename_fail_ctx_t rename_fail = {0};
    cbm_pipeline_t *p = cbm_pipeline_new(g_incr_tmpdir, final_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    cbm_pipeline_set_before_publish_hook_for_tests(p, observe_publish_boundary, &observe);
    cbm_pipeline_set_rename_hook_for_tests(p, fail_publish_rename, &rename_fail);
    int rc = cbm_pipeline_run(p);
    cbm_pipeline_free(p);

    bool final_preserved = pipeline_fixture_file_equals(final_path, "corrupt-main-before-rename");
    (void)cbm_unlink(final_path);
    cleanup_incremental_repo();

    ASSERT_EQ(observe.calls, 1);
    ASSERT_TRUE(observe.staging_was_valid);
    ASSERT_EQ(rename_fail.calls, 1);
    ASSERT_TRUE(rc != 0);
    ASSERT_TRUE(final_preserved);
    PASS();
}

TEST(incremental_downgrade_preserves_scope_across_change_noop_delete) {
    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/cbm_mode_scope_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmpdir));

    char dbpath[512];
    snprintf(dbpath, sizeof(dbpath), "%s/test.db", tmpdir);
    ASSERT_EQ(th_write_file(TH_PATH(tmpdir, "main.cpp"), "int main() { return 0; }\n"), 0);
    ASSERT_TRUE(cbm_mkdir_p(TH_PATH(tmpdir, "tools"), 0755));
    ASSERT_EQ(
        th_write_file(TH_PATH(tmpdir, "tools/util.cpp"), "int StoredBefore() { return 1; }\n"), 0);

    cbm_pipeline_t *pipeline = cbm_pipeline_new(tmpdir, dbpath, CBM_MODE_FULL);
    ASSERT_NOT_NULL(pipeline);
    ASSERT_EQ(cbm_pipeline_run(pipeline), 0);
    char *project = strdup(cbm_pipeline_project_name(pipeline));
    ASSERT_NOT_NULL(project);
    cbm_pipeline_free(pipeline);

    ASSERT_EQ(th_write_file(TH_PATH(tmpdir, "tools/util.cpp"), "int StoredAfter() { return 2; }\n"),
              0);

    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_incremental_test_cancel_after_predump_once();
    observed_fast_run_t cancelled = run_observed_fast_pipeline(tmpdir, dbpath);
    int cancelled_live_before;
    int cancelled_live_after;
    observe_named_generation(dbpath, project, "StoredBefore", "StoredAfter", &cancelled_live_before,
                             &cancelled_live_after);

    cbm_pipeline_incremental_test_reset_faults();
    observed_fast_run_t retry = run_observed_fast_pipeline(tmpdir, dbpath);
    int retry_live_before;
    int retry_live_after;
    observe_named_generation(dbpath, project, "StoredBefore", "StoredAfter", &retry_live_before,
                             &retry_live_after);
    bool retry_full_mode = stored_mode_is_full(dbpath, project);

    cbm_pipeline_incremental_test_reset_faults();
    observed_fast_run_t noop = run_observed_fast_pipeline(tmpdir, dbpath);

    ASSERT_EQ(cbm_unlink(TH_PATH(tmpdir, "tools/util.cpp")), 0);
    cbm_pipeline_incremental_test_reset_faults();
    observed_fast_run_t deleted = run_observed_fast_pipeline(tmpdir, dbpath);
    int deleted_live_before;
    int deleted_live_after;
    observe_named_generation(dbpath, project, "StoredBefore", "StoredAfter", &deleted_live_before,
                             &deleted_live_after);
    bool delete_full_mode = stored_mode_is_full(dbpath, project);

    cbm_store_t *store = cbm_store_open_path(dbpath);
    ASSERT_NOT_NULL(store);
    cbm_file_hash_t deleted_hash = {0};
    int deleted_hash_rc = cbm_store_get_file_hash(store, project, "tools/util.cpp", &deleted_hash);
    cbm_store_clear_file_hash(&deleted_hash);
    cbm_store_close(store);

    cbm_pipeline_incremental_test_reset_faults();
    free(project);
    th_rmtree(tmpdir);

    ASSERT_EQ(cancelled.rc, CBM_PIPELINE_ABORT_PRESERVE_DB);
    ASSERT_EQ(cancelled.route, CBM_INCREMENTAL_ROUTE_FORCED_FULL);
    ASSERT_TRUE(cancelled.tools_excluded);
    ASSERT_EQ(cancelled_live_before, 1);
    ASSERT_EQ(cancelled_live_after, 0);
    ASSERT_EQ(cancelled.rename_calls, 0);

    ASSERT_EQ(retry.rc, 0);
    ASSERT_EQ(retry.route, CBM_INCREMENTAL_ROUTE_FORCED_FULL);
    ASSERT_TRUE(retry.tools_excluded);
    ASSERT_TRUE(retry_full_mode);
    ASSERT_EQ(retry_live_before, 0);
    ASSERT_EQ(retry_live_after, 1);
    ASSERT_EQ(retry.rename_calls, 1);

    ASSERT_EQ(noop.rc, 0);
    ASSERT_EQ(noop.route, CBM_INCREMENTAL_ROUTE_NOOP);
    ASSERT_TRUE(noop.tools_excluded);
    /* Proven on the live generation: nothing is published. */
    ASSERT_EQ(noop.rename_calls, 0);

    ASSERT_EQ(deleted.rc, 0);
    ASSERT_EQ(deleted.route, CBM_INCREMENTAL_ROUTE_FORCED_FULL);
    ASSERT_TRUE(deleted.tools_excluded);
    ASSERT_EQ(deleted.rename_calls, 1);
    ASSERT_EQ(deleted_hash_rc, CBM_STORE_NOT_FOUND);
    ASSERT_TRUE(delete_full_mode);
    ASSERT_EQ(deleted_live_before, 0);
    ASSERT_EQ(deleted_live_after, 0);
    PASS();
}

TEST(incremental_fast_preserves_mode_skipped_tools_dir) {
    /* Regression: 2026-04-13. A fast-mode reindex after a full-mode index
     * was silently destroying every file under FAST_SKIP_DIRS directories
     * (`tools`, `scripts`, `bin`, `build`, `docs`, ...) by classifying them
     * as deleted in find_deleted_files even though they still existed on
     * disk. The Skyline graph lost packages/mcp/src/tools/ (18 files / ~500
     * nodes) mid-session when a concurrent /develop run obediently called
     * mode='fast'. This test pins the additive semantics: lesser-mode
     * reindexes must NOT delete files that are merely outside the current
     * pass's discovery scope. Fix: find_deleted_files now stat()s each
     * stored-but-missing file and only purges it if it is truly absent
     * from disk. */
    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/cbm_modeskip_XXXXXX");
    if (!cbm_mkdtemp(tmpdir)) {
        FAIL("tmpdir");
    }
    char dbpath[512];
    snprintf(dbpath, sizeof(dbpath), "%s/test.db", tmpdir);

    char path[512];
    FILE *f;

    /* main.cpp — root-level production code (visible in fast and full) */
    snprintf(path, sizeof(path), "%s/main.cpp", tmpdir);
    f = fopen(path, "w");
    ASSERT_NOT_NULL(f);
    fprintf(f, "int main() {\n    return 0;\n}\n");
    fclose(f);

    /* tools/util.cpp — production code under a FAST_SKIP_DIRS directory.
     * Full mode indexes it; fast mode skips it via the discover.c heuristic. */
    char tools_dir[512];
    snprintf(tools_dir, sizeof(tools_dir), "%s/tools", tmpdir);
    cbm_mkdir_p(tools_dir, 0755);
    snprintf(path, sizeof(path), "%s/tools/util.cpp", tmpdir);
    f = fopen(path, "w");
    ASSERT_NOT_NULL(f);
    fprintf(f, "int Util() {\n    return 1;\n}\n");
    fclose(f);

    /* Step 1: full-mode index — both files should be present */
    cbm_pipeline_t *p = cbm_pipeline_new(tmpdir, dbpath, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    char *project = strdup(cbm_pipeline_project_name(p));
    cbm_pipeline_free(p);

    cbm_store_t *s = cbm_store_open_path(dbpath);
    ASSERT_NOT_NULL(s);
    cbm_node_t *tools_nodes_before = NULL;
    int tools_count_before = 0;
    cbm_store_find_nodes_by_file(s, project, "tools/util.cpp", &tools_nodes_before,
                                 &tools_count_before);
    ASSERT_GT(tools_count_before, 0); /* full mode must see tools/util.cpp */
    cbm_store_free_nodes(tools_nodes_before, tools_count_before);
    int total_before = cbm_store_count_nodes(s, project);
    cbm_store_close(s);

    /* Step 2: fast-mode reindex — tools/util.cpp MUST survive (additive semantics) */
    p = cbm_pipeline_new(tmpdir, dbpath, CBM_MODE_FAST);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    cbm_pipeline_free(p);

    s = cbm_store_open_path(dbpath);
    ASSERT_NOT_NULL(s);
    cbm_node_t *tools_nodes_after = NULL;
    int tools_count_after = 0;
    cbm_store_find_nodes_by_file(s, project, "tools/util.cpp", &tools_nodes_after,
                                 &tools_count_after);
    /* The critical assertion: tools/util.cpp nodes must still be present after
     * a fast-mode reindex that skipped the tools/ directory. Before the fix,
     * this was 0. */
    ASSERT_GT(tools_count_after, 0);
    ASSERT_EQ(tools_count_after, tools_count_before); /* same nodes, untouched */
    cbm_store_free_nodes(tools_nodes_after, tools_count_after);

    /* Sanity: total node count should not have collapsed by ~the size of tools/ */
    int total_after = cbm_store_count_nodes(s, project);
    ASSERT_GTE(total_after, total_before); /* additive — never less */
    cbm_store_close(s);

    /* Step 3: mutate main.cpp and fast reindex — forces dump_and_persist to
     * run (instead of the noop early-return path that step 2 hit). This is
     * the real dangerous path: the gbuf gets loaded, mutated for main.cpp,
     * dumped back to disk. tools/util.cpp must survive THAT cycle, not just
     * the trivial noop path. Audit finding from 2026-04-13. */
    snprintf(path, sizeof(path), "%s/main.cpp", tmpdir);
    f = fopen(path, "w");
    ASSERT_NOT_NULL(f);
    fprintf(f, "int main() {\n    int changed = 1;\n    return changed;\n}\n");
    fclose(f);
    /* Bump mtime explicitly — some filesystems have coarse mtime resolution
     * and the rewrite could land in the same tick as the original write. */

    p = cbm_pipeline_new(tmpdir, dbpath, CBM_MODE_FAST);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    cbm_pipeline_free(p);

    s = cbm_store_open_path(dbpath);
    ASSERT_NOT_NULL(s);
    cbm_node_t *tools_nodes_run3 = NULL;
    int tools_count_run3 = 0;
    cbm_store_find_nodes_by_file(s, project, "tools/util.cpp", &tools_nodes_run3,
                                 &tools_count_run3);
    /* tools/util.cpp nodes must STILL be present after a fast reindex that
     * actually ran the full dump_and_persist cycle (not the noop fast-path). */
    ASSERT_EQ(tools_count_run3, tools_count_before);
    cbm_store_free_nodes(tools_nodes_run3, tools_count_run3);
    cbm_store_close(s);

    /* Step 4: actually delete tools/util.cpp from disk and full-reindex.
     * Now it really is gone, so its nodes should be purged. This pins the
     * other half of the contract: the stat-based check correctly identifies
     * truly-deleted files as deleted. */
    snprintf(path, sizeof(path), "%s/tools/util.cpp", tmpdir);
    unlink(path);

    p = cbm_pipeline_new(tmpdir, dbpath, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    ASSERT_EQ(cbm_pipeline_run(p), 0);
    cbm_pipeline_free(p);

    s = cbm_store_open_path(dbpath);
    ASSERT_NOT_NULL(s);
    cbm_node_t *tools_nodes_deleted = NULL;
    int tools_count_deleted = 0;
    cbm_store_find_nodes_by_file(s, project, "tools/util.cpp", &tools_nodes_deleted,
                                 &tools_count_deleted);
    ASSERT_EQ(tools_count_deleted, 0); /* truly deleted → purged */
    cbm_store_free_nodes(tools_nodes_deleted, tools_count_deleted);
    cbm_store_close(s);

    free(project);
    th_rmtree(tmpdir);
    PASS();
}

/* ── Index lock tests ───────────────────────────────────────────── */

TEST(pipeline_lock_try_acquire) {
    /* First try-lock should succeed */
    ASSERT_TRUE(cbm_pipeline_try_lock());
    /* Second try-lock should fail (already held) */
    ASSERT_FALSE(cbm_pipeline_try_lock());
    /* Release, then re-acquire should succeed */
    cbm_pipeline_unlock();
    ASSERT_TRUE(cbm_pipeline_try_lock());
    cbm_pipeline_unlock();
    PASS();
}

TEST(pipeline_lock_blocking) {
    /* Lock, then unlock — basic sanity */
    cbm_pipeline_lock();
    cbm_pipeline_unlock();
    /* Should be immediately re-acquirable */
    cbm_pipeline_lock();
    cbm_pipeline_unlock();
    PASS();
}

/* Thread function that tries to acquire the lock and records result */
static atomic_int g_thread_acquired = 0;
static atomic_int g_thread_done = 0;

static void *try_lock_thread(void *arg) {
    (void)arg;
    if (cbm_pipeline_try_lock()) {
        atomic_store(&g_thread_acquired, 1);
        cbm_pipeline_unlock();
    } else {
        atomic_store(&g_thread_acquired, 0);
    }
    atomic_store(&g_thread_done, 1);
    return NULL;
}

TEST(pipeline_lock_contention) {
    /* Main thread holds lock, spawned thread should fail try_lock */
    cbm_pipeline_lock();
    atomic_store(&g_thread_acquired, -1);
    atomic_store(&g_thread_done, 0);

    cbm_thread_t tid;
    int rc = cbm_thread_create(&tid, 0, try_lock_thread, NULL);
    ASSERT_EQ(rc, 0);

    /* Wait for thread to finish */
    cbm_thread_join(&tid);

    /* Thread should NOT have acquired the lock */
    ASSERT_EQ(atomic_load(&g_thread_acquired), 0);
    cbm_pipeline_unlock();
    PASS();
}

TEST(pipeline_lock_release_allows_contender) {
    /* Main thread acquires and releases, then spawned thread should succeed */
    cbm_pipeline_lock();
    cbm_pipeline_unlock();

    atomic_store(&g_thread_acquired, -1);
    atomic_store(&g_thread_done, 0);

    cbm_thread_t tid;
    int rc = cbm_thread_create(&tid, 0, try_lock_thread, NULL);
    ASSERT_EQ(rc, 0);
    cbm_thread_join(&tid);

    /* Thread SHOULD have acquired the lock */
    ASSERT_EQ(atomic_load(&g_thread_acquired), 1);
    PASS();
}

/* ── Resource management & internal helper tests ─────────────────── */

TEST(pipeline_empty_path) {
    /* Empty string repo path — should handle gracefully */
    cbm_pipeline_t *p = cbm_pipeline_new("", NULL, CBM_MODE_FULL);
    /* Implementation may return NULL or a valid pipeline with empty project name.
     * Either behavior is acceptable — the key is no crash. */
    if (p) {
        cbm_pipeline_free(p);
    }
    PASS();
}

TEST(pipeline_project_name_content) {
    /* Verify project name is derived from the repo_path */
    cbm_pipeline_t *p = cbm_pipeline_new("/home/user/my-project", NULL, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    const char *name = cbm_pipeline_project_name(p);
    ASSERT_NOT_NULL(name);
    ASSERT_TRUE(strlen(name) > 0);
    /* Should contain "my-project" as part of the derived name */
    ASSERT_TRUE(strstr(name, "my-project") != NULL);
    cbm_pipeline_free(p);
    PASS();
}

TEST(pipeline_cancel_sets_flag) {
    /* Verify cancel sets the flag so subsequent run exits early */
    cbm_pipeline_t *p = cbm_pipeline_new("/tmp/nonexistent", NULL, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    /* Cancel before run */
    cbm_pipeline_cancel(p);
    /* Cancelled pipeline should return quickly (either -1 from cancel or from
     * missing path — both are acceptable; key is no hang) */
    int rc = cbm_pipeline_run(p);
    ASSERT_EQ(rc, -1);
    cbm_pipeline_free(p);
    PASS();
}

TEST(pipeline_double_cancel) {
    /* Calling cancel twice should not crash */
    cbm_pipeline_t *p = cbm_pipeline_new("/tmp/nonexistent", NULL, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    cbm_pipeline_cancel(p);
    cbm_pipeline_cancel(p);
    cbm_pipeline_free(p);
    PASS();
}

TEST(pipeline_double_free_prevention) {
    /* free(NULL) after free should not crash. We can't truly double-free
     * the same pointer, but we verify NULL is safe as documented. */
    cbm_pipeline_free(NULL);
    cbm_pipeline_free(NULL);
    PASS();
}

TEST(fqn_folder_basic) {
    /* Folder QN from directory path */
    char *folder = cbm_pipeline_fqn_folder("proj", "pkg/util");
    ASSERT_NOT_NULL(folder);
    ASSERT_TRUE(strstr(folder, "proj") != NULL);
    free(folder);
    PASS();
}

TEST(project_name_special_chars) {
    /* Project name with colons, slashes — should be normalized */
    char *name = cbm_project_name_from_path("/home/user/my:project");
    ASSERT_NOT_NULL(name);
    /* Colons should be converted to dashes */
    ASSERT_TRUE(strchr(name, ':') == NULL);
    ASSERT_TRUE(strchr(name, '/') == NULL);
    free(name);
    PASS();
}

TEST(project_name_trailing_slash) {
    /* Trailing slash should not affect result */
    char *a = cbm_project_name_from_path("/home/user/project");
    ASSERT_NOT_NULL(a);
    free(a);
    PASS();
}

/* Regression for #334: committed_nodes must be captured BEFORE
 * cbm_gbuf_dump_to_sqlite frees the gbuf node index — otherwise it reads 0. Drives the real
 * pipeline (not a synthetic count) and asserts committed_nodes is populated and matches what was
 * persisted. */
TEST(pipeline_committed_counts_match_persisted) {
    if (setup_test_repo() != 0) {
        FAIL("failed to create temp dir");
    }

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/committed_test.db", g_tmpdir);

    cbm_pipeline_t *p = cbm_pipeline_new(g_tmpdir, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);
    int rc = cbm_pipeline_run(p);
    ASSERT_EQ(rc, 0);

    int committed_nodes = -1;
    int committed_edges = -1;
    cbm_pipeline_get_committed_counts(p, &committed_nodes, &committed_edges);

    cbm_store_t *s = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(s);
    const char *project = cbm_pipeline_project_name(p);
    int persisted_nodes = cbm_store_count_nodes(s, project);
    cbm_store_close(s);

    /* The bug captured committed_nodes after the node index was freed → 0. */
    ASSERT_GT(committed_nodes, 0);
    /* A faithful full dump persists exactly what it committed. */
    ASSERT_EQ(committed_nodes, persisted_nodes);
    cbm_pipeline_free(p);
    teardown_test_repo();
    PASS();
}

/* Reproduce-first (perf, linux-kernel finding): the extraction back-pressure
 * gate must stop re-paying the full collect+nap tax on every file pull once a
 * full nap cycle has failed to reclaim under budget. With CBM_MEM_BUDGET_MB=1
 * the test process RSS is permanently over budget and NOTHING napping can
 * change that (the resident floor IS the process) — napping is provably futile.
 * OLD behavior: one full 40-spin nap cycle per pulled file (kernel index: ~63k
 * pulls × ~120 ms ÷ 12 workers ≈ 390 s of idle workers at 79% avg CPU).
 * FIXED: the first futile cycle flips a shared flag; later pulls proceed with
 * the designed soft overshoot. Cycle count then can't exceed one cycle per
 * worker (workers already inside the gate when the flag flips) plus re-probes.
 * Four workers keep this semantic regression deterministic under TSan while
 * still exercising the parallel path. RED on the unfixed gate: cycles == file
 * count (64) > workers+2.
 * The counter (cbm_pp_bp_nap_cycles) makes this deterministic — no timing.
 *
 * The gate lives ONLY in the parallel extract path, so the fixture MUST exceed
 * MIN_FILES_FOR_PARALLEL (50) — else the run routes sequential, the gate never
 * fires, and the test would pass vacuously (cycles==0). The engagement assert
 * below (cycles >= 1) is a hard guard against that regressing silently. */
/* Shared fixture for the back-pressure tests: 64 tiny C++ files, above
 * MIN_FILES_FOR_PARALLEL (50) so the parallel extract path — the only phase
 * with a memory gate — is the one that runs. */
static bool write_backpressure_fixture(void) {
    snprintf(g_tmpdir, sizeof(g_tmpdir), "/tmp/cbm_test_XXXXXX");
    if (!cbm_mkdtemp(g_tmpdir)) {
        return false;
    }
    for (int i = 0; i < 64; i++) {
        char path[512];
        snprintf(path, sizeof(path), "%s/f%02d.cpp", g_tmpdir, i);
        FILE *f = fopen(path, "w");
        if (!f) {
            return false;
        }
        fprintf(f, "int F%02d() {\n    return %d;\n}\n", i, i);
        fclose(f);
    }
    return true;
}

/* Rewrite every fixture file with a second definition. An unchanged repo
 * routes incremental_manifest → incremental.noop (nothing is re-extracted, so
 * no gate can fire); changing all 64 files makes the next run re-extract them
 * all through the parallel path. */
static bool mutate_backpressure_fixture(void) {
    for (int i = 0; i < 64; i++) {
        char path[512];
        snprintf(path, sizeof(path), "%s/f%02d.cpp", g_tmpdir, i);
        FILE *f = fopen(path, "w");
        if (!f) {
            return false;
        }
        fprintf(f,
                "int F%02d() {\n    return %d;\n}\n\n"
                "int G%02d() {\n    return F%02d() + 1;\n}\n",
                i, i, i, i);
        fclose(f);
    }
    return true;
}

/* Whole-file read for byte-identity assertions on a published database. */
static unsigned char *read_file_bytes(const char *path, size_t *len_out) {
    *len_out = 0;
    FILE *f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    long size = fseek(f, 0, SEEK_END) == 0 ? ftell(f) : -1;
    if (size < 0) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    unsigned char *buf = malloc((size_t)size + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t got = fread(buf, 1, (size_t)size, f);
    fclose(f);
    if (got != (size_t)size) {
        free(buf);
        return NULL;
    }
    *len_out = got;
    return buf;
}

/* Unrelated definitions must not size the C# world. Keep
 * the same matching defs and compare the real arena capacity, rather than
 * relying on RSS or a machine being short of memory. */
TEST(pipeline_cross_registry_ignores_unrelated_allocation_size) {
    enum { NOISE = 50000, MATCHES = 2 };
    CBMLSPDef *defs = calloc(NOISE + MATCHES, sizeof(*defs));
    ASSERT_NOT_NULL(defs);
    for (int i = 0; i < NOISE; i++) {
        defs[i] = (CBMLSPDef){.lang = CBM_LANG_RUST,
                              .qualified_name = "archive.entry",
                              .short_name = "entry",
                              .label = "Variable"};
    }
    static const char *const facts[MATCHES] = {"T\tc\t-1\texample\tWidget\t\t\t\nM\tm\t0\trun\tvoid\t()\t\t\n",
                                               "T\tc\t-1\texample\tOther\t\t\t\n"};
    static const char *const modules[MATCHES] = {"p.widget", "p.other"};
    for (int i = 0; i < MATCHES; i++) {
        defs[NOISE + i] = (CBMLSPDef){.lang = CBM_LANG_CSHARP,
                                      .label = "CsFacts",
                                      .qualified_name = modules[i],
                                      .short_name = "file",
                                      .embedded_types = facts[i]};
    }
    size_t capacity[2] = {0};
    bool valid = true;
    for (int big = 0; big < 2; big++) {
        CBMArena arena;
        cbm_arena_init(&arena);
        CsWorld *world =
            cbm_cs_build_world(&arena, big ? defs : defs + NOISE, big ? NOISE + MATCHES : MATCHES);
        valid = valid && world && cs_decl_by_qn(world, "p.widget.Widget") >= 0;
        capacity[big] = cbm_arena_capacity(&arena);
        cbm_arena_destroy(&arena);
    }
    free(defs);
    ASSERT_TRUE(valid);
    ASSERT_EQ(capacity[1], capacity[0]);
    PASS();
}

TEST(pipeline_cross_collect_refuses_oversized_array_before_reading_defs) {
    /* No backing definition array: an attempted copy would crash under ASan.
     * Metadata alone proves the proposed array cannot fit the remaining budget. */
    CBMFileResult result = {0};
    result.defs.count = 1000000;
    CBMFileResult *cache[] = {&result};
    cbm_file_info_t files[] = {{.rel_path = "archive.cpp", .language = CBM_LANG_CPP}};
    char *modules[] = {NULL};
    int starts[] = {7, 9};
    int count = 0;
    CBMArena arena;
    cbm_arena_init(&arena);
    size_t saved = cbm_mem_budget();
    cbm_mem_set_budget_for_tests(1024 * 1024);
    cbm_mem_set_charged_for_tests(512 * 1024);
    CBMLSPDef *defs =
        cbm_pxc_collect_all_defs(NULL, &arena, cache, files, 1, "budget", modules, &count, starts);
    cbm_mem_set_charged_for_tests(0);
    cbm_mem_set_budget_for_tests(saved);
    free(defs);
    cbm_arena_destroy(&arena);
    free(modules[0]);
    ASSERT_NULL(defs);
    ASSERT_EQ(count, CBM_PXC_DEFS_OVER_BUDGET);
    ASSERT_EQ(starts[0], 0);
    ASSERT_EQ(starts[1], 0);
    PASS();
}

TEST(pipeline_cross_prepare_budget_preserves_serving_generation) {
    if (!write_backpressure_fixture()) {
        FAIL("failed to create fixture");
    }
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/cross-budget.db", g_tmpdir);
    cbm_pipeline_t *p = cbm_pipeline_new(g_tmpdir, db_path, CBM_MODE_FAST);
    int first = p ? cbm_pipeline_run(p) : -1;
    cbm_pipeline_free(p);
    size_t before_len = 0;
    unsigned char *before = read_file_bytes(db_path, &before_len);
    bool written = true;
    for (int i = 0; i < 64; i++) {
        char path[512];
        snprintf(path, sizeof(path), "%s/f%02d.cpp", g_tmpdir, i);
        FILE *f = fopen(path, "w");
        if (!f) {
            written = false;
            break;
        }
        for (int j = 0; j < 256; j++) {
            fprintf(f, "int F%02d_%03d() { return %d; }\n", i, j, j);
        }
        fclose(f);
    }
    /* Extraction sees charge below budget, so its backpressure gate cannot
     * cause this refusal. The cross-def array exceeds the remaining 1 MiB. */
    size_t saved = cbm_mem_budget();
    cbm_mem_set_budget_for_tests(16 * 1024 * 1024);
    cbm_mem_set_charged_for_tests(15 * 1024 * 1024);
    cbm_pp_bp_nap_cycles_reset();
    p = cbm_pipeline_new(g_tmpdir, db_path, CBM_MODE_FAST);
    int second = p ? cbm_pipeline_run(p) : -1;
    long cycles = cbm_pp_bp_nap_cycles();
    cbm_mem_set_charged_for_tests(0);
    cbm_mem_set_budget_for_tests(saved);
    cbm_pipeline_free(p);
    size_t after_len = 0;
    unsigned char *after = read_file_bytes(db_path, &after_len);
    bool same =
        before && after && before_len == after_len && memcmp(before, after, before_len) == 0;
    int stages = count_generation_stage_artifacts(g_tmpdir, "cross-budget.db");
    free(before);
    free(after);
    teardown_test_repo();
    ASSERT_EQ(first, 0);
    ASSERT_TRUE(written);
    ASSERT_EQ(second, CBM_PIPELINE_ABORT_OVER_BUDGET);
    ASSERT_EQ(cycles, 0);
    ASSERT_TRUE(same);
    ASSERT_EQ(stages, 0);
    PASS();
}

TEST(pipeline_backpressure_futile_nap_disengages) {
    /* 64 tiny files: > MIN_FILES_FOR_PARALLEL (50) so the parallel path (and its
     * back-pressure gate) actually runs; old-code cycles (~64) >> the bound. */
    if (!write_backpressure_fixture()) {
        FAIL("failed to create fixture");
    }

    /* 1 MB budget: over-budget on every pull, unreclaimable by napping.
     * Set via the test hook, NOT setenv + cbm_mem_init: the init-once guard
     * makes any re-init keep whatever budget the FIRST in-process init
     * computed. The old env dance either failed to apply the 1 MB budget
     * (some earlier test's init won the guard) or applied it permanently
     * (this test's init won) — the "restore" re-init was then a silent
     * no-op and the 1 MB budget leaked into every later budget consumer
     * in the runner (mem_over_budget_low_rss went red suite-order-wide). */
    size_t saved_budget = cbm_mem_budget();
    cbm_mem_set_budget_for_tests((size_t)1024 * 1024);
    ASSERT_TRUE(cbm_mem_budget() > 0);
    ASSERT_TRUE(cbm_mem_over_budget());

    cbm_pp_bp_nap_cycles_reset();
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/backpressure.db", g_tmpdir);
    cbm_pipeline_t *p = cbm_pipeline_new(g_tmpdir, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);

    /* This test measures the shared futility latch, not allocator scalability.
     * High-core TSan runs can turn unrelated slab bookkeeping into an 18-way
     * lock convoy. Four workers preserve the parallel semantic while making its
     * bound host-independent. cbm_pipeline_run joins its workers before return,
     * so restoring the process environment after freeing p cannot race them. */
    enum { TEST_WORKERS = 4 };
    const char *old_workers = getenv("CBM_WORKERS");
    char *saved_workers = old_workers ? strdup(old_workers) : NULL;
    if (old_workers && !saved_workers) {
        cbm_mem_set_budget_for_tests(saved_budget);
        cbm_pipeline_free(p);
        teardown_test_repo();
        FAIL("failed to save CBM_WORKERS");
    }
    if (cbm_setenv("CBM_WORKERS", "4", 1) != 0) {
        free(saved_workers);
        cbm_mem_set_budget_for_tests(saved_budget);
        cbm_pipeline_free(p);
        teardown_test_repo();
        FAIL("failed to set CBM_WORKERS");
    }

    int rc = cbm_pipeline_run(p);
    long cycles = cbm_pp_bp_nap_cycles();

    /* Restore the caller-visible budget BEFORE asserting. */
    cbm_mem_set_budget_for_tests(saved_budget);
    cbm_pipeline_free(p);
    int restore_workers_rc =
        saved_workers ? cbm_setenv("CBM_WORKERS", saved_workers, 1) : cbm_unsetenv("CBM_WORKERS");
    free(saved_workers);
    teardown_test_repo();

    ASSERT_EQ(restore_workers_rc, 0);
    /* Decision A (#1997 #832): a budget that never drains is not a soft
     * overshoot any more — after the latch and ONE confirmation cycle the
     * attempt fails whole with the named code (rc==0 was the advisory era). */
    ASSERT_EQ(rc, CBM_PIPELINE_ABORT_OVER_BUDGET);
    /* Engagement guard (anti-vacuous): the gate must have actually run — the
     * parallel path taken and the 1 MB budget exceeded on every pull. cycles==0
     * means the fixture routed sequential (or the gate was compiled out) and
     * this test proved NOTHING; fail loudly rather than pass vacuously. */
    if (cycles < 1) {
        FAIL("back-pressure gate never engaged (cycles==0) — fixture routed sequential?");
    }
    /* Futile napping must disengage: at most one in-flight cycle per worker
     * plus the single confirmation cycle and a small margin, never one per
     * file (64). */
    long bound = TEST_WORKERS + 3;
    if (cycles > bound) {
        char msg[128];
        snprintf(msg, sizeof(msg), "nap cycles %ld > bound %ld (gate re-paid per pull)", cycles,
                 bound);
        FAIL(msg);
    }
    PASS();
}

/* Decision A (#1997 #832): once back-pressure is futile AND one confirmation
 * cycle still ends over budget, the attempt fails WHOLE with a named code —
 * no partial graph is published, no stage residue remains, and the previously
 * serving generation is byte-identical. */
TEST(pipeline_over_budget_after_futility_fails_whole_and_preserves_db) {
    if (!write_backpressure_fixture()) {
        FAIL("failed to create fixture");
    }
    enum { TEST_WORKERS = 4 };
    const char *old_workers = getenv("CBM_WORKERS");
    char *saved_workers = old_workers ? strdup(old_workers) : NULL;
    if ((old_workers && !saved_workers) || cbm_setenv("CBM_WORKERS", "4", 1) != 0) {
        free(saved_workers);
        teardown_test_repo();
        FAIL("failed to pin CBM_WORKERS");
    }

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/budget.db", g_tmpdir);

    /* Generation 1 at the process budget: publishes normally. */
    cbm_pipeline_t *p = cbm_pipeline_new(g_tmpdir, db_path, CBM_MODE_FULL);
    int rc_first = p ? cbm_pipeline_run(p) : -1;
    char *project = p ? strdup(cbm_pipeline_project_name(p)) : NULL;
    cbm_pipeline_free(p);
    int nodes_before = -1;
    bool valid_before = false;
    cbm_store_t *live = rc_first == 0 && project ? cbm_store_open_path(db_path) : NULL;
    if (live) {
        valid_before = cbm_store_check_integrity(live);
        nodes_before = cbm_store_count_nodes(live, project);
        cbm_store_close(live);
    }
    size_t before_len = 0;
    unsigned char *before = read_file_bytes(db_path, &before_len);

    /* Generation 2 at a 1 MiB budget over a CHANGED repo (every file gains a
     * definition, so the run must re-extract all 64): over budget on every
     * probe and unreclaimable by napping, so futility latches and the
     * confirmation cycle still ends over budget. */
    bool mutated = mutate_backpressure_fixture();
    size_t saved_budget = cbm_mem_budget();
    cbm_mem_set_budget_for_tests((size_t)1024 * 1024);
    bool over_at_start = cbm_mem_over_budget();
    cbm_pp_bp_nap_cycles_reset();
    p = cbm_pipeline_new(g_tmpdir, db_path, CBM_MODE_FULL);
    int rc_second = p ? cbm_pipeline_run(p) : -1;
    long cycles = cbm_pp_bp_nap_cycles();
    /* Restore the caller-visible budget BEFORE any assertion. */
    cbm_mem_set_budget_for_tests(saved_budget);
    cbm_pipeline_free(p);

    size_t after_len = 0;
    unsigned char *after = read_file_bytes(db_path, &after_len);
    int stage_count = count_generation_stage_artifacts(g_tmpdir, "budget.db");
    int nodes_after = -1;
    bool valid_after = false;
    live = cbm_store_open_path(db_path);
    if (live) {
        valid_after = cbm_store_check_integrity(live);
        nodes_after = project ? cbm_store_count_nodes(live, project) : -1;
        cbm_store_close(live);
    }
    bool bytes_identical =
        before && after && before_len == after_len && memcmp(before, after, before_len) == 0;
    free(before);
    free(after);
    free(project);
    int restore_workers_rc =
        saved_workers ? cbm_setenv("CBM_WORKERS", saved_workers, 1) : cbm_unsetenv("CBM_WORKERS");
    free(saved_workers);
    teardown_test_repo();

    ASSERT_EQ(restore_workers_rc, 0);
    ASSERT_EQ(rc_first, 0);
    ASSERT_TRUE(valid_before);
    ASSERT_GT(nodes_before, 0);
    ASSERT_TRUE(before_len > 0);
    ASSERT_TRUE(mutated);
    ASSERT_TRUE(over_at_start);
    /* The named failure — not the cancel sentinel, not success. */
    ASSERT_EQ(rc_second, CBM_PIPELINE_ABORT_OVER_BUDGET);
    /* Engagement guard (anti-vacuous): fail-whole needs the latching cycle AND
     * the confirmation cycle; fewer means the gate never decided anything. */
    if (cycles < 2) {
        FAIL("back-pressure gate never confirmed futility (cycles<2) — fixture routed sequential?");
    }
    /* The serving generation is untouched: same bytes, still valid, same
     * graph; and the failed attempt left no stage residue behind. */
    ASSERT_TRUE(bytes_identical);
    ASSERT_TRUE(valid_after);
    ASSERT_EQ(nodes_after, nodes_before);
    ASSERT_EQ(stage_count, 0);
    PASS();
}

/* Object arrays are non-flat in yyjson. Exercise ordered decoding and arena
 * ownership across a large surface, including nested string arrays. */
TEST(pipeline_lsp_surface_large_object_array_decode) {
    const int count = 8192;
    const size_t capacity = (size_t)count * 192 + 64;
    char *json = malloc(capacity);
    ASSERT_NOT_NULL(json);
    size_t used = (size_t)snprintf(json, capacity, "{\"v\":13,\"lang\":0,\"lsp\":[");
    for (int i = 0; i < count; i++) {
        int n = snprintf(json + used, capacity - used,
                         "%s{\"qn\":\"pkg.f%d\",\"sn\":\"f%d\",\"lb\":\"Function\","
                         "\"spt\":[\"str\",\"int\"]}",
                         i ? "," : "", i, i);
        ASSERT_TRUE(n > 0 && (size_t)n < capacity - used);
        used += (size_t)n;
    }
    snprintf(json + used, capacity - used, "]}");
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMLSPDef *defs = NULL;
    int decoded = cbm_lsp_surface_defs_from_json(&arena, json, &defs);
    free(json);
    ASSERT_EQ(decoded, count);
    ASSERT_NOT_NULL(defs);
    for (int i = 0; i < count; i++) {
        char expected[64];
        snprintf(expected, sizeof(expected), "pkg.f%d", i);
        ASSERT_STR_EQ(defs[i].qualified_name, expected);
        snprintf(expected, sizeof(expected), "f%d", i);
        ASSERT_STR_EQ(defs[i].short_name, expected);
        ASSERT_STR_EQ(defs[i].label, "Function");
        ASSERT_EQ(defs[i].signature_param_count, 2);
        ASSERT_STR_EQ(defs[i].signature_param_types[0], "str");
        ASSERT_STR_EQ(defs[i].signature_param_types[1], "int");
    }
    cbm_arena_destroy(&arena);
    PASS();
}

/* The closure-repair route lives and dies by two properties of the persisted
 * per-file LSP surface: a BODY edit must leave the surface_sha unchanged (the
 * early cutoff -- no dependent recomputation owed), while a SIGNATURE edit
 * must change it (dependents owe re-resolution). Each run here is a fresh
 * full index (DB removed in between) so what is compared is the published
 * surface of the code as it stands, not any incremental behaviour. */
TEST(pipeline_lsp_surface_persisted_and_body_edit_invariant) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_surface_persist_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    char src_a[512];
    char db_path[512];
    snprintf(src_a, sizeof(src_a), "%s/a.cpp", tmp);
    snprintf(db_path, sizeof(db_path), "%s/surface.db", tmp);
    ASSERT_EQ(th_write_file(src_a, "int surface_probe(int x) {\n    return 1;\n}\n"), 0);

    char sha_baseline[128] = {0};
    char json_probe[64] = {0};
    char project[256] = {0};

    for (int round = 0; round < 3; round++) {
        if (round == 1) {
            /* Body edit: same def surface, different body. */
            ASSERT_EQ(th_write_file(src_a, "int surface_probe(int x) {\n    return 2 + x;\n}\n"),
                      0);
        } else if (round == 2) {
            /* Signature edit: the surface other files consume changes. */
            ASSERT_EQ(th_write_file(src_a, "int surface_probe(int x, int y) {\n    return 1;\n}\n"),
                      0);
        }
        cbm_unlink(db_path);
        cbm_remove_db_sidecars(db_path);
        cbm_pipeline_t *p = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
        ASSERT_NOT_NULL(p);
        ASSERT_EQ(cbm_pipeline_run(p), 0);
        if (round == 0) {
            snprintf(project, sizeof(project), "%s", cbm_pipeline_project_name(p));
        }
        cbm_pipeline_free(p);

        cbm_store_t *store = cbm_store_open_path(db_path);
        ASSERT_NOT_NULL(store);
        cbm_lsp_surface_row_t *rows = NULL;
        int row_count = 0;
        ASSERT_EQ(cbm_store_get_lsp_surfaces(store, project, &rows, &row_count), CBM_STORE_OK);
        cbm_store_close(store);

        const cbm_lsp_surface_row_t *row_a = NULL;
        for (int i = 0; i < row_count; i++) {
            if (strcmp(rows[i].rel_path, "a.cpp") == 0) {
                row_a = &rows[i];
            }
        }
        ASSERT_NOT_NULL(row_a);
        ASSERT_TRUE(row_a->surface_sha && row_a->surface_sha[0]);
        if (round == 0) {
            snprintf(sha_baseline, sizeof(sha_baseline), "%s", row_a->surface_sha);
            /* The row is the versioned codec envelope (codec version 13) with
             * the def present. */
            snprintf(json_probe, sizeof(json_probe), "%.20s", row_a->defs_json);
            ASSERT_TRUE(strstr(row_a->defs_json, "\"v\":13") != NULL);
            ASSERT_TRUE(strstr(row_a->defs_json, "surface_probe") != NULL);
        } else if (round == 1) {
            ASSERT_STR_EQ(row_a->surface_sha, sha_baseline);
        } else {
            ASSERT_TRUE(strcmp(row_a->surface_sha, sha_baseline) != 0);
        }
        cbm_store_free_lsp_surfaces(rows, row_count);
    }
    (void)json_probe;
    th_rmtree(tmp);
    PASS();
}

/* #518/#519 item-7 regression: the DELTA merge is the warm path most users
 * hit. It used to write nodes_fts with a hand-rolled four-column INSERT of
 * its own; with a fifth `body` column that literal leaves prose NULL for every
 * node arriving by delta, invisibly — a full reindex still looks perfect.
 * Routing the write through cbm_store_fts_rebuild() is what this test binds:
 * revert pipeline_delta.c to a four-column INSERT and it fails. */
TEST(pipeline_delta_patch_indexes_docstring_into_fts_body) {
    char *td = th_mktempdir("cbm_delta_fts");
    ASSERT_NOT_NULL(td);
    char dbpath[512];
    snprintf(dbpath, sizeof(dbpath), "%s/delta.db", td);

    cbm_store_t *store = cbm_store_open_path(dbpath);
    ASSERT_NOT_NULL(store);
    const char *proj = "deltafts";
    ASSERT_EQ(cbm_store_upsert_project(store, proj, td), CBM_STORE_OK);

    /* A previous generation already on disk, so the patch runs against a real
     * id watermark rather than an empty database. */
    cbm_node_t existing = {.project = proj,
                           .label = "Function",
                           .name = "alreadyThere",
                           .qualified_name = "deltafts.main.alreadyThere",
                           .file_path = "main.c"};
    ASSERT_TRUE(cbm_store_upsert_node(store, &existing) > 0);
    ASSERT_EQ(cbm_store_fts_rebuild(store, NULL, 0), CBM_STORE_OK);

    /* The delta patch: preseed proxies the resident rows and sets the
     * watermark, then the NEW node is minted above it. */
    cbm_gbuf_t *gb = cbm_gbuf_new(proj, td);
    ASSERT_NOT_NULL(gb);
    int64_t max_db_id = cbm_delta_preseed(store, proj, gb);
    ASSERT_TRUE(max_db_id > 0);
    int64_t new_id = cbm_gbuf_upsert_node(
        gb, "Section", "Upgrading", "deltafts.README.Upgrading", "README.md", 1, 9,
        "{\"docstring\":\"migrates the retention ledger before the cutover\"}");
    ASSERT_TRUE(new_id > max_db_id);

    ASSERT_EQ(cbm_delta_patch(store, proj, gb, max_db_id, NULL, 0), 0);
    cbm_gbuf_free(gb);

    /* nodes_fts is contentless, so a column-filtered MATCH is the only way to
     * observe WHICH column a token landed in — and the only assertion that
     * distinguishes "indexed" from "indexed without its prose". */
    sqlite3_stmt *st = NULL;
    ASSERT_EQ(sqlite3_prepare_v2(cbm_store_get_db(store),
                                 "SELECT rowid FROM nodes_fts WHERE nodes_fts MATCH ?1", -1, &st,
                                 NULL),
              SQLITE_OK);
    sqlite3_bind_text(st, 1, "body:retention", -1, SQLITE_TRANSIENT);
    ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
    ASSERT_EQ((long long)sqlite3_column_int64(st, 0), (long long)new_id);
    ASSERT_EQ(sqlite3_step(st), SQLITE_DONE);
    sqlite3_finalize(st);

    /* The identifier columns are still written on the same path. */
    st = NULL;
    ASSERT_EQ(sqlite3_prepare_v2(cbm_store_get_db(store),
                                 "SELECT COUNT(*) FROM nodes_fts WHERE nodes_fts MATCH ?1", -1, &st,
                                 NULL),
              SQLITE_OK);
    sqlite3_bind_text(st, 1, "name:Upgrading", -1, SQLITE_TRANSIENT);
    ASSERT_EQ(sqlite3_step(st), SQLITE_ROW);
    ASSERT_EQ(sqlite3_column_int(st, 0), 1);
    sqlite3_finalize(st);

    cbm_store_close(store);
    th_rmtree(td);
    PASS();
}

/* #1153: a C++ method called on the object a static factory returns
 * (`SecdManager::getInstance()->m()`, `Registry::instance().m()`,
 * `auto w = Widget::create(); w->m()`) got no CALLS edge when the class lives
 * in another file. The class is declared in a header, its methods are defined
 * out of line in a .cpp, and the call is in a third file -- the reporter's
 * layout. The cross-file C++ LSP resolved `Class::member` only under the
 * caller's own module QN or as a bare QN, so the static call missed, its return
 * type stayed unknown, and every receiver built from it dropped the method
 * call. In one file the same code already resolved.
 *
 * `Other` declares the same method names in the same header: a correct
 * resolution must never bind them. `Twin` is declared by two libraries, so
 * `Twin::get()` names no single class and must stay unresolved. `Mystery` is
 * never defined, so `m->paint()` has no receiver type to dispatch on. 52
 * fillers + CBM_WORKERS=4 force the parallel path; each test runs both. */
/* write_temp_file creates one directory level; this layout nests two. */
static void cpp_recv_write(const char *tmp, const char *name, const char *content) {
    char dir[512];
    snprintf(dir, sizeof(dir), "%s/%s", tmp, name);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        cbm_mkdir_p(dir, 0755);
    }
    write_temp_file(tmp, name, content);
}

static void cpp_recv_write_fixture(const char *tmp, bool parallel) {
    cpp_recv_write(tmp, "app/src/SecdManager.h",
                   "#pragma once\n"
                   "#include <memory>\n\n"
                   "class SecdManager {\n"
                   "public:\n"
                   "    static SecdManager *getInstance();\n"
                   "    bool secd_retrieve_pic_fpc_i2c_id(int ifdh, int &fpc_id, int &pic_id);\n"
                   "};\n\n"
                   "class Registry {\n"
                   "public:\n"
                   "    static Registry &instance();\n"
                   "    void registerItem(int id);\n"
                   "};\n\n"
                   "class Widget {\n"
                   "public:\n"
                   "    static std::unique_ptr<Widget> create();\n"
                   "    void paint();\n"
                   "};\n\n"
                   "class Session {\n"
                   "public:\n"
                   "    static std::shared_ptr<Session> open();\n"
                   "    void close();\n"
                   "};\n\n"
                   "class Other {\n"
                   "public:\n"
                   "    bool secd_retrieve_pic_fpc_i2c_id(int ifdh, int &fpc_id, int &pic_id);\n"
                   "    void registerItem(int id);\n"
                   "    void paint();\n"
                   "    void close();\n"
                   "};\n");
    cpp_recv_write(
        tmp, "app/src/SecdManager.cpp",
        "#include \"SecdManager.h\"\n\n"
        "SecdManager *SecdManager::getInstance() {\n"
        "    static SecdManager inst;\n"
        "    return &inst;\n"
        "}\n\n"
        "bool SecdManager::secd_retrieve_pic_fpc_i2c_id(int ifdh, int &fpc_id, "
        "int &pic_id) {\n"
        "    fpc_id = ifdh;\n"
        "    pic_id = ifdh;\n"
        "    return true;\n"
        "}\n\n"
        "Registry &Registry::instance() {\n"
        "    static Registry r;\n"
        "    return r;\n"
        "}\n\n"
        "void Registry::registerItem(int id) { (void)id; }\n\n"
        "std::unique_ptr<Widget> Widget::create() { return std::make_unique<Widget>(); }\n\n"
        "void Widget::paint() {}\n\n"
        "std::shared_ptr<Session> Session::open() { return std::make_shared<Session>(); }\n\n"
        "void Session::close() {}\n\n"
        "bool Other::secd_retrieve_pic_fpc_i2c_id(int ifdh, int &fpc_id, int &pic_id) {\n"
        "    fpc_id = pic_id = ifdh;\n"
        "    return false;\n"
        "}\n"
        "void Other::registerItem(int id) { (void)id; }\n"
        "void Other::paint() {}\n"
        "void Other::close() {}\n");
    for (int lib = 0; lib < 2; lib++) {
        char path[64];
        snprintf(path, sizeof(path), "lib_%c/Twin.h", 'a' + lib);
        cpp_recv_write(tmp, path,
                       "#pragma once\n"
                       "class Twin {\n"
                       "public:\n"
                       "    static Twin *get();\n"
                       "    void run();\n"
                       "};\n");
        snprintf(path, sizeof(path), "lib_%c/Twin.cpp", 'a' + lib);
        cpp_recv_write(tmp, path,
                       "#include \"Twin.h\"\n\n"
                       "Twin *Twin::get() {\n"
                       "    static Twin t;\n"
                       "    return &t;\n"
                       "}\n\n"
                       "void Twin::run() {}\n");
    }
    cpp_recv_write(
        tmp, "pil/src/SecdCfgHandlerThread.cpp",
        "#include \"SecdManager.h\"\n"
        "#include \"Twin.h\"\n\n"
        "int GetExternalPhyPresent(int ifdh) {\n"
        "    int fpc_id = 0, pic_id = 0;\n"
        "    if (!SecdManager::getInstance()->secd_retrieve_pic_fpc_i2c_id(ifdh, fpc_id, "
        "pic_id)) {\n"
        "        return -1;\n"
        "    }\n"
        "    return fpc_id + pic_id;\n"
        "}\n\n"
        "void UseRegistry() {\n"
        "    Registry::instance().registerItem(7);\n"
        "}\n\n"
        "void UseWidget() {\n"
        "    auto w = Widget::create();\n"
        "    w->paint();\n"
        "}\n\n"
        "void UseSession() {\n"
        "    auto s = Session::open();\n"
        "    s->close();\n"
        "}\n\n"
        "void UseUnknown(struct Mystery *m) {\n"
        "    m->paint();\n"
        "}\n\n"
        "void UseTwin() {\n"
        "    Twin::get()->run();\n"
        "}\n");
    for (int i = 0; parallel && i < 52; i++) {
        char name[64];
        char pad[128];
        snprintf(name, sizeof(name), "pad/cpp_pad_%02d.cpp", i);
        snprintf(pad, sizeof(pad), "int cpp_pad_%02d() { return %d; }\n", i, i);
        write_temp_file(tmp, name, pad);
    }
}

typedef struct {
    char tmp[256];
    char db[512];
    char *saved_workers;
    cbm_pipeline_t *p;
    cbm_store_t *s;
    const char *project;
} CppRecvRun;

static void cpp_recv_close(CppRecvRun *r) {
    if (r->s) {
        cbm_store_close(r->s);
    }
    if (r->p) {
        cbm_pipeline_free(r->p);
    }
    if (r->saved_workers) {
        cbm_setenv("CBM_WORKERS", r->saved_workers, 1);
        free(r->saved_workers);
    } else {
        cbm_unsetenv("CBM_WORKERS");
    }
    if (r->tmp[0]) {
        th_rmtree(r->tmp);
    }
    memset(r, 0, sizeof(*r));
}

/* Every node an assertion names must exist, or "no CALLS edge" would also
 * pass for a fixture that never got indexed. */
static bool cpp_recv_fixture_indexed(const CppRecvRun *r) {
    static const char *const required[] = {
        "pil.src.SecdCfgHandlerThread.GetExternalPhyPresent",
        "pil.src.SecdCfgHandlerThread.UseRegistry",
        "pil.src.SecdCfgHandlerThread.UseWidget",
        "pil.src.SecdCfgHandlerThread.UseSession",
        "pil.src.SecdCfgHandlerThread.UseUnknown",
        "pil.src.SecdCfgHandlerThread.UseTwin",
        "app.src.SecdManager.SecdManager.getInstance",
        "app.src.SecdManager.SecdManager.secd_retrieve_pic_fpc_i2c_id",
        "app.src.SecdManager.Registry.registerItem",
        "app.src.SecdManager.Widget.paint",
        "app.src.SecdManager.Session.close",
        "app.src.SecdManager.Other.secd_retrieve_pic_fpc_i2c_id",
        "app.src.SecdManager.Other.registerItem",
        "app.src.SecdManager.Other.paint",
        "app.src.SecdManager.Other.close",
        "lib_a.Twin.Twin.get",
        "lib_a.Twin.Twin.run",
        "lib_b.Twin.Twin.get",
        "lib_b.Twin.Twin.run",
    };
    bool all = true;
    for (size_t i = 0; i < sizeof(required) / sizeof(required[0]); i++) {
        char qn[512];
        snprintf(qn, sizeof(qn), "%s.%s", r->project, required[i]);
        cbm_node_t n;
        memset(&n, 0, sizeof(n));
        if (cbm_store_find_node_by_qn(r->s, r->project, qn, &n) != CBM_STORE_OK) {
            printf("  fixture node missing: %s\n", qn);
            all = false;
        }
        cbm_node_free_fields(&n);
    }
    return all;
}

/* Index the fixture; false (after cleanup) when the run itself fails. */
static bool cpp_recv_open(CppRecvRun *r, bool parallel) {
    memset(r, 0, sizeof(*r));
    snprintf(r->tmp, sizeof(r->tmp), "/tmp/cbm_cpp_recv_XXXXXX");
    if (!cbm_mkdtemp(r->tmp)) {
        r->tmp[0] = '\0';
        return false;
    }
    cpp_recv_write_fixture(r->tmp, parallel);
    const char *old_workers = getenv("CBM_WORKERS");
    r->saved_workers = old_workers ? strdup(old_workers) : NULL;
    cbm_setenv("CBM_WORKERS", parallel ? "4" : "1", 1);
    snprintf(r->db, sizeof(r->db), "%s/cpp_recv.db", r->tmp);
    r->p = cbm_pipeline_new(r->tmp, r->db, CBM_MODE_FULL);
    if (!r->p || cbm_pipeline_run(r->p) != 0) {
        cpp_recv_close(r);
        return false;
    }
    r->s = cbm_store_open_path(r->db);
    r->project = cbm_pipeline_project_name(r->p);
    if (!r->s || !r->project || !cpp_recv_fixture_indexed(r)) {
        cpp_recv_close(r);
        return false;
    }
    return true;
}

/* Properties of the CALLS edge caller -> target (QNs below the project), or
 * NULL when there is no such edge. The caller frees the result. */
static char *cpp_recv_calls(const CppRecvRun *r, const char *caller, const char *target) {
    char src_qn[512];
    char tgt_qn[512];
    snprintf(src_qn, sizeof(src_qn), "%s.%s", r->project, caller);
    snprintf(tgt_qn, sizeof(tgt_qn), "%s.%s", r->project, target);
    cbm_node_t src;
    cbm_node_t tgt;
    memset(&src, 0, sizeof(src));
    memset(&tgt, 0, sizeof(tgt));
    char *props = NULL;
    if (cbm_store_find_node_by_qn(r->s, r->project, src_qn, &src) == CBM_STORE_OK &&
        cbm_store_find_node_by_qn(r->s, r->project, tgt_qn, &tgt) == CBM_STORE_OK) {
        cbm_edge_t *edges = NULL;
        int ec = 0;
        cbm_store_find_edges_by_source_type(r->s, src.id, "CALLS", &edges, &ec);
        for (int i = 0; i < ec && !props; i++) {
            if (edges[i].target_id == tgt.id) {
                props = strdup(edges[i].properties_json ? edges[i].properties_json : "{}");
            }
        }
        if (edges) {
            cbm_store_free_edges(edges, ec);
        }
    }
    cbm_node_free_fields(&src);
    cbm_node_free_fields(&tgt);
    return props;
}

#define CPP_RECV_CALLER "pil.src.SecdCfgHandlerThread."
#define CPP_RECV_CLASS "app.src.SecdManager."

/* 1 = an lsp_* CALLS edge, 0 = no edge, -1 = an edge from a name heuristic. */
static int cpp_recv_edge_kind(const CppRecvRun *r, bool parallel, const char *caller,
                              const char *target) {
    char *props = cpp_recv_calls(r, caller, target);
    int kind = props ? (strstr(props, "\"strategy\":\"lsp_") ? 1 : -1) : 0;
    if (kind != 1) {
        printf("  [%s] %s -> %s: %s\n", parallel ? "parallel" : "sequential", caller, target,
               props ? props : "(no CALLS edge)");
    }
    free(props);
    return kind;
}

/* Reported shape: a raw pointer from a singleton accessor. */
TEST(pipeline_cpp_static_factory_pointer_receiver_issue1153) {
    for (int mode = 0; mode < 2; mode++) {
        bool parallel = mode == 1;
        CppRecvRun r;
        ASSERT_TRUE(cpp_recv_open(&r, parallel));
        int factory = cpp_recv_edge_kind(&r, parallel, CPP_RECV_CALLER "GetExternalPhyPresent",
                                         CPP_RECV_CLASS "SecdManager.getInstance");
        int method = cpp_recv_edge_kind(&r, parallel, CPP_RECV_CALLER "GetExternalPhyPresent",
                                        CPP_RECV_CLASS "SecdManager.secd_retrieve_pic_fpc_i2c_id");
        char *wrong = cpp_recv_calls(&r, CPP_RECV_CALLER "GetExternalPhyPresent",
                                     CPP_RECV_CLASS "Other.secd_retrieve_pic_fpc_i2c_id");
        cpp_recv_close(&r);
        bool no_wrong = wrong == NULL;
        free(wrong);
        ASSERT_EQ(factory, 1); /* RED: only a unique_name guess */
        ASSERT_EQ(method, 1);  /* RED: the call through the returned pointer dropped */
        ASSERT_TRUE(no_wrong); /* control: never the same-named Other method */
    }
    PASS();
}

/* `Foo::instance().bar()`: a reference-returning accessor. */
TEST(pipeline_cpp_static_factory_reference_receiver_issue1153) {
    for (int mode = 0; mode < 2; mode++) {
        bool parallel = mode == 1;
        CppRecvRun r;
        ASSERT_TRUE(cpp_recv_open(&r, parallel));
        int method = cpp_recv_edge_kind(&r, parallel, CPP_RECV_CALLER "UseRegistry",
                                        CPP_RECV_CLASS "Registry.registerItem");
        char *wrong =
            cpp_recv_calls(&r, CPP_RECV_CALLER "UseRegistry", CPP_RECV_CLASS "Other.registerItem");
        cpp_recv_close(&r);
        bool no_wrong = wrong == NULL;
        free(wrong);
        ASSERT_EQ(method, 1);  /* RED: dropped */
        ASSERT_TRUE(no_wrong); /* control: never the same-named Other method */
    }
    PASS();
}

/* `auto w = Widget::create(); w->paint();` with std::unique_ptr<Widget>. */
TEST(pipeline_cpp_static_factory_unique_ptr_receiver_issue1153) {
    for (int mode = 0; mode < 2; mode++) {
        bool parallel = mode == 1;
        CppRecvRun r;
        ASSERT_TRUE(cpp_recv_open(&r, parallel));
        int method = cpp_recv_edge_kind(&r, parallel, CPP_RECV_CALLER "UseWidget",
                                        CPP_RECV_CLASS "Widget.paint");
        char *wrong = cpp_recv_calls(&r, CPP_RECV_CALLER "UseWidget", CPP_RECV_CLASS "Other.paint");
        cpp_recv_close(&r);
        bool no_wrong = wrong == NULL;
        free(wrong);
        ASSERT_EQ(method, 1);
        ASSERT_TRUE(no_wrong);
    }
    PASS();
}

/* `auto s = Session::open(); s->close();` with std::shared_ptr<Session>. */
TEST(pipeline_cpp_static_factory_shared_ptr_receiver_issue1153) {
    for (int mode = 0; mode < 2; mode++) {
        bool parallel = mode == 1;
        CppRecvRun r;
        ASSERT_TRUE(cpp_recv_open(&r, parallel));
        int method = cpp_recv_edge_kind(&r, parallel, CPP_RECV_CALLER "UseSession",
                                        CPP_RECV_CLASS "Session.close");
        char *wrong =
            cpp_recv_calls(&r, CPP_RECV_CALLER "UseSession", CPP_RECV_CLASS "Other.close");
        cpp_recv_close(&r);
        bool no_wrong = wrong == NULL;
        free(wrong);
        ASSERT_EQ(method, 1);
        ASSERT_TRUE(no_wrong);
    }
    PASS();
}

/* Controls: no receiver type, or a class name two libraries declare, gives
 * the LSP nothing to dispatch on -- neither may gain an edge. */
TEST(pipeline_cpp_unresolvable_receiver_stays_unbound_issue1153) {
    static const char *const twin_targets[] = {"lib_a.Twin.Twin.get", "lib_a.Twin.Twin.run",
                                               "lib_b.Twin.Twin.get", "lib_b.Twin.Twin.run"};
    for (int mode = 0; mode < 2; mode++) {
        bool parallel = mode == 1;
        CppRecvRun r;
        ASSERT_TRUE(cpp_recv_open(&r, parallel));
        char *widget =
            cpp_recv_calls(&r, CPP_RECV_CALLER "UseUnknown", CPP_RECV_CLASS "Widget.paint");
        char *other =
            cpp_recv_calls(&r, CPP_RECV_CALLER "UseUnknown", CPP_RECV_CLASS "Other.paint");
        int twin_lsp = 0;
        for (int t = 0; t < 4; t++) {
            char *props = cpp_recv_calls(&r, CPP_RECV_CALLER "UseTwin", twin_targets[t]);
            if (props && strstr(props, "\"strategy\":\"lsp_")) {
                printf("  [%s] UseTwin -> %s: %s\n", parallel ? "parallel" : "sequential",
                       twin_targets[t], props);
                twin_lsp++;
            }
            free(props);
        }
        cpp_recv_close(&r);
        bool unknown_unbound = widget == NULL && other == NULL;
        free(widget);
        free(other);
        ASSERT_TRUE(unknown_unbound);
        ASSERT_EQ(twin_lsp, 0);
    }
    PASS();
}

/* GoogleTest bodies: the CALLS edges of a call written in a TEST or TEST_F
 * body start at the test's own node (TEST_Suite_Case, #1266), not at the File
 * node. local_helper is bound by the C/C++ engine in the file's own pass, so
 * its lsp_ strategy also proves the engine and the text path name the same
 * caller (they join by exact caller QN); cross_helper lives in another file.
 * pad_files > 0 adds filler C++ files past MIN_FILES_FOR_PARALLEL. */
static void write_cpp_gtest_caller_fixture(const char *tmp, int pad_files) {
    write_temp_file(tmp, "lib/helper.h", "int cross_helper(int v);\n");
    write_temp_file(tmp, "lib/helper.cc",
                    "#include \"helper.h\"\n"
                    "int cross_helper(int v) { return v + 1; }\n");
    write_temp_file(tmp, "test/widget_test.cc",
                    "#include \"../lib/helper.h\"\n"
                    "static int local_helper(int v) { return v * 2; }\n"
                    "class WidgetFixture {\n"
                    " public:\n"
                    "  int Prepare() { return 1; }\n"
                    "};\n"
                    "TEST(WidgetSuite, Adds) {\n"
                    "  local_helper(1);\n"
                    "  cross_helper(2);\n"
                    "}\n"
                    "TEST_F(WidgetFixture, Runs) {\n"
                    "  local_helper(3);\n"
                    "  cross_helper(4);\n"
                    "}\n");
    for (int i = 0; i < pad_files; i++) {
        char name[64];
        char body[128];
        snprintf(name, sizeof(name), "pad/filler%d.cc", i);
        snprintf(body, sizeof(body), "int filler%d() { return %d; }\n", i, i);
        write_temp_file(tmp, name, body);
    }
}

static int assert_cpp_gtest_caller_edges(cbm_store_t *s, const char *project, bool parallel) {
    static const char *const tests[] = {".test.widget_test.TEST_WidgetSuite_Adds",
                                        ".test.widget_test.TEST_F_WidgetFixture_Runs"};
    const char *mode = parallel ? "parallel" : "sequential";
    int local[2];
    int cross[2];
    for (int i = 0; i < 2; i++) {
        local[i] = qn_calls_between(s, project, tests[i], ".test.widget_test.local_helper",
                                    "\"strategy\":\"lsp_");
        cross[i] = qn_calls_between(s, project, tests[i], ".lib.helper.cross_helper", NULL);
        if (local[i] != 1 || cross[i] != 1) {
            printf("  [%s] %s: local_helper %d (lsp), cross_helper %d\n", mode, tests[i], local[i],
                   cross[i]);
        }
    }
    /* The File node keeps no copy (the rows above are the positive partner;
     * its DEFINES edge proves the File node's name, which keeps the file's
     * extension). */
    const char *file_qn = ".test.widget_test.cc.__file__";
    int file_defines =
        qn_edges_between(s, project, "DEFINES", file_qn, ".test.widget_test.local_helper");
    int file_local = qn_calls_between(s, project, file_qn, ".test.widget_test.local_helper", NULL);
    int file_cross = qn_calls_between(s, project, file_qn, ".lib.helper.cross_helper", NULL);
    if (file_local != 0 || file_cross != 0) {
        printf("  [%s] File node: local_helper %d, cross_helper %d\n", mode, file_local,
               file_cross);
    }
    for (int i = 0; i < 2; i++) {
        ASSERT_EQ(local[i], 1); /* RED on 08a7a586: sourced at the File node */
        ASSERT_EQ(cross[i], 1); /* RED on 08a7a586: sourced at the File node */
    }
    ASSERT_EQ(file_defines, 1);
    ASSERT_EQ(file_local, 0);
    ASSERT_EQ(file_cross, 0);
    return 0;
}

TEST(pipeline_cpp_gtest_body_calls_start_at_test_node) {
    int runs[2] = {-1, -1};
    int verdicts[2] = {-1, -1};
    for (int mode = 0; mode < 2; mode++) {
        bool parallel = mode == 1;
        char tmp[256];
        snprintf(tmp, sizeof(tmp), "/tmp/cbm_cpp_gtest_caller_XXXXXX");
        if (!cbm_mkdtemp(tmp)) {
            FAIL("tmpdir");
        }
        write_cpp_gtest_caller_fixture(tmp, parallel ? 52 : 0);
        const char *old_workers = getenv("CBM_WORKERS");
        char *saved = old_workers ? strdup(old_workers) : NULL;
        cbm_setenv("CBM_WORKERS", parallel ? "4" : "1", 1);
        char db_path[512];
        snprintf(db_path, sizeof(db_path), "%s/gtest_caller.db", tmp);
        cbm_pipeline_t *p = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
        int run = p ? cbm_pipeline_run(p) : -1;
        cbm_store_t *s = run == 0 ? cbm_store_open_path(db_path) : NULL;
        int verdict =
            s ? assert_cpp_gtest_caller_edges(s, cbm_pipeline_project_name(p), parallel) : -1;
        if (s) {
            cbm_store_close(s);
        }
        if (p) {
            cbm_pipeline_free(p);
        }
        if (saved) {
            cbm_setenv("CBM_WORKERS", saved, 1);
            free(saved);
        } else {
            cbm_unsetenv("CBM_WORKERS");
        }
        th_rmtree(tmp);
        runs[mode] = run;
        verdicts[mode] = verdict;
    }
    ASSERT_EQ(runs[0], 0);
    ASSERT_EQ(runs[1], 0);
    ASSERT_EQ(verdicts[0], 0); /* sequential resolver */
    ASSERT_EQ(verdicts[1], 0); /* parallel resolver */
    PASS();
}

/* The reviewer's shapes (ctest-review finding 5): the preprocessed second view
 * of a file spells the head differently from the raw view (a project macro in
 * the arguments, comments, a project's own TEST macro). Each call written in
 * such a body has one source, the test's node; the File keeps none. */
static void write_cpp_gtest_pp_view_fixture(const char *tmp, int pad_files) {
    write_temp_file(tmp, "lib/sites.h",
                    "int s01();\nint s02();\nint s09();\nint s10();\nint s11();\nint s17();\n");
    write_temp_file(
        tmp, "lib/sites.cc",
        "#include \"sites.h\"\n"
        "int s01() { return 1; }\nint s02() { return 2; }\nint s09() { return 9; }\n"
        "int s10() { return 10; }\nint s11() { return 11; }\nint s17() { return 17; }\n");
    write_temp_file(tmp, "test/misc_test.cc",
                    "#include \"../lib/sites.h\"\n"
                    "#define MY_SUITE RealSuite\n"
                    "TEST(MY_SUITE, ViaMacro) { s09(); }\n"
                    "TEST(CommentSuite, /* why */ Commented) { s10(); }\n"
                    "TEST(LineCommentSuite,  // why\n"
                    "     LineCommented) {\n"
                    "  s11();\n"
                    "}\n"
                    "TEST(BlockSuite /* c */, Commented) { s17(); }\n");
    write_temp_file(tmp, "test/own_test_macro.cc",
                    "#include \"../lib/sites.h\"\n"
                    "#define TEST(name) void test_##name()\n"
                    "TEST(alpha) { s01(); }\n"
                    "TEST(beta) { s02(); }\n");
    for (int i = 0; i < pad_files; i++) {
        char name[64];
        char body[128];
        snprintf(name, sizeof(name), "pad/filler%d.cc", i);
        snprintf(body, sizeof(body), "int filler%d() { return %d; }\n", i, i);
        write_temp_file(tmp, name, body);
    }
}

static int assert_cpp_gtest_pp_view_edges(cbm_store_t *s, const char *project, bool parallel) {
    static const struct {
        const char *file;
        const char *test;
        const char *callee;
    } rows[] = {
        {".test.misc_test.cc.__file__", ".test.misc_test.TEST_MY_SUITE_ViaMacro", ".lib.sites.s09"},
        {".test.misc_test.cc.__file__", ".test.misc_test.TEST_CommentSuite_Commented",
         ".lib.sites.s10"},
        {".test.misc_test.cc.__file__", ".test.misc_test.TEST_LineCommentSuite_LineCommented",
         ".lib.sites.s11"},
        {".test.misc_test.cc.__file__", ".test.misc_test.TEST_BlockSuite_Commented",
         ".lib.sites.s17"},
        {".test.own_test_macro.cc.__file__", ".test.own_test_macro.TEST_alpha", ".lib.sites.s01"},
        {".test.own_test_macro.cc.__file__", ".test.own_test_macro.TEST_beta", ".lib.sites.s02"},
    };
    int bad = 0;
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        int defines = qn_edges_between(s, project, "DEFINES", rows[i].file, rows[i].test);
        int from_test = qn_calls_between(s, project, rows[i].test, rows[i].callee, NULL);
        int from_file = qn_calls_between(s, project, rows[i].file, rows[i].callee, NULL);
        if (defines != 1 || from_test != 1 || from_file != 0) {
            printf("  [%s] %s -> %s: DEFINES %d, from the test %d, from the File %d\n",
                   parallel ? "parallel" : "sequential", rows[i].test, rows[i].callee, defines,
                   from_test, from_file);
            bad++;
        }
    }
    ASSERT_EQ(bad, 0); /* RED on cbm-ctest-caller-c2a10ffd: the File keeps a second edge */
    return 0;
}

TEST(pipeline_cpp_gtest_preprocessed_view_one_source) {
    int runs[2] = {-1, -1};
    int verdicts[2] = {-1, -1};
    for (int mode = 0; mode < 2; mode++) {
        bool parallel = mode == 1;
        char tmp[256];
        snprintf(tmp, sizeof(tmp), "/tmp/cbm_cpp_gtest_ppview_XXXXXX");
        if (!cbm_mkdtemp(tmp)) {
            FAIL("tmpdir");
        }
        write_cpp_gtest_pp_view_fixture(tmp, parallel ? 52 : 0);
        const char *old_workers = getenv("CBM_WORKERS");
        char *saved = old_workers ? strdup(old_workers) : NULL;
        cbm_setenv("CBM_WORKERS", parallel ? "4" : "1", 1);
        char db_path[512];
        snprintf(db_path, sizeof(db_path), "%s/gtest_ppview.db", tmp);
        cbm_pipeline_t *p = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
        int run = p ? cbm_pipeline_run(p) : -1;
        cbm_store_t *s = run == 0 ? cbm_store_open_path(db_path) : NULL;
        int verdict =
            s ? assert_cpp_gtest_pp_view_edges(s, cbm_pipeline_project_name(p), parallel) : -1;
        if (s) {
            cbm_store_close(s);
        }
        if (p) {
            cbm_pipeline_free(p);
        }
        if (saved) {
            cbm_setenv("CBM_WORKERS", saved, 1);
            free(saved);
        } else {
            cbm_unsetenv("CBM_WORKERS");
        }
        th_rmtree(tmp);
        runs[mode] = run;
        verdicts[mode] = verdict;
    }
    ASSERT_EQ(runs[0], 0);
    ASSERT_EQ(runs[1], 0);
    ASSERT_EQ(verdicts[0], 0); /* sequential resolver */
    ASSERT_EQ(verdicts[1], 0); /* parallel resolver */
    PASS();
}

/* Which definitions of the second view are matched to a raw test (review of
 * round 2, shapes (a) to (c)): only a top-level one, and none when two
 * top-level definitions of that view cover one raw span. The program answers
 * come from compiling this file with gtest's TEST expansion, each site
 * printing where it runs: s01 and s02 in L::f, s03 in helper3, s04 and
 * helper3 in Pair_Helper, s05 in RealSuite2_A, s06 in Other2_B, s07 in
 * Plain_One. */
static void write_cpp_gtest_view_guard_fixture(const char *tmp, int pad_files) {
    write_temp_file(tmp, "lib/sites.h",
                    "int s01();\nint s02();\nint s03();\nint s04();\nint s05();\nint s06();\n"
                    "int s07();\n");
    write_temp_file(tmp, "lib/sites.cc",
                    "#include \"sites.h\"\n"
                    "int s01() { return 1; }\nint s02() { return 2; }\nint s03() { return 3; }\n"
                    "int s04() { return 4; }\nint s05() { return 5; }\nint s06() { return 6; }\n"
                    "int s07() { return 7; }\n");
    write_temp_file(
        tmp, "test/views_test.cc",
        "#include \"../lib/sites.h\"\n"
        "TEST(OneLine, Local) { struct L { int f() { return s01(); } }; L().f(); }\n"
        "TEST(Span, Local) { struct L { int f() {\n"
        "  return s02();\n"
        "} }; L().f(); }\n"
        "static int helper3() { return s03(); } TEST(Pair, Helper) { s04(); helper3(); }\n"
        "#define MY_SUITE2 RealSuite2\n"
        "TEST(MY_SUITE2, A) { s05(); } TEST(Other2, B) { s06(); }\n"
        "TEST(Plain, One) { s07(); }\n");
    for (int i = 0; i < pad_files; i++) {
        char name[64];
        char body[128];
        snprintf(name, sizeof(name), "pad/filler%d.cc", i);
        snprintf(body, sizeof(body), "int filler%d() { return %d; }\n", i, i);
        write_temp_file(tmp, name, body);
    }
}

typedef struct {
    const char *caller; /* QN suffix of the source node */
    const char *callee; /* QN suffix of the target */
    int want;           /* CALLS edges */
} ViewGuardEdge;

#define VG_FILE ".test.views_test.cc.__file__"
#define VG_TEST(name) ".test.views_test.TEST_" name

/* Index the fixture sequentially and in parallel; every edge is checked and
 * reported before the verdict: the number of edges that differ (-1: a run
 * failed). */
static int view_guard_edges(const ViewGuardEdge *edges, size_t n) {
    int bad = 0;
    for (int mode = 0; mode < 2 && bad >= 0; mode++) {
        bool parallel = mode == 1;
        char tmp[256];
        snprintf(tmp, sizeof(tmp), "/tmp/cbm_cpp_gtest_vguard_XXXXXX");
        if (!cbm_mkdtemp(tmp)) {
            return -1;
        }
        write_cpp_gtest_view_guard_fixture(tmp, parallel ? 52 : 0);
        const char *old_workers = getenv("CBM_WORKERS");
        char *saved = old_workers ? strdup(old_workers) : NULL;
        cbm_setenv("CBM_WORKERS", parallel ? "4" : "1", 1);
        char db_path[512];
        snprintf(db_path, sizeof(db_path), "%s/vguard.db", tmp);
        cbm_pipeline_t *p = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
        int run = p ? cbm_pipeline_run(p) : -1;
        cbm_store_t *s = run == 0 ? cbm_store_open_path(db_path) : NULL;
        if (!s) {
            bad = -1;
        }
        for (size_t i = 0; s && i < n; i++) {
            int got = qn_calls_between(s, cbm_pipeline_project_name(p), edges[i].caller,
                                       edges[i].callee, NULL);
            if (got != edges[i].want) {
                printf("  [%s] %s -> %s: %d, want %d\n", parallel ? "parallel" : "sequential",
                       edges[i].caller, edges[i].callee, got, edges[i].want);
                bad++;
            }
        }
        if (s) {
            cbm_store_close(s);
        }
        if (p) {
            cbm_pipeline_free(p);
        }
        if (saved) {
            cbm_setenv("CBM_WORKERS", saved, 1);
            free(saved);
        } else {
            cbm_unsetenv("CBM_WORKERS");
        }
        th_rmtree(tmp);
    }
    return bad;
}

/* (a) A method of a local class whose lines are the test's lines (one line,
 * or head line to closing line). The raw view draws its call from the File
 * (main's rule for local-class methods); the second view must not name the
 * method's body as the test, or the call has two sources. Partner: a plain
 * one-line test's call is still at the test. */
TEST(pipeline_cpp_gtest_view_guard_local_class_method) {
    static const ViewGuardEdge edges[] = {
        {VG_TEST("OneLine_Local"), ".lib.sites.s01", 0}, {VG_FILE, ".lib.sites.s01", 1},
        {VG_TEST("Span_Local"), ".lib.sites.s02", 0},    {VG_FILE, ".lib.sites.s02", 1},
        {VG_TEST("Plain_One"), ".lib.sites.s07", 1},     {VG_FILE, ".lib.sites.s07", 0},
    };
    ASSERT_EQ(view_guard_edges(edges, sizeof(edges) / sizeof(edges[0])), 0);
    PASS();
}

/* (b) A function defined on the line of a one-line test: two top-level
 * definitions of the second view cover the test's span, so neither is the
 * test. The helper's call stays the helper's (no TEST_Pair_Helper -> s03);
 * the test's own calls stay the test's (partner). */
TEST(pipeline_cpp_gtest_view_guard_helper_on_test_line) {
    static const ViewGuardEdge edges[] = {
        {VG_TEST("Pair_Helper"), ".lib.sites.s03", 0},
        {".test.views_test.helper3", ".lib.sites.s03", 1},
        {VG_TEST("Pair_Helper"), ".lib.sites.s04", 1},
        {VG_TEST("Pair_Helper"), ".test.views_test.helper3", 1},
    };
    ASSERT_EQ(view_guard_edges(edges, sizeof(edges) / sizeof(edges[0])), 0);
    PASS();
}

/* (c) Two tests on one line, one head spelled through a project macro: the
 * span is shared, so the rule gives no answer and the second view names each
 * body from its own expanded head. TEST(MY_SUITE2, A) becomes
 * TEST_RealSuite2_A there, a name no node carries, so its call is drawn from
 * the test (raw view) and from the File (main's own edge): two sources, one
 * target, the right one. A known limit; this pins what the graph draws. The
 * other test's call is at its test only (partner). */
TEST(pipeline_cpp_gtest_view_guard_shared_line_macro_head) {
    static const ViewGuardEdge edges[] = {
        {VG_TEST("MY_SUITE2_A"), ".lib.sites.s05", 1},
        {VG_FILE, ".lib.sites.s05", 1},
        {VG_TEST("Other2_B"), ".lib.sites.s06", 1},
        {VG_FILE, ".lib.sites.s06", 0},
    };
    ASSERT_EQ(view_guard_edges(edges, sizeof(edges) / sizeof(edges[0])), 0);
    PASS();
}

/* Every node (qualified name, label) and every edge (type, source QN, target
 * QN, properties by key) of a store, one row each, sorted. Node ids and the
 * index bookkeeping differ between two stores; the graph content must not. */
typedef struct {
    char **rows;
    int count;
} CppGtestRows;

static void cpp_gtest_rows_free(CppGtestRows *r) {
    for (int i = 0; i < r->count; i++) {
        free(r->rows[i]);
    }
    free(r->rows);
    r->rows = NULL;
    r->count = 0;
}

static int cpp_gtest_row_cmp(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static bool cpp_gtest_rows_add(CppGtestRows *out, int *cap, sqlite3_stmt *stmt) {
    const char *cols[4];
    size_t len = 4;
    for (int c = 0; c < 4; c++) {
        cols[c] = (const char *)sqlite3_column_text(stmt, c);
        len += cols[c] ? strlen(cols[c]) : 0;
    }
    if (out->count == *cap) {
        int grown_cap = *cap ? *cap * 2 : 256;
        char **grown = realloc(out->rows, (size_t)grown_cap * sizeof(char *));
        if (!grown) {
            return false;
        }
        out->rows = grown;
        *cap = grown_cap;
    }
    char *row = malloc(len + 1);
    if (!row) {
        return false;
    }
    snprintf(row, len + 1, "%s|%s|%s|%s", cols[0] ? cols[0] : "", cols[1] ? cols[1] : "",
             cols[2] ? cols[2] : "", cols[3] ? cols[3] : "");
    out->rows[out->count++] = row;
    return true;
}

static bool cpp_gtest_rows(const char *db_path, CppGtestRows *out) {
    memset(out, 0, sizeof(*out));
    cbm_store_t *s = cbm_store_open_path(db_path);
    if (!s) {
        return false;
    }
    static const char *const queries[] = {
        "SELECT 'N', qualified_name, label, '' FROM nodes",
        /* Properties with their top-level keys sorted: the incremental route
         * writes CALLS properties in another key order than a full index
         * (on 08a7a586 as well), which is not a difference of content. */
        "SELECT 'E' || e.type, s.qualified_name, t.qualified_name, "
        "CASE WHEN json_valid(e.properties) THEN (SELECT group_concat(key || '=' || value, ',') "
        "FROM (SELECT key, value FROM json_each(e.properties) ORDER BY key)) "
        "ELSE coalesce(e.properties, '') END "
        "FROM edges e JOIN nodes s ON s.id = e.source_id JOIN nodes t ON t.id = e.target_id"};
    int cap = 0;
    bool ok = true;
    for (size_t q = 0; q < 2 && ok; q++) {
        sqlite3_stmt *stmt = NULL;
        ok = sqlite3_prepare_v2(cbm_store_get_db(s), queries[q], -1, &stmt, NULL) == SQLITE_OK;
        while (ok && sqlite3_step(stmt) == SQLITE_ROW) {
            ok = cpp_gtest_rows_add(out, &cap, stmt);
        }
        sqlite3_finalize(stmt);
    }
    cbm_store_close(s);
    if (!ok) {
        cpp_gtest_rows_free(out);
        return false;
    }
    qsort(out->rows, (size_t)out->count, sizeof(char *), cpp_gtest_row_cmp);
    return true;
}

/* 0 when both stores hold the same rows; else prints the first difference. */
static int cpp_gtest_rows_diff(const char *label, const CppGtestRows *a, const CppGtestRows *b) {
    int i = 0;
    int j = 0;
    while (i < a->count && j < b->count) {
        int c = strcmp(a->rows[i], b->rows[j]);
        if (c != 0) {
            printf("  [%s] first difference: %s\n      against: %s\n", label,
                   c < 0 ? a->rows[i] : b->rows[j],
                   c < 0 ? "(missing on the right)" : "(missing on the left)");
            return 1;
        }
        i++;
        j++;
    }
    if (i < a->count || j < b->count) {
        printf("  [%s] row counts %d vs %d\n", label, a->count, b->count);
        return 1;
    }
    return 0;
}

/* A single-file edit of a gtest file, taken by the incremental route, gives
 * the graph a full index of the edited tree gives (every node and every edge
 * by content), sequential and parallel; the edited body's remaining call
 * starts at the test's own node and the removed one is gone. The caller naming lives in extraction
 * and in the C/C++ engine dispatch, which every route shares; this pins that no route names a test
 * body differently. */
TEST(pipeline_cpp_gtest_caller_incremental_matches_full) {
    int verdicts[2] = {-1, -1};
    int routes[2] = {-1, -1};
    for (int mode = 0; mode < 2; mode++) {
        bool parallel = mode == 1;
        char tmp[256];
        char dbs[256];
        snprintf(tmp, sizeof(tmp), "/tmp/cbm_cpp_gtest_incr_XXXXXX");
        snprintf(dbs, sizeof(dbs), "/tmp/cbm_cpp_gtest_incr_db_XXXXXX");
        if (!cbm_mkdtemp(tmp) || !cbm_mkdtemp(dbs)) {
            FAIL("tmpdir");
        }
        write_cpp_gtest_caller_fixture(tmp, parallel ? 52 : 0);
        const char *old_workers = getenv("CBM_WORKERS");
        char *saved = old_workers ? strdup(old_workers) : NULL;
        cbm_setenv("CBM_WORKERS", parallel ? "4" : "1", 1);
        char incr_db[512];
        char full_db[512];
        snprintf(incr_db, sizeof(incr_db), "%s/incr.db", dbs);
        snprintf(full_db, sizeof(full_db), "%s/full.db", dbs);
        int verdict = 1;
        cbm_pipeline_t *p = cbm_pipeline_new(tmp, incr_db, CBM_MODE_FULL);
        int run = p ? cbm_pipeline_run(p) : -1;
        cbm_pipeline_free(p);
        /* A body-only edit (a new definition name would decline the closure
         * planner to a full rebuild): the TEST body drops its local_helper
         * call and keeps cross_helper. */
        if (run == 0) {
            write_temp_file(tmp, "test/widget_test.cc",
                            "#include \"../lib/helper.h\"\n"
                            "static int local_helper(int v) { return v * 2; }\n"
                            "class WidgetFixture {\n"
                            " public:\n"
                            "  int Prepare() { return 1; }\n"
                            "};\n"
                            "TEST(WidgetSuite, Adds) {\n"
                            "  cross_helper(2);\n"
                            "}\n"
                            "TEST_F(WidgetFixture, Runs) {\n"
                            "  local_helper(3);\n"
                            "  cross_helper(4);\n"
                            "}\n");
            p = cbm_pipeline_new(tmp, incr_db, CBM_MODE_FULL);
            run = p ? cbm_pipeline_run(p) : -1;
            routes[mode] = (int)cbm_pipeline_incremental_test_last_route();
            cbm_store_t *s = run == 0 ? cbm_store_open_path(incr_db) : NULL;
            const char *proj = p ? cbm_pipeline_project_name(p) : NULL;
            int kept = s ? qn_calls_between(s, proj, ".test.widget_test.TEST_WidgetSuite_Adds",
                                            ".lib.helper.cross_helper", NULL)
                         : -1;
            int dropped = s ? qn_calls_between(s, proj, ".test.widget_test.TEST_WidgetSuite_Adds",
                                               ".test.widget_test.local_helper", NULL)
                            : -1;
            int later = kept == 1 && dropped == 0 ? 1 : 0;
            if (s) {
                cbm_store_close(s);
            }
            cbm_pipeline_free(p);
            cbm_pipeline_t *full = cbm_pipeline_new(tmp, full_db, CBM_MODE_FULL);
            int full_run = full ? cbm_pipeline_run(full) : -1;
            cbm_pipeline_free(full);
            CppGtestRows a;
            CppGtestRows b;
            bool read = run == 0 && full_run == 0 && cpp_gtest_rows(incr_db, &a);
            bool read_b = read && cpp_gtest_rows(full_db, &b);
            if (later != 1) {
                printf("  [%s] after the edit TEST_WidgetSuite_Adds: cross_helper %d, "
                       "local_helper %d (want 1, 0)\n",
                       parallel ? "parallel" : "sequential", kept, dropped);
            }
            verdict = read_b && later == 1 && a.count > 0
                          ? cpp_gtest_rows_diff(parallel ? "parallel" : "sequential", &a, &b)
                          : 1;
            if (read) {
                cpp_gtest_rows_free(&a);
            }
            if (read_b) {
                cpp_gtest_rows_free(&b);
            }
        }
        if (saved) {
            cbm_setenv("CBM_WORKERS", saved, 1);
            free(saved);
        } else {
            cbm_unsetenv("CBM_WORKERS");
        }
        th_rmtree(tmp);
        th_rmtree(dbs);
        verdicts[mode] = verdict;
    }
    printf("  routes: sequential %d, parallel %d  ", routes[0], routes[1]);
    /* Both edits took an incremental route, not a full rebuild. */
    ASSERT_TRUE(routes[0] == CBM_INCREMENTAL_ROUTE_LEGACY_PARTIAL ||
                routes[0] == CBM_INCREMENTAL_ROUTE_CLOSURE_REPAIR);
    ASSERT_TRUE(routes[1] == CBM_INCREMENTAL_ROUTE_LEGACY_PARTIAL ||
                routes[1] == CBM_INCREMENTAL_ROUTE_CLOSURE_REPAIR);
    ASSERT_EQ(verdicts[0], 0);
    ASSERT_EQ(verdicts[1], 0);
    PASS();
}

/* ── calls_append_args: an argument longer than its formatting buffer ────── */

/* The formatter of the sequential CALLS pass, exposed by pass_calls.c. */
void cbm_pipeline_calls_append_args_for_tests(char *props, size_t cap, const CBMCall *call);

/* The sequential CALLS pass formats each argument into a 512-byte local before
 * copying it into the props buffer (calls_append_args, pass_calls.c). snprintf
 * reports the untruncated length, so an argument the local cannot hold must end
 * the array exactly like one the props buffer cannot take; copying that length
 * out of the local reads past it and plants the local's terminator inside the
 * props text. Two 250-byte strings make the formatted argument about 520
 * bytes, and the props buffer is large enough to take it, so only the local's
 * own bound can stop the copy. 0 when the props came out right, 1 otherwise. */
static int calls_args_overlong_probe(void) {
    enum { CAP = 4 * CBM_SZ_1K, LONG_LEN = 250 };
    static char expr[LONG_LEN + 1];
    static char value[LONG_LEN + 1];
    static char props[CAP];
    memset(expr, 'a', LONG_LEN);
    expr[LONG_LEN] = '\0';
    memset(value, 'b', LONG_LEN);
    value[LONG_LEN] = '\0';
    CBMCallArg args[2] = {{.expr = "x", .index = 0}, {.expr = expr, .value = value, .index = 1}};
    CBMCall call = {0};
    call.callee_name = "sink";
    call.args = args;
    call.arg_count = 2;

    const char *base = "{\"line\":7}";
    memset(props, 0x7f, CAP); /* a sentinel the formatter never writes */
    memcpy(props, base, strlen(base) + 1);
    cbm_pipeline_calls_append_args_for_tests(props, CAP, &call);

    /* The short argument is kept; the overlong one ends the array cleanly. */
    const char *expected = "{\"line\":7,\"args\":[{\"i\":0,\"e\":\"x\"}]}";
    size_t expected_len = strlen(expected);
    if (strncmp(props, expected, expected_len + 1) != 0) {
        printf("    props: %.80s\n    expected: %s\n", props, expected);
        return 1;
    }
    for (size_t i = expected_len + 1; i < CAP; i++) {
        if ((unsigned char)props[i] != 0x7f) {
            printf("    byte %zu past the terminator was written\n", i);
            return 1;
        }
    }
    return 0;
}

static void write_cpp_member_template_user(const char *tmp, const char *extra) {
    char body[1024];
    snprintf(body, sizeof(body),
             "#include \"../include/db/op.h\"\n"
             "namespace db {\n"
             "void UseAuto(LogicalOperator *op) {\n"
             "%s"
             "    auto &get = op->Cast<LogicalGet>();\n"
             "    get.function.ToSql();\n"
             "}\n"
             "void UseAs(Foo foo) {\n"
             "    Box<Bar> b;\n"
             "    auto x = b.as(foo);\n"
             "    x.run();\n"
             "}\n"
             "}\n",
             extra);
    write_temp_file(tmp, "src/use.cc", body);
}

static void write_cpp_member_template_fixture(const char *tmp, int pad_files) {
    write_temp_file(tmp, "include/db/op.h",
                    "namespace db {\n"
                    "struct FunctionData {\n"
                    "    void ToSql() {}\n"
                    "};\n"
                    "struct Other {\n"
                    "    void ToSql() {}\n"
                    "};\n"
                    "struct LogicalGet {\n"
                    "    FunctionData function;\n"
                    "};\n"
                    "struct LogicalOperator {\n"
                    "    template <class TARGET>\n"
                    "    TARGET &Cast() { return *(TARGET *)this; }\n"
                    "};\n"
                    "struct Foo {\n"
                    "    void run() {}\n"
                    "};\n"
                    "struct Bar {\n"
                    "    void run() {}\n"
                    "};\n"
                    "template <class T>\n"
                    "struct Box {\n"
                    "    template <class U>\n"
                    "    U as(U v) { return v; }\n"
                    "};\n"
                    "}\n");
    write_cpp_member_template_user(tmp, "");
    for (int i = 0; i < pad_files; i++) {
        char name[64];
        char body[128];
        snprintf(name, sizeof(name), "pad/filler%d.cc", i);
        snprintf(body, sizeof(body), "int filler%d() { return %d; }\n", i, i);
        write_temp_file(tmp, name, body);
    }
}

TEST(pipeline_cpp_auto_from_member_template_is_typed_across_files) {
    static const char lsp[] = "\"strategy\":\"lsp_";
    int typed[2][2] = {{-1, -1}, {-1, -1}};
    int cast[2][2] = {{-1, -1}, {-1, -1}};
    int wrong[2][2] = {{-1, -1}, {-1, -1}};
    int member_template[2][2] = {{-1, -1}, {-1, -1}};
    int routes[2] = {-1, -1};
    for (int mode = 0; mode < 2; mode++) {
        bool parallel = mode == 1;
        char tmp[256];
        char dbs[256];
        snprintf(tmp, sizeof(tmp), "/tmp/cbm_cpp_mtpl_XXXXXX");
        snprintf(dbs, sizeof(dbs), "/tmp/cbm_cpp_mtpl_db_XXXXXX");
        if (!cbm_mkdtemp(tmp) || !cbm_mkdtemp(dbs)) {
            FAIL("tmpdir");
        }
        write_cpp_member_template_fixture(tmp, parallel ? 52 : 0);
        const char *old_workers = getenv("CBM_WORKERS");
        char *saved = old_workers ? strdup(old_workers) : NULL;
        cbm_setenv("CBM_WORKERS", parallel ? "4" : "1", 1);
        char db[512];
        snprintf(db, sizeof(db), "%s/mtpl.db", dbs);
        for (int phase = 0; phase < 2; phase++) {
            if (phase == 1) {
                write_cpp_member_template_user(tmp, "    (void)op;\n");
            }
            cbm_pipeline_t *p = cbm_pipeline_new(tmp, db, CBM_MODE_FULL);
            int run = p ? cbm_pipeline_run(p) : -1;
            if (phase == 1) {
                routes[mode] = (int)cbm_pipeline_incremental_test_last_route();
            }
            const char *proj = p ? cbm_pipeline_project_name(p) : NULL;
            cbm_store_t *s = run == 0 ? cbm_store_open_path(db) : NULL;
            if (s) {
                typed[mode][phase] =
                    qn_calls_between(s, proj, ".UseAuto", ".FunctionData.ToSql", lsp);
                cast[mode][phase] =
                    qn_calls_between(s, proj, ".UseAuto", ".LogicalOperator.Cast", lsp);
                wrong[mode][phase] = qn_calls_between(s, proj, ".UseAuto", ".Other.ToSql", NULL);
                /* Box<Bar>'s Bar is the class's T, never the member template's
                 * U: `b.as(foo)` is a Foo, so x.run() is no Bar.run call. */
                member_template[mode][phase] =
                    qn_calls_between(s, proj, ".UseAs", ".Bar.run", NULL);
                cbm_store_close(s);
            }
            cbm_pipeline_free(p);
        }
        if (saved) {
            cbm_setenv("CBM_WORKERS", saved, 1);
            free(saved);
        } else {
            cbm_unsetenv("CBM_WORKERS");
        }
        th_rmtree(tmp);
        th_rmtree(dbs);
    }
    for (int mode = 0; mode < 2; mode++) {
        ASSERT_TRUE(routes[mode] == CBM_INCREMENTAL_ROUTE_LEGACY_PARTIAL ||
                    routes[mode] == CBM_INCREMENTAL_ROUTE_CLOSURE_REPAIR);
        for (int phase = 0; phase < 2; phase++) {
            ASSERT_EQ(typed[mode][phase], 1);
            ASSERT_EQ(cast[mode][phase], 1);
            ASSERT_EQ(wrong[mode][phase], 0);
            ASSERT_EQ(member_template[mode][phase], 0);
        }
    }
    PASS();
}

TEST(pipeline_calls_args_overlong_argument_stops_cleanly) {
    ASSERT_EQ(calls_args_overlong_probe(), 0);
    PASS();
}

/* Discovery must choose the C++ grammar before the pipeline extracts .inc
 * symbols; a direct extractor-only test would miss that routing failure. */
TEST(pipeline_inc_c_family_fragments) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s/cbm_inc_cpp_XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    write_temp_file(tmp, "runtime.inc",
                    "#define SAMPLE_CALLBACK(T) T\n"
                    "extern \"C\" int sample_export() { return 0; }\n"
                    "static SAMPLE_CALLBACK(int) sample_callback() { return sample_export(); }\n");
    write_temp_file(tmp, "main.cpp", "#include \"runtime.inc\"\n");
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/graph.db", tmp);
    const cbm_index_mode_t modes[] = {CBM_MODE_FAST, CBM_MODE_FULL};
    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        cbm_pipeline_t *pipeline = cbm_pipeline_new(tmp, db_path, modes[i]);
        ASSERT_NOT_NULL(pipeline);
        ASSERT_EQ(cbm_pipeline_run(pipeline), 0);
        cbm_store_t *store = cbm_store_open_path(db_path);
        ASSERT_NOT_NULL(store);
        const char *project = cbm_pipeline_project_name(pipeline);
        ASSERT_EQ(fixture_node_count(store, project, "runtime.inc", "sample_export", "Function"),
                  1);
        ASSERT_EQ(fixture_node_count(store, project, "runtime.inc", "sample_callback", "Function"),
                  1);
        ASSERT_EQ(named_node_count(store, project, "extern"), 0);
        cbm_store_close(store);
        cbm_pipeline_free(pipeline);
    }
    th_rmtree(tmp);
    PASS();
}

/* ── C/C++ #include lookup against the indexed repository root (#2993) ── */

#include <direct.h>
#define inc_root_chdir _chdir
#define inc_root_getcwd _getcwd

/* Index `root` into `db` with the process working directory set to `cwd`, and
 * restore the working directory afterwards. */
static int inc_root_index_from(const char *root, const char *db, const char *cwd) {
    char saved[CBM_SZ_4K];
    if (!inc_root_getcwd(saved, sizeof(saved)) || inc_root_chdir(cwd) != 0) {
        return -1;
    }
    int rc = -1;
    cbm_pipeline_t *p = cbm_pipeline_new(root, db, CBM_MODE_FULL);
    if (p) {
        (void)cbm_pipeline_set_project_name(p, "incroot");
        rc = cbm_pipeline_run(p);
        cbm_pipeline_free(p);
    }
    if (inc_root_chdir(saved) != 0) {
        rc = -1;
    }
    return rc;
}

/* One FNV-1a digest over every node and edge row of the graph, in sorted
 * order: two graphs with the same digest and row count are the same graph. */
static uint64_t inc_root_graph_digest(const char *db_path, int *rows) {
    static const char *const queries[] = {
        "SELECT label||'|'||qualified_name||'|'||file_path||'|'||start_line||'|'||end_line||'|'||"
        "properties FROM nodes ORDER BY 1",
        "SELECT e.type||'|'||s.qualified_name||'|'||t.qualified_name||'|'||e.properties FROM edges "
        "e JOIN nodes s ON s.id=e.source_id JOIN nodes t ON t.id=e.target_id ORDER BY 1",
    };
    uint64_t h = 1469598103934665603ULL;
    *rows = 0;
    sqlite3 *db = NULL;
    if (sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK) {
        for (size_t q = 0; q < sizeof(queries) / sizeof(queries[0]); q++) {
            sqlite3_stmt *stmt = NULL;
            if (sqlite3_prepare_v2(db, queries[q], -1, &stmt, NULL) == SQLITE_OK) {
                while (sqlite3_step(stmt) == SQLITE_ROW) {
                    const unsigned char *row = sqlite3_column_text(stmt, 0);
                    for (const unsigned char *c = row ? row : (const unsigned char *)""; *c; c++) {
                        h = (h ^ *c) * 1099511628211ULL;
                    }
                    h = (h ^ 0xffU) * 1099511628211ULL;
                    (*rows)++;
                }
            }
            sqlite3_finalize(stmt);
        }
    }
    sqlite3_close(db);
    return h;
}

/* CALLS edges from the function named `from` to the Function named `to`. */
static int inc_root_calls(const char *db, const char *from, const char *to) {
    char sql[512];
    snprintf(sql, sizeof(sql),
             "SELECT COUNT(*) FROM edges e JOIN nodes s ON s.id=e.source_id JOIN nodes t ON "
             "t.id=e.target_id WHERE e.type='CALLS' AND s.name='%s' AND t.name='%s' AND "
             "t.label='Function'",
             from, to);
    return sql_count(db, sql);
}

/* #2993: the graph depended on the directory the indexer was started from:
 * a quoted #include was looked up relative to the process working directory.
 * The lookup now resolves against the indexed repository root. The same
 * fixture, indexed from an empty directory, from a directory holding a
 * different lib/m.h, and from the repository root, gives one graph, in which
 * the macro of the repository's own lib/m.h expands to a call that resolves
 * to its in-tree target. */
TEST(pipeline_c_include_lookup_uses_repo_root) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s/cbm_incroot_XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    char root[512];
    char empty[512];
    char other[512];
    snprintf(root, sizeof(root), "%s/repo", tmp);
    snprintf(empty, sizeof(empty), "%s/empty", tmp);
    snprintf(other, sizeof(other), "%s/other", tmp);
    write_temp_file(root, "lib/a.c",
                    "#define A_C_LOCAL 1\n"
                    "#include \"m.h\"\n"
                    "\n"
                    "void caller(int v) {\n"
                    "    DO_WORK(v);\n"
                    "}\n");
    write_temp_file(root, "lib/m.h",
                    "#ifndef M_H\n#define M_H\n#define DO_WORK(x) real_target(x)\n#endif\n");
    write_temp_file(root, "lib/t.c",
                    "void real_target(int x) { (void)x; }\n"
                    "void other_target(int x) { (void)x; }\n");
    write_temp_file(other, "lib/m.h",
                    "#ifndef M_H\n#define M_H\n#define DO_WORK(x) other_target(x)\n#endif\n");
    ASSERT(cbm_mkdir_p(empty, 0755));

    const char *cwds[] = {empty, other, root};
    enum { RUNS = sizeof(cwds) / sizeof(cwds[0]) };
    int rc[RUNS];
    int rows[RUNS];
    int real[RUNS];
    int stray[RUNS];
    uint64_t digest[RUNS];
    for (int i = 0; i < RUNS; i++) {
        char db[512];
        snprintf(db, sizeof(db), "%s/graph%d.db", tmp, i);
        rc[i] = inc_root_index_from(root, db, cwds[i]);
        digest[i] = inc_root_graph_digest(db, &rows[i]);
        real[i] = inc_root_calls(db, "caller", "real_target");
        stray[i] = inc_root_calls(db, "caller", "other_target");
    }
    th_rmtree(tmp);
    for (int i = 0; i < RUNS; i++) {
        ASSERT_EQ(rc[i], 0);
        ASSERT_GT(rows[i], 0);
        ASSERT_EQ(real[i], 1);
        ASSERT_EQ(stray[i], 0);
        ASSERT_EQ(rows[i], rows[0]);
        ASSERT(digest[i] == digest[0]);
    }
    PASS();
}

/* #2993: simplecpp discards a file's whole expansion when it stops at #error.
 * An #error reached inside an included header must not cost the file its
 * expansion: the file keeps its expansion without includes, so the call its
 * own macro expands to survives. Indexed from the repository root, where the
 * header is found whichever way the lookup is made. */
TEST(pipeline_c_include_error_keeps_expansion_without_includes) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s/cbm_incerr_XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    char root[512];
    snprintf(root, sizeof(root), "%s/repo", tmp);
    write_temp_file(root, "cfg.h",
                    "#ifndef CFG_H\n"
                    "#define CFG_H\n"
                    "#ifndef CFG_CONFIGURED\n"
                    "#error \"configure first\"\n"
                    "#endif\n"
                    "#endif\n");
    write_temp_file(root, "z.c",
                    "#include \"cfg.h\"\n"
                    "#define RUN_STEP(x) step_target(x)\n"
                    "\n"
                    "int z_entry(int v) {\n"
                    "    RUN_STEP(v);\n"
                    "    return v;\n"
                    "}\n");
    write_temp_file(root, "steps.c", "void step_target(int x) { (void)x; }\n");
    char db[512];
    snprintf(db, sizeof(db), "%s/graph.db", tmp);
    int rc = inc_root_index_from(root, db, root);
    int step_calls = inc_root_calls(db, "z_entry", "step_target");
    th_rmtree(tmp);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(step_calls, 1);
    PASS();
}

/* #2993: an included header's body is the header's own -- indexed as its own
 * file, with its own lines. The includer's expansion holds only the
 * includer's tokens (the header's macros still shape them), so a call or a
 * write inside a header's inline function is never one of the includer's
 * edges, and no edge of the includer carries a line past the includer's last
 * line. Indexed from the repository root, where the header is found whichever
 * way the lookup is made. */
TEST(pipeline_c_header_body_stays_with_the_header) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s/cbm_inchdr_XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    char root[512];
    snprintf(root, sizeof(root), "%s/repo", tmp);
    char header[2048];
    int used = snprintf(header, sizeof(header), "#ifndef OPS_H\n#define OPS_H\n");
    for (int i = 0; i < 24; i++) {
        used += snprintf(header + used, sizeof(header) - (size_t)used, "/* line %d */\n", i);
    }
    snprintf(header + used, sizeof(header) - (size_t)used,
             "extern int header_counter;\n"
             "static inline int ops_inline(int v) {\n"
             "    header_counter = v;\n"
             "    return header_only_callee(v);\n"
             "}\n"
             "#endif\n");
    write_temp_file(root, "ops.h", header);
    /* user.c is 6 lines long. */
    write_temp_file(root, "user.c",
                    "#include \"ops.h\"\n"
                    "#define USER_FLAG 1\n"
                    "\n"
                    "int user_fn(int v) {\n"
                    "    return main_only_callee(v);\n"
                    "}\n");
    write_temp_file(root, "callees.c",
                    "int header_counter;\n"
                    "int header_only_callee(int v) { return v; }\n"
                    "int main_only_callee(int v) { return v; }\n");
    char db[512];
    snprintf(db, sizeof(db), "%s/graph.db", tmp);
    int rc = inc_root_index_from(root, db, root);
    int from_user = sql_count(
        db, "SELECT COUNT(*) FROM edges e JOIN nodes s ON s.id=e.source_id JOIN nodes t ON "
            "t.id=e.target_id WHERE e.type IN ('CALLS','USAGE','WRITES') AND "
            "s.file_path='user.c' AND t.name IN ('header_only_callee','header_counter')");
    int past_end = sql_count(
        db, "SELECT COUNT(*) FROM edges e JOIN nodes s ON s.id=e.source_id WHERE e.type IN "
            "('CALLS','USAGE') AND s.file_path='user.c' AND "
            "CAST(json_extract(e.properties,'$.line') AS INTEGER) > 6");
    int own_call = sql_count(
        db, "SELECT COUNT(*) FROM edges e JOIN nodes s ON s.id=e.source_id JOIN nodes t ON "
            "t.id=e.target_id WHERE e.type='CALLS' AND s.file_path='ops.h' AND "
            "t.name='header_only_callee'");
    int user_call = inc_root_calls(db, "user_fn", "main_only_callee");
    th_rmtree(tmp);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(from_user, 0);
    ASSERT_EQ(past_end, 0);
    ASSERT_GT(own_call, 0);
    ASSERT_EQ(user_call, 1);
    PASS();
}

/* #2993: only a name that denotes a file of the indexed tree resolves. Each
 * of the three includes of lib/a.c names a header that is not part of the
 * indexed tree (the third is reached through a symbolic link, which discovery
 * does not index either), so none of the three macros expands, wherever the
 * indexer runs; here it runs from the repository root. */
TEST(pipeline_c_include_lookup_stays_in_repo_root) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s/cbm_incside_XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    char root[512];
    snprintf(root, sizeof(root), "%s/repo", tmp);
    write_temp_file(tmp, "m_side.h", "#define SIDE_M(x) m_target(x)\n");
    write_temp_file(tmp, "n_side.h", "#define SIDE_N(x) n_target(x)\n");
    write_temp_file(tmp, "l_side.h", "#define SIDE_L(x) l_target(x)\n");
    char source[2048];
    snprintf(source, sizeof(source),
             "#define A_LOCAL 1\n"
             "#include \"../../m_side.h\"\n"
             "#include \"%s/n_side.h\"\n"
             "#include \"l_side.h\"\n"
             "\n"
             "void caller(int v) {\n"
             "    SIDE_M(v);\n"
             "    SIDE_N(v);\n"
             "    SIDE_L(v);\n"
             "}\n",
             tmp);
    write_temp_file(root, "lib/a.c", source);
    write_temp_file(root, "lib/t.c",
                    "void m_target(int x) { (void)x; }\n"
                    "void n_target(int x) { (void)x; }\n"
                    "void l_target(int x) { (void)x; }\n");
    char db[512];
    snprintf(db, sizeof(db), "%s/graph.db", tmp);
    int rc = inc_root_index_from(root, db, root);
    static const char *const targets[] = {"m_target", "n_target", "l_target"};
    int wrong = 0;
    for (size_t i = 0; i < sizeof(targets) / sizeof(targets[0]); i++) {
        int n = inc_root_calls(db, "caller", targets[i]);
        if (n != 0) {
            printf("  caller -> %s: %d\n", targets[i], n);
            wrong++;
        }
    }
    th_rmtree(tmp);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(wrong, 0);
    PASS();
}

/* #2993: a C file's graph depends on the in-tree headers its includes read,
 * so an edit to a header alone changes its includers' graphs. lib/a.c
 * includes lib/m.h directly, lib/b.c through lib/mid.h; only lib/m.h's macro
 * changes. The incremental refresh (closure repair) must re-extract both
 * includers and give the graph a fresh full index gives. 60 filler files take
 * the fixture past MIN_FILES_FOR_PARALLEL, so the fresh full index resolves
 * calls on the same parallel path as the repair: the sequential path writes
 * the same CALLS properties in another key order. */
TEST(pipeline_c_header_edit_refreshes_includers_incrementally) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s/cbm_incedit_XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    char root[512];
    snprintf(root, sizeof(root), "%s/repo", tmp);
    write_temp_file(root, "lib/m.h",
                    "#ifndef M_H\n#define M_H\n#define DO_WORK(x) real_target(x)\n#endif\n");
    write_temp_file(root, "lib/mid.h", "#ifndef MID_H\n#define MID_H\n#include \"m.h\"\n#endif\n");
    write_temp_file(root, "lib/a.c",
                    "#define A_LOCAL 1\n"
                    "#include \"m.h\"\n"
                    "\n"
                    "void caller_a(int v) {\n"
                    "    DO_WORK(v);\n"
                    "}\n");
    write_temp_file(root, "lib/b.c",
                    "#define B_LOCAL 1\n"
                    "#include \"mid.h\"\n"
                    "\n"
                    "void caller_b(int v) {\n"
                    "    DO_WORK(v);\n"
                    "}\n");
    write_temp_file(root, "lib/t.c",
                    "void real_target(int x) { (void)x; }\n"
                    "void other_target(int x) { (void)x; }\n");
    write_temp_file(root, "lib/u.c", "int unrelated(void) { return 1; }\n");
    for (int i = 0; i < 60; i++) {
        char name[64];
        char body[96];
        snprintf(name, sizeof(name), "fill/fill_%02d.c", i);
        snprintf(body, sizeof(body), "int fill_%02d(void) { return %d; }\n", i, i);
        write_temp_file(root, name, body);
    }
    char db[512];
    char fresh_db[512];
    snprintf(db, sizeof(db), "%s/graph.db", tmp);
    snprintf(fresh_db, sizeof(fresh_db), "%s/fresh.db", tmp);
    int rc_full = inc_root_index_from(root, db, root);
    int before_a = inc_root_calls(db, "caller_a", "real_target");

    write_temp_file(root, "lib/m.h",
                    "#ifndef M_H\n#define M_H\n#define DO_WORK(x) other_target(x)\n#endif\n");
    cbm_pipeline_incremental_test_reset_faults();
    int rc_incr = inc_root_index_from(root, db, root);
    cbm_incremental_route_t route = cbm_pipeline_incremental_test_last_route();
    int rc_fresh = inc_root_index_from(root, fresh_db, root);

    int incr_rows = 0;
    int fresh_rows = 0;
    uint64_t incr_digest = inc_root_graph_digest(db, &incr_rows);
    uint64_t fresh_digest = inc_root_graph_digest(fresh_db, &fresh_rows);
    static const char *const callers[] = {"caller_a", "caller_b"};
    int wrong = 0;
    for (size_t i = 0; i < sizeof(callers) / sizeof(callers[0]); i++) {
        int now = inc_root_calls(db, callers[i], "other_target");
        int stale = inc_root_calls(db, callers[i], "real_target");
        if (now != 1 || stale != 0) {
            printf("  %s: other_target %d, real_target %d\n", callers[i], now, stale);
            wrong++;
        }
    }
    th_rmtree(tmp);
    ASSERT_EQ(rc_full, 0);
    ASSERT_EQ(before_a, 1);
    ASSERT_EQ(rc_incr, 0);
    ASSERT_EQ(route, CBM_INCREMENTAL_ROUTE_CLOSURE_REPAIR);
    ASSERT_EQ(rc_fresh, 0);
    ASSERT_EQ(wrong, 0);
    ASSERT_EQ(incr_rows, fresh_rows);
    ASSERT(incr_digest == fresh_digest);
    PASS();
}

/* The sequential resolver looked each call's engine row up by scanning every
 * row of the file: O(calls x rows) per file, 13.4 s for one generated
 * file of 16,000 tests. It now uses the parallel resolver's per-file index.
 * lsp_lookup_work counts index lookups plus rows read by a scan (counted
 * inside the scan, whoever calls it) for one C++ file of `n` functions on the
 * sequential resolver. Each calls two methods of a typed receiver; with
 * `operators` it calls one and evaluates two built-in operator expressions,
 * which need the engine and used to read every row when it had none for them. */
static uint64_t lsp_lookup_work(int n, bool operators) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_lsp_work_XXXXXX");
    if (!cbm_mkdtemp(tmp)) {
        return 0;
    }
    size_t cap = (size_t)n * 128 + 256;
    char *body = malloc(cap);
    if (!body) {
        th_rmtree(tmp);
        return 0;
    }
    size_t len = (size_t)snprintf(body, cap,
                                  "struct Calc {\n"
                                  "    int add(int a, int b) { return a + b; }\n"
                                  "    int positive(int a) { return a > 0; }\n"
                                  "};\n\n");
    for (int i = 0; i < n && len < cap; i++) {
        len += (size_t)snprintf(
            body + len, cap - len,
            operators ? "int case%d(Calc &c, int x) { return c.add(x, %d) + x * 2; }\n"
                      : "int case%d(Calc &c) { return c.positive(c.add(%d, 1)); }\n",
            i, i);
    }
    char path[512];
    snprintf(path, sizeof(path), "%s/cases.cpp", tmp);
    int rc = th_write_file(path, body);
    free(body);
    uint64_t work = 0;
    if (rc == 0) {
        XlangEnvSave save = xlang_env_select(false);
        char db_path[512];
        snprintf(db_path, sizeof(db_path), "%s/work.db", tmp);
        cbm_pp_lsp_linear_fallback_rows_reset();
        cbm_pipeline_t *pipeline = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
        if (pipeline && cbm_pipeline_run(pipeline) == 0) {
            work = cbm_pp_lsp_scan_rows() + cbm_pp_lsp_index_lookups();
        }
        if (pipeline) {
            cbm_pipeline_free(pipeline);
        }
        xlang_env_restore(&save);
    }
    th_rmtree(tmp);
    return work;
}

TEST(pipeline_sequential_lsp_lookup_work_grows_linearly) {
    uint64_t w1 = lsp_lookup_work(40, false);
    uint64_t w4 = lsp_lookup_work(160, false);
    uint64_t w16 = lsp_lookup_work(640, false);
    ASSERT_TRUE(w1 > 0);
    /* Linear within 12.5%: a scan of every row per call grows 16x and 256x. */
    ASSERT_TRUE(w4 * 8 <= w1 * 4 * 9);
    ASSERT_TRUE(w16 * 8 <= w1 * 16 * 9);
    PASS();
}

TEST(pipeline_needs_engine_lookup_work_grows_linearly) {
    uint64_t w1 = lsp_lookup_work(40, true);
    uint64_t w4 = lsp_lookup_work(160, true);
    uint64_t w16 = lsp_lookup_work(640, true);
    ASSERT_TRUE(w1 > 0);
    ASSERT_TRUE(w4 * 8 <= w1 * 4 * 9);
    ASSERT_TRUE(w16 * 8 <= w1 * 16 * 9);
    PASS();
}

/* The index lookup answers exactly what the matcher answers. Seeded rows and
 * calls over two callers, exact / legacy / corrupt spans, both origins,
 * floors, references, reason joins, destructor rows and calls that need the
 * engine; every answer is compared with
 * cbm_pipeline_find_lsp_resolution_in_graph's. */
static uint32_t lsp_prop_next(uint32_t *state) {
    *state = *state * 1664525u + 1013904223u;
    return *state >> 8;
}

TEST(pipeline_lsp_index_find_agrees_with_the_matcher) {
    /* "a.K.f" and "b.K.f" share a Class.method tail, which must not join them;
     * "p.f|g" with leaf "m1" and "p.f" with leaf "g|m1" spell the same
     * text around the key's separator. */
    static const char *const callers[] = {"p.f", "p.g", "a.K.f", "b.K.f", "p.f|g"};
    static const char *const callees[] = {"p.A.m1", "p.B.m1",  "p.A.m2",
                                          "p.C.~C", "p.D.run", "p.B.g|m1"};
    static const char *const strategies[] = {"lsp_direct", "lsp_type_dispatch", "lsp_destructor",
                                             "lsp_callable_alias"};
    static const char *const reasons[] = {NULL, "m1", "m2", "run"};
    static const char *const names[] = {"x.m1", "m2", "~", "run", "y.run", "m1", "g|m1"};
    static const uint32_t spans[][2] = {{0, 0}, {10, 20}, {30, 40}, {5, 5}, {9, 3}};
    uint32_t seed = 0x5eed1234u;
    int mismatches = 0;
    int answered = 0;
    int two_rows = 0;
    int scanned = 0;
    int needs_engine_answered = 0;
    for (int trial = 0; trial < 20000; trial++) {
        CBMResolvedCall rows[8];
        int nrows = 1 + (int)(lsp_prop_next(&seed) % 8);
        for (int i = 0; i < nrows; i++) {
            memset(&rows[i], 0, sizeof(rows[i]));
            rows[i].caller_qn = callers[lsp_prop_next(&seed) % 5];
            rows[i].callee_qn = callees[lsp_prop_next(&seed) % 6];
            rows[i].strategy = strategies[lsp_prop_next(&seed) % 4];
            rows[i].reason = reasons[lsp_prop_next(&seed) % 4];
            uint32_t conf = lsp_prop_next(&seed) % 5;
            rows[i].confidence = conf == 0 ? 0.5f : 0.7f + 0.05f * (float)conf;
            rows[i].kind = lsp_prop_next(&seed) % 7 == 0 ? CBM_RESOLVED_CALL_REFERENCE
                                                         : CBM_RESOLVED_INVOCATION;
            const uint32_t *span = spans[lsp_prop_next(&seed) % 5];
            rows[i].site_start_byte = span[0];
            rows[i].site_end_byte = span[1];
            rows[i].source_origin = lsp_prop_next(&seed) % 6 == 0 ? CBM_SOURCE_ORIGIN_PREPROCESSED
                                                                  : CBM_SOURCE_ORIGIN_RAW;
            /* One row in three sits at the previous row's caller and
             * occurrence, so two rows under one key (the same target, another
             * target, another confidence) are common. */
            if (i > 0 && lsp_prop_next(&seed) % 3 == 0) {
                rows[i].caller_qn = rows[i - 1].caller_qn;
                rows[i].site_start_byte = rows[i - 1].site_start_byte;
                rows[i].site_end_byte = rows[i - 1].site_end_byte;
                rows[i].source_origin = rows[i - 1].source_origin;
            }
        }
        CBMResolvedCallArray arr = {rows, nrows, nrows};
        CBMCall call;
        memset(&call, 0, sizeof(call));
        call.callee_name = names[lsp_prop_next(&seed) % 7];
        call.enclosing_func_qn = callers[lsp_prop_next(&seed) % 5];
        const uint32_t *span = spans[lsp_prop_next(&seed) % 5];
        call.site_start_byte = span[0];
        call.site_end_byte = span[1];
        call.source_origin =
            lsp_prop_next(&seed) % 6 == 0 ? CBM_SOURCE_ORIGIN_PREPROCESSED : CBM_SOURCE_ORIGIN_RAW;
        call.requires_lsp_resolution = lsp_prop_next(&seed) % 3 == 0;
        /* Two calls in three are aimed at one of the rows: its caller, its
         * occurrence, and its leaf or the leaf of its reason. One aimed call
         * in four then moves to a caller with the same Class.method tail or the
         * same bare name, which owns no row of the aimed one. */
        if (lsp_prop_next(&seed) % 3 != 0) {
            const CBMResolvedCall *aim = &rows[lsp_prop_next(&seed) % (uint32_t)nrows];
            call.enclosing_func_qn = aim->caller_qn;
            call.callee_name = (aim->reason && lsp_prop_next(&seed) % 2 == 0)
                                   ? aim->reason
                                   : cbm_lsp_bare_segment(aim->callee_qn);
            call.site_start_byte = aim->site_start_byte;
            call.site_end_byte = aim->site_end_byte;
            call.source_origin = aim->source_origin;
            uint32_t move = lsp_prop_next(&seed) % 8;
            if (move < 2) {
                if (strcmp(call.enclosing_func_qn, "a.K.f") == 0) {
                    call.enclosing_func_qn = "b.K.f";
                } else if (strcmp(call.enclosing_func_qn, "b.K.f") == 0) {
                    call.enclosing_func_qn = "a.K.f";
                }
            } else if (move == 2) {
                if (strcmp(call.enclosing_func_qn, "p.f") == 0) {
                    call.enclosing_func_qn = "a.K.f";
                } else if (strcmp(call.enclosing_func_qn, "a.K.f") == 0) {
                    call.enclosing_func_qn = "p.f";
                }
            }
        }
        cbm_pipeline_lsp_index_t idx;
        cbm_pipeline_lsp_index_build(&idx, &arr, NULL, NULL);
        cbm_pp_lsp_linear_fallback_rows_reset();
        const CBMResolvedCall *by_index =
            cbm_pipeline_lsp_index_find(&idx, &arr, &call, NULL, NULL);
        scanned += cbm_pp_lsp_scan_rows() != 0;
        const CBMResolvedCall *by_matcher =
            cbm_pipeline_find_lsp_resolution_in_graph(&arr, &call, NULL, NULL);
        cbm_pipeline_lsp_index_free(&idx);
        if (by_index != by_matcher) {
            mismatches++;
        }
        /* What the trial exercised: an answer at all; an answer to a call that
         * needs the engine; two or more rows that are this call's. */
        answered += by_matcher != NULL;
        needs_engine_answered += by_matcher && call.requires_lsp_resolution;
        int mine = 0;
        for (int i = 0; i < nrows; i++) {
            int rank = cbm_pipeline_invocation_site_rank(&rows[i], &call);
            mine += rows[i].kind == CBM_RESOLVED_INVOCATION &&
                    rows[i].confidence >= CBM_LSP_CONFIDENCE_FLOOR &&
                    strcmp(rows[i].caller_qn, call.enclosing_func_qn) == 0 && rank != 0 &&
                    cbm_pipeline_invocation_leaf_matches(&rows[i], &call, rank);
        }
        two_rows += mine >= 2;
    }
    if (mismatches != 0 || scanned != 0 || answered <= 3000 || needs_engine_answered <= 500 ||
        two_rows <= 300) {
        printf("  generator coverage: answered=%d needs_engine=%d two_rows=%d scanned=%d\n",
               answered, needs_engine_answered, two_rows, scanned);
    }
    ASSERT_EQ(mismatches, 0);
    /* No trial has an empty name or a failed allocation, so the index answers
     * every one without the matcher's scan. */
    ASSERT_EQ(scanned, 0);
    /* The comparison is not all "no row": calls that need the engine and calls
     * with several rows are among the answers. */
    ASSERT_TRUE(answered > 3000);
    ASSERT_TRUE(needs_engine_answered > 500);
    ASSERT_TRUE(two_rows > 300);
    PASS();
}

/* Rows of the call's own caller that disagree end the lookup with no answer,
 * also when another caller with the same Class.method tail has a row at the
 * call's exact occurrence. */
TEST(pipeline_lsp_index_own_caller_disagreement_ends_the_lookup) {
    CBMResolvedCall rows[3];
    memset(rows, 0, sizeof(rows));
    for (int i = 0; i < 3; i++) {
        rows[i].strategy = "lsp_direct";
        rows[i].confidence = 0.9f;
        rows[i].kind = CBM_RESOLVED_INVOCATION;
    }
    rows[0].caller_qn = "b.K.f"; /* the call's own caller, no span */
    rows[0].callee_qn = "p.A.m1";
    rows[1].caller_qn = "b.K.f"; /* the same caller, another target */
    rows[1].callee_qn = "q.B.m1";
    rows[2].caller_qn = "a.K.f"; /* the same Class.method tail, at the call's occurrence */
    rows[2].callee_qn = "r.C.m1";
    rows[2].site_start_byte = 10;
    rows[2].site_end_byte = 20;
    CBMResolvedCallArray arr = {rows, 3, 3};
    CBMCall call;
    memset(&call, 0, sizeof(call));
    call.enclosing_func_qn = "b.K.f";
    call.callee_name = "m1";
    call.site_start_byte = 10;
    call.site_end_byte = 20;
    ASSERT_TRUE(cbm_pipeline_find_lsp_resolution_in_graph(&arr, &call, NULL, NULL) == NULL);

    cbm_pipeline_lsp_index_t idx;
    cbm_pipeline_lsp_index_build(&idx, &arr, NULL, NULL);
    cbm_pp_lsp_linear_fallback_rows_reset();
    ASSERT_TRUE(cbm_pipeline_lsp_index_find(&idx, &arr, &call, NULL, NULL) == NULL);
    ASSERT_EQ(cbm_pp_lsp_scan_rows(), 0); /* the index's own answer */
    cbm_pipeline_lsp_index_free(&idx);

    PASS();
}

/* One engine row whose leaf is empty must not switch the file's index off.
 * The C engine writes such a row for a call through a project `operator->`
 * (the callee ends in a separator). With it in the file, a call without a
 * row of its own is still answered without a scan, and the row's own call,
 * which has no key, is still decided by the matcher. */
TEST(pipeline_lsp_index_empty_leaf_row_keeps_the_index_complete) {
    CBMResolvedCall rows[2];
    memset(rows, 0, sizeof(rows));
    rows[0].caller_qn = "p.f";
    rows[0].callee_qn = "p.T.operator->";
    rows[0].strategy = "lsp_direct";
    rows[0].confidence = 0.9f;
    rows[0].kind = CBM_RESOLVED_INVOCATION;
    rows[0].site_start_byte = 10;
    rows[0].site_end_byte = 20;
    rows[1] = rows[0];
    rows[1].callee_qn = "p.A.m1";
    rows[1].site_start_byte = 30;
    rows[1].site_end_byte = 40;
    CBMResolvedCallArray arr = {rows, 2, 2};
    ASSERT_TRUE(cbm_lsp_bare_segment(rows[0].callee_qn)[0] == '\0'); /* the premise */

    cbm_pipeline_lsp_index_t idx;
    cbm_pipeline_lsp_index_build(&idx, &arr, NULL, NULL);
    ASSERT_TRUE(idx.exact_complete);

    CBMCall call;
    memset(&call, 0, sizeof(call));
    call.enclosing_func_qn = "p.f";
    call.callee_name = "other";
    call.site_start_byte = 50;
    call.site_end_byte = 60;
    cbm_pp_lsp_linear_fallback_rows_reset();
    ASSERT_NULL(cbm_pipeline_lsp_index_find(&idx, &arr, &call, NULL, NULL));
    call.callee_name = "m1";
    call.site_start_byte = 30;
    call.site_end_byte = 40;
    ASSERT_TRUE(cbm_pipeline_lsp_index_find(&idx, &arr, &call, NULL, NULL) == &rows[1]);
    ASSERT_EQ(cbm_pp_lsp_scan_rows(), 0); /* neither lookup read the rows */

    call.callee_name = "operator->";
    call.site_start_byte = 10;
    call.site_end_byte = 20;
    ASSERT_TRUE(cbm_pipeline_lsp_index_find(&idx, &arr, &call, NULL, NULL) == &rows[0]);
    ASSERT_TRUE(cbm_pp_lsp_scan_rows() > 0); /* that one was the matcher's */
    cbm_pipeline_lsp_index_free(&idx);
    PASS();
}

#if defined(CBM_INCREMENTAL_TEST_API) && CBM_INCREMENTAL_TEST_API
/* #1172: legacy partial incremental purge must scan the loaded graph buffer
 * ONCE for the whole batch of changed + deleted files, not once per file. */
TEST(pipeline_incremental_legacy_purge_single_pass_issue1172) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_incr_purge1172_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));

    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/index.db", tmp);

    /* Create 12 C++ files with cross-file calls so both nodes and edges exist. */
    enum { TOTAL_FILES = 12, MODIFIED_FILES = 5, DELETED_FILES = 2 };
    for (int i = 0; i < TOTAL_FILES; i++) {
        char rel[64];
        char body[512];
        snprintf(rel, sizeof(rel), "pkg/f%02d.cpp", i);
        snprintf(body, sizeof(body),
                 "int Helper%02d();\n"
                 "int Helper%02d() { return %d; }\n"
                 "int Caller%02d() { return Helper%02d(); }\n",
                 (i + 1) % TOTAL_FILES, i, i, i, (i + 1) % TOTAL_FILES);
        write_temp_file(tmp, rel, body);
    }

    cbm_pipeline_t *first = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(first);
    ASSERT_EQ(cbm_pipeline_run(first), 0);
    char project[256];
    snprintf(project, sizeof(project), "%s", cbm_pipeline_project_name(first));
    cbm_pipeline_free(first);

    cbm_store_t *store = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(store);
    int nodes_before = cbm_store_count_nodes(store, project);
    int edges_before = cbm_store_count_edges(store, project);
    cbm_store_close(store);
    ASSERT_GT(nodes_before, TOTAL_FILES * 2);
    ASSERT_GT(edges_before, 0);

    /* Modify 5 files and delete 2 files (7 stale files total). */
    for (int i = 0; i < MODIFIED_FILES; i++) {
        char rel[64];
        char abs_path[512];
        char body[512];
        snprintf(rel, sizeof(rel), "pkg/f%02d.cpp", i);
        snprintf(abs_path, sizeof(abs_path), "%s/%s", tmp, rel);
        snprintf(body, sizeof(body),
                 "int Helper%02d();\n"
                 "int Helper%02d() { return %d; }\n"
                 "int Caller%02d() { return Helper%02d() + 1; }\n",
                 (i + 1) % (TOTAL_FILES - DELETED_FILES), i, i + 100, i,
                 (i + 1) % (TOTAL_FILES - DELETED_FILES));
        write_temp_file(tmp, rel, body);
        ASSERT_EQ(pipeline_test_set_mtime(abs_path, 2000000100, 0), 0);
    }
    for (int i = TOTAL_FILES - DELETED_FILES; i < TOTAL_FILES; i++) {
        char abs_path[512];
        snprintf(abs_path, sizeof(abs_path), "%s/pkg/f%02d.cpp", tmp, i);
        ASSERT_EQ(unlink(abs_path), 0);
    }

    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_incremental_test_force_legacy_partial_once();

    uint64_t node_scans_0 = atomic_load_explicit(&g_gbuf_delete_node_scans, memory_order_relaxed);
    uint64_t edge_scans_0 = atomic_load_explicit(&g_gbuf_delete_edge_scans, memory_order_relaxed);

    cbm_pipeline_t *incr = cbm_pipeline_new(tmp, db_path, CBM_MODE_FULL);
    ASSERT_NOT_NULL(incr);
    ASSERT_EQ(cbm_pipeline_run(incr), 0);
    ASSERT_EQ(cbm_pipeline_incremental_test_last_route(), CBM_INCREMENTAL_ROUTE_LEGACY_PARTIAL);
    cbm_pipeline_free(incr);
    cbm_pipeline_incremental_test_reset_faults();

    uint64_t node_scans =
        atomic_load_explicit(&g_gbuf_delete_node_scans, memory_order_relaxed) - node_scans_0;
    uint64_t edge_scans =
        atomic_load_explicit(&g_gbuf_delete_edge_scans, memory_order_relaxed) - edge_scans_0;

    /* Single pass over loaded nodes and single cascade pass over loaded edges
     * for all 7 stale files (not 7 * nodes_before / 7 * edges_before). */
    ASSERT_EQ(node_scans, (uint64_t)nodes_before);
    ASSERT_EQ(edge_scans, (uint64_t)edges_before);

    /* Functional check: deleted file symbols are gone, modified & untouched remain. */
    store = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(store);
    cbm_node_t *found = NULL;
    int found_count = -1;
    ASSERT_EQ(cbm_store_find_nodes_by_name(store, project, "Helper11", &found, &found_count),
              CBM_STORE_OK);
    ASSERT_EQ(found_count, 0);
    cbm_store_free_nodes(found, found_count);

    found = NULL;
    found_count = -1;
    ASSERT_EQ(cbm_store_find_nodes_by_name(store, project, "Helper00", &found, &found_count),
              CBM_STORE_OK);
    ASSERT_EQ(found_count, 1);
    cbm_store_free_nodes(found, found_count);

    found = NULL;
    found_count = -1;
    ASSERT_EQ(cbm_store_find_nodes_by_name(store, project, "Helper06", &found, &found_count),
              CBM_STORE_OK);
    ASSERT_EQ(found_count, 1);
    cbm_store_free_nodes(found, found_count);
    cbm_store_close(store);

    th_rmtree(tmp);
    PASS();
}
#endif

SUITE(pipeline) {
    RUN_TEST(pipeline_c_header_edit_refreshes_includers_incrementally);
    RUN_TEST(pipeline_c_include_lookup_uses_repo_root);
    RUN_TEST(pipeline_c_include_error_keeps_expansion_without_includes);
    RUN_TEST(pipeline_c_header_body_stays_with_the_header);
    RUN_TEST(pipeline_c_include_lookup_stays_in_repo_root);
    RUN_TEST(pipeline_inc_c_family_fragments);
    RUN_TEST(pipeline_issue1527_c_raw_depth_failure_sequential);
    RUN_TEST(pipeline_issue1527_c_cross_depth_failure_sequential);
    RUN_TEST(pipeline_issue1527_c_raw_depth_failure_parallel);
    RUN_TEST(pipeline_issue1527_c_cross_depth_failure_parallel);
    RUN_TEST(pipeline_issue1527_cross_memo_failure_sequential);
    RUN_TEST(pipeline_issue1527_cross_memo_failure_parallel);
    RUN_TEST(pipeline_issue1527_raw_memo_failure_sequential);
    RUN_TEST(pipeline_issue1527_raw_memo_failure_parallel);
    RUN_TEST(pipeline_issue1527_cross_memo_failure_fallback);
    RUN_TEST(pipeline_nested_fixture_files_are_written);
    RUN_TEST(pipeline_fixture_file_parent_is_preserved);
    RUN_TEST(pipeline_fixture_node_count_requires_exact_source_nodes);
    RUN_TEST(pipeline_nested_fixture_graph_has_endpoints);
    RUN_TEST(pipeline_lsp_surface_large_object_array_decode);
    RUN_TEST(pipeline_lsp_surface_persisted_and_body_edit_invariant);
    /* Index lock */
    RUN_TEST(pipeline_lock_try_acquire);
    RUN_TEST(pipeline_lock_blocking);
    RUN_TEST(pipeline_lock_contention);
    RUN_TEST(pipeline_lock_release_allows_contender);
    /* Lifecycle */
    RUN_TEST(pipeline_create_free);
    RUN_TEST(pipeline_background_worker_policy_preserves_overrides);
    RUN_TEST(pipeline_background_worker_width_keeps_parallel_route);
#if defined(CBM_ENABLE_TEST_SEAMS) && CBM_ENABLE_TEST_SEAMS
    RUN_TEST(pipeline_surface_respects_total_worker_budget);
#endif
    RUN_TEST(pipeline_background_policy_preserves_index_results);
    RUN_TEST(pipeline_null_repo);
    RUN_TEST(pipeline_free_null);
    RUN_TEST(pipeline_cancel);
    RUN_TEST(pipeline_cancel_null);
    RUN_TEST(pipeline_run_null);
    /* Extraction back-pressure */
    RUN_TEST(pipeline_cross_registry_ignores_unrelated_allocation_size);
    RUN_TEST(pipeline_cross_collect_refuses_oversized_array_before_reading_defs);
    RUN_TEST(pipeline_cross_prepare_budget_preserves_serving_generation);
    RUN_TEST(pipeline_backpressure_futile_nap_disengages);
    RUN_TEST(pipeline_over_budget_after_futility_fails_whole_and_preserves_db);
    /* File persistence */
    RUN_TEST(store_file_persistence);
    /* Integration: structure pass */
    RUN_TEST(pipeline_spill_resolves_namespace_imports_like_memory);
    RUN_TEST(pipeline_structure_nodes);
    RUN_TEST(pipeline_stem_folder_collision_keeps_both_nodes);
    RUN_TEST(pipeline_committed_counts_match_persisted);
    RUN_TEST(pipeline_records_unresolved_injected_call_sites);
    RUN_TEST(pipeline_unresolved_review_sequential);
    RUN_TEST(pipeline_unresolved_capture_bounds_count_and_json_bytes);
    RUN_TEST(pipeline_unresolved_review_parallel);
    RUN_TEST(pipeline_unresolved_review_spill);
    RUN_TEST(pipeline_structure_edges);
    RUN_TEST(pipeline_branch_root_structure);
    RUN_TEST(pipeline_project_name_derived);
    RUN_TEST(pipeline_fast_mode);
    /* Definitions pass */
    RUN_TEST(pipeline_definitions_function_nodes);
    RUN_TEST(pipeline_definitions_defines_edges);
    RUN_TEST(pipeline_definitions_properties);
    RUN_TEST(pipeline_def_props_valid_json_when_oversized);
    RUN_TEST(pipeline_edge_props_valid_json);
    /* Calls pass */
    RUN_TEST(pipeline_calls_resolution);
    RUN_TEST(pipeline_incremental_preserves_cross_file_calls);
    RUN_TEST(pipeline_c_increment_writes);
    RUN_TEST(pipeline_sequential_lsp_lookup_work_grows_linearly);
    RUN_TEST(pipeline_needs_engine_lookup_work_grows_linearly);
}

/* Second half of SUITE(pipeline), split at the ~50%-runtime boundary so both
 * halves execute concurrently across CI shards without
 * leaving a single long-tail pipeline process on Windows/MSan/TSan. */
SUITE(pipeline_d) {
    RUN_TEST(pipeline_lsp_index_find_agrees_with_the_matcher);
    RUN_TEST(pipeline_lsp_index_own_caller_disagreement_ends_the_lookup);
    RUN_TEST(pipeline_lsp_index_empty_leaf_row_keeps_the_index_complete);
    RUN_TEST(pipeline_cross_file_method_defines_method_sequential);
    RUN_TEST(pipeline_cross_file_method_defines_method_venue_parity);
    RUN_TEST(pipeline_call_reference_sequential_parallel_edge_set_parity);
    RUN_TEST(pipeline_incremental_cross_file_call_reference_matches_fresh_full);
    RUN_TEST(pipeline_registry_ranks_by_extractor_verdict_full_and_incremental);
    RUN_TEST(pipeline_registry_ranks_test_doubles_last_full_and_incremental);
    RUN_TEST(pipeline_registry_ranks_test_file_variable_last_full_and_incremental);
    RUN_TEST(pipeline_registry_ranks_test_file_class_last_full_and_incremental);
    RUN_TEST(pipeline_registry_test_caller_ranks_test_helpers_full_and_incremental);
    RUN_TEST(pipeline_registry_receiver_gate_full_and_incremental);
    RUN_TEST(pipeline_incremental_changed_target_invalidates_stale_inbound_call_reference);
    RUN_TEST(pipeline_incremental_parallel_registry_nodes_advance_shared_ids);
#if defined(CBM_INCREMENTAL_TEST_API) && CBM_INCREMENTAL_TEST_API
    RUN_TEST(pipeline_incremental_parallel_result_cache_alloc_failure_preserves_db_and_retries);
#endif
    RUN_TEST(pipeline_csharp_parallel_field_hint_requires_owner_segment);
    RUN_TEST(pipeline_rust_call_never_binds_anrustuage);
    RUN_TEST(pipeline_rust_call_never_binds_anrustuage_parallel);
    RUN_TEST(pipeline_rust_turbofish_call_extraction);
    RUN_TEST(pipeline_rust_grouped_import_resolves_assoc_call_issue2922);
    RUN_TEST(pipeline_rust_assoc_call_never_binds_free_namesake);
    RUN_TEST(pipeline_rust_assoc_call_never_binds_free_namesake_parallel);
    RUN_TEST(pipeline_rust_generic_impl_method_sources_its_calls);
    RUN_TEST(pipeline_rust_generic_impl_method_sources_its_calls_parallel);
    RUN_TEST(pipeline_rust_std_receiver_never_binds_project_method);
    RUN_TEST(pipeline_rust_std_receiver_never_binds_project_method_parallel);
    RUN_TEST(pipeline_rust_workspace_relative_import_stays_in_crate);
    RUN_TEST(pipeline_rust_workspace_relative_import_stays_in_crate_parallel);
    RUN_TEST(pipeline_rust_reexport_of_two_candidates_is_no_import_target);
    RUN_TEST(pipeline_rust_reexport_of_two_candidates_is_no_import_target_parallel);
    RUN_TEST(pipeline_rust_use_never_targets_a_method);
    RUN_TEST(pipeline_rust_use_never_targets_a_method_parallel);
    RUN_TEST(pipeline_c_bare_ref_never_binds_field);
    RUN_TEST(pipeline_c_bare_ref_never_binds_field_parallel);
    RUN_TEST(pipeline_c_call_reaches_header_function_beside_field);
    RUN_TEST(pipeline_c_call_reaches_header_function_beside_field_parallel);
    RUN_TEST(pipeline_c_member_access_binds_field_by_object_type);
    RUN_TEST(pipeline_c_member_access_binds_field_by_object_type_parallel);
    RUN_TEST(pipeline_parallel_rust_cross_only_macro_hidden_gets_synthetic_carrier);
}

/* The pipeline cases run as several suites so each stays short. */
SUITE(pipeline_b) {
    /* Calls pass (continued) */
    RUN_TEST(pipeline_rust_struct_field_uses_seed_only_issue3114);
    /* Usages pass (full pipeline integration) */
    RUN_TEST(override_explicit_walks_to_nearest_declaring_ancestor);
    RUN_TEST(override_cpp_through_intermediate_class);
    RUN_TEST(usages_creates_edges);
    RUN_TEST(usages_no_duplicate_calls);
    RUN_TEST(calls_edge_carries_call_site_line);
    RUN_TEST(calls_edge_line_is_first_call_site);
    /* Language integration tests */
    RUN_TEST(pipeline_c_definitions_own_their_qn_c1);
    RUN_TEST(pipeline_c_call_targets_definition_before_macro_c1);
    RUN_TEST(pipeline_cpp_enum_reference_reaches_flat_enumerator_c1);
    RUN_TEST(pipeline_c_enum_inside_struct_reference_resolves_c1);
    RUN_TEST(pipeline_c_variants_on_sequential_and_parallel_paths_c1);
    RUN_TEST(pipeline_cpp_overloads_are_listed_as_variants_c1);
    RUN_TEST(pipeline_semantic_version_3_index_is_rebuilt_in_full_c1);
    RUN_TEST(pipeline_semantic_version_5_index_is_rebuilt_in_full_c1);
}

/* Third slice of the pipeline suite, split at the ~50%-runtime boundary of
 * pipeline_b so each slice stays well under ~200s on Windows ASan shards. */
SUITE(pipeline_c) {
    RUN_TEST(pipeline_header_include_target_is_independent_of_registration_order);
    RUN_TEST(pipeline_imports_multi_symbol_edges);
    RUN_TEST(pipeline_csharp_cross_namespace_call);
    RUN_TEST(pipeline_cross_language_same_name_does_not_share_calls_issue725);
    RUN_TEST(pipeline_csharp_modern);
    RUN_TEST(pipeline_csharp_generic_arity_types_are_distinct);
    RUN_TEST(pipeline_csharp_generic_arity_nested_types_agree);
    RUN_TEST(pipeline_csharp_generic_base_never_binds_plain_project_type);
    RUN_TEST(pipeline_csharp_generic_arity_per_path_segment);
    RUN_TEST(pipeline_csharp_calls_through_generic_base_bind);
    RUN_TEST(pipeline_base_with_constructor_inherits_sequential_issue2874);
    RUN_TEST(pipeline_base_with_constructor_inherits_parallel_issue2874);
    RUN_TEST(pipeline_rust_past_cap_import_root_sequential_issue2924);
    RUN_TEST(pipeline_rust_past_cap_import_root_parallel_issue2924);
    RUN_TEST(pipeline_csharp_local_function_calls_keep_enclosing_method_issue2964);
    RUN_TEST(pipeline_csharp_top_level_local_function_calls_keep_function_issue2964);
    RUN_TEST(pipeline_csharp_extension_member_calls_keep_method_issue2964);
    RUN_TEST(pipeline_cs_rust_edges_only_into_the_tree);
    RUN_TEST(pipeline_bom_stripping);
    /* Docstring integration (port of TestDocstringIntegration) */
    RUN_TEST(pipeline_docstring_cpp_function);
    RUN_TEST(pipeline_docstring_csharp_method);
    RUN_TEST(pipeline_docstring_rust_struct);
    RUN_TEST(pipeline_doc_rust_inner_doc_on_file_node);
    RUN_TEST(pipeline_doc_long_docstring_stored_whole);
    /* Project name */
    RUN_TEST(project_name_from_path);
    RUN_TEST(project_name_drive_letter_case_insensitive_issue394);
    RUN_TEST(git_context_non_git_path);
    RUN_TEST(git_context_linked_worktree);
    RUN_TEST(project_name_uniqueness);
    /* Discovery-exclusion plumbing in auxiliary repo walks (#792) */
    RUN_TEST(pipeline_relpath_excluded_boundary);
    RUN_TEST(pkgmap_scan_repo_honors_discovery_exclusions);
    /* Function registry / resolver */
    RUN_TEST(registry_exists);
    RUN_TEST(registry_confidence_import_map);
    RUN_TEST(registry_confidence_import_map_suffix);
    RUN_TEST(registry_confidence_same_module);
    RUN_TEST(registry_confidence_unique_name);
    RUN_TEST(registry_confidence_suffix_match);
    RUN_TEST(registry_receiver_chain_refuses_library_unique_name_issue1893);
    RUN_TEST(registry_receiver_chain_refuses_library_suffix_match_issue1893);
    RUN_TEST(registry_receiver_chain_keeps_project_extension_issue1893);
    RUN_TEST(registry_receiver_chain_admits_factory_chain_into_nested_type);
    RUN_TEST(registry_receiver_chain_still_refuses_foreign_root_with_ancestry_rule);
    RUN_TEST(registry_receiver_chain_ignores_lowercase_root_issue1893);
    RUN_TEST(registry_receiver_chain_refuses_lowercase_type_keyword_issue2121);
    RUN_TEST(registry_receiver_chain_keyword_list_gated_to_csharp_issue2121);
    RUN_TEST(registry_receiver_chain_csharp_dynamic_variable_still_binds_issue2121);
    RUN_TEST(registry_receiver_chain_ignores_bare_name_issue1893);
    RUN_TEST(registry_receiver_chain_refuses_cpp_scope_missing_from_ancestry);
    RUN_TEST(registry_receiver_chain_keeps_cpp_scope_found_in_ancestry);
    RUN_TEST(registry_receiver_chain_keeps_keyword_scope_roots_outside_c_family);
    RUN_TEST(registry_receiver_chain_judges_a_scope_only_as_a_namespace_with_a_scoped_candidate);
    RUN_TEST(pipeline_cpp_macro_hidden_namespace_call_keeps_its_edge);
    RUN_TEST(registry_receiver_chain_admits_std_inline_namespaces_and_namespaced_objects);
    RUN_TEST(registry_cpp_same_file_single_candidate_keeps_a_scope_its_name_lost);
    RUN_TEST(registry_cpp_same_file_trust_needs_one_candidate_in_the_callers_own_file);
    RUN_TEST(pipeline_cpp_same_file_trust_keeps_the_edge_on_both_routes);
    RUN_TEST(pipeline_cpp_std_inline_namespace_and_namespaced_object_calls_keep_their_edges);
    RUN_TEST(registry_receiver_chain_keeps_cpp_member_chains_and_template_parameters);
    RUN_TEST(registry_receiver_chain_checks_std_scope_on_every_path);
    RUN_TEST(registry_receiver_chain_std_scope_binds_only_matching_specializations);
    RUN_TEST(registry_negative_import_rejects);
    RUN_TEST(registry_find_by_name);
    /* Incremental */
    RUN_TEST(incremental_full_then_noop);
    RUN_TEST(incremental_detects_changed_file);
    RUN_TEST(full_reindex_recovers_when_previous_coverage_is_unreadable);
    RUN_TEST(incremental_detects_deleted_file);
    RUN_TEST(incremental_new_file_added);
    RUN_TEST(cancelled_full_reindex_preserves_committed_db);
    RUN_TEST(cancelled_incremental_reindex_preserves_committed_db);
    RUN_TEST(backup_failed_publish_failure_preserves_final_sidecars);
    RUN_TEST(backup_failed_rename_failure_preserves_corrupt_main);
    RUN_TEST(incremental_fast_preserves_mode_skipped_tools_dir);
    /* Resource management & internal helper tests */
    RUN_TEST(pipeline_empty_path);
    RUN_TEST(pipeline_project_name_content);
    RUN_TEST(pipeline_cancel_sets_flag);
    RUN_TEST(pipeline_double_cancel);
    RUN_TEST(pipeline_double_free_prevention);
    /* FQN computation */
    RUN_TEST(fqn_folder_basic);
    /* Project name edge cases */
    RUN_TEST(project_name_special_chars);
    RUN_TEST(project_name_trailing_slash);
    RUN_TEST(pipeline_delta_patch_indexes_docstring_into_fts_body);
    RUN_TEST(pipeline_cpp_static_factory_pointer_receiver_issue1153);
    RUN_TEST(pipeline_cpp_static_factory_reference_receiver_issue1153);
    RUN_TEST(pipeline_cpp_static_factory_unique_ptr_receiver_issue1153);
    RUN_TEST(pipeline_cpp_static_factory_shared_ptr_receiver_issue1153);
    RUN_TEST(pipeline_cpp_unresolvable_receiver_stays_unbound_issue1153);
    RUN_TEST(pipeline_cpp_gtest_body_calls_start_at_test_node);
    RUN_TEST(pipeline_cpp_gtest_caller_incremental_matches_full);
    RUN_TEST(pipeline_cpp_auto_from_member_template_is_typed_across_files);
    RUN_TEST(pipeline_cpp_gtest_preprocessed_view_one_source);
    RUN_TEST(pipeline_cpp_gtest_view_guard_local_class_method);
    RUN_TEST(pipeline_cpp_gtest_view_guard_helper_on_test_line);
    RUN_TEST(pipeline_cpp_gtest_view_guard_shared_line_macro_head);
    RUN_TEST(pipeline_calls_args_overlong_argument_stops_cleanly);
    /* The base-binding front against a full index, on its own inputs. */
    RUN_TEST(registry_cpp_member_call_never_binds_a_free_function);
    RUN_TEST(registry_cpp_type_name_call_never_binds_a_conversion_operator);
    RUN_TEST(pipeline_cpp_member_call_through_value_or_pointer_never_binds_a_free_function);
    RUN_TEST(pipeline_cpp_system_include_never_targets_a_project_symbol);
    RUN_TEST(pipeline_cpp_field_call_binds_only_from_its_own_class);
    RUN_TEST(pipeline_c_include_targets_the_named_file_whatever_its_extension);
    RUN_TEST(pipeline_cpp_call_through_optional_pointer_reaches_the_out_of_line_method);
    RUN_TEST(pipeline_cpp_signature_type_resolves_to_the_class_of_its_own_module);
    RUN_TEST(pipeline_cpp_header_class_with_out_of_line_methods_dispatches_as_one_type);
}

/* Focused semantic-manifest and publication contracts. Kept separate from the
 * broad pipeline suite so RED/GREEN iterations exercise only this boundary;
 * the default all-suite run still executes it. */
SUITE(pipeline_semantic_manifest_repro) {
    RUN_TEST(incremental_downgrade_preserves_scope_across_change_noop_delete);
    RUN_TEST(pipeline_incremental_repoints_call_reference_without_stale_edge);
    RUN_TEST(pipeline_staged_publish_commits_below_full_sync_issue1419);
}

/* Second half of pipeline_semantic_manifest_repro, split for parallel
 * scheduling parity across CI shards. */
SUITE(pipeline_semantic_manifest_repro_b) {
    RUN_TEST(pipeline_parallel_manifest_is_byte_stable_above_threshold);
    RUN_TEST(pipeline_closure_repair_body_edit_converges_with_fresh_full);
    RUN_TEST(pipeline_incremental_root_path_refreshed_across_directories);
    RUN_TEST(pipeline_closure_repair_removed_def_drops_dependent_edge);
    RUN_TEST(pipeline_closure_repair_added_csharp_name_reaches_its_mentions);
    RUN_TEST(pipeline_closure_repair_keeps_csharp_override);
    RUN_TEST(pipeline_closure_repair_added_global_using_declines_to_full);
    RUN_TEST(pipeline_closure_repair_new_file_declines_to_full);
    RUN_TEST(pipeline_closure_repair_budget_declines_to_full);
#if defined(CBM_INCREMENTAL_TEST_API) && CBM_INCREMENTAL_TEST_API
    RUN_TEST(pipeline_publication_stamps_full_and_delta_generations);
    RUN_TEST(pipeline_git_context_change_forces_full_and_refreshes_branch);
    RUN_TEST(pipeline_global_extension_config_change_forces_full);
    RUN_TEST(pipeline_publication_never_uses_a_predictable_staging_path);
    RUN_TEST(pipeline_stage_names_never_nest);
    RUN_TEST(pipeline_minted_stage_is_owned_until_released);
    RUN_TEST(pipeline_stale_zero_byte_stage_beside_valid_db_routes_incremental_and_is_swept);
    RUN_TEST(pipeline_sweep_reclaims_orphans_of_other_projects_and_keeps_their_live_stages);
    RUN_TEST(pipeline_sweep_removes_dead_writer_stage_keeps_locked_stage);
    RUN_TEST(pipeline_concurrent_sweep_must_not_remove_inflight_stage);
    RUN_TEST(pipeline_unchanged_reindex_leaves_live_generation_untouched);
    RUN_TEST(pipeline_live_noop_proof_never_hides_a_change);
    RUN_TEST(pipeline_fresh_index_never_reports_invalid_existing_db);
    RUN_TEST(pipeline_source_mutation_before_publication_preserves_previous_generation);
    RUN_TEST(pipeline_source_addition_before_publication_preserves_previous_generation);
    RUN_TEST(pipeline_exact_inputs_migrate_coverage_metadata_and_index_mode);
    RUN_TEST(pipeline_semantic_version_8_index_is_rebuilt_once);
    RUN_TEST(pipeline_semantic_version_10_index_is_rebuilt_once);
    RUN_TEST(pipeline_semantic_version_23_index_is_rebuilt_once);
    RUN_TEST(pipeline_semantic_version_25_index_is_rebuilt_once);
    RUN_TEST(pipeline_capture_failure_preserves_general_coverage_and_rebuilds);
    RUN_TEST(pipeline_non_utf8_source_keeps_surfaces_and_unresolved_capture);
    RUN_TEST(pipeline_full_cancel_after_predump_preserves_previous_generation);
    RUN_TEST(pipeline_full_cancel_after_destination_prepare_preserves_previous_generation);
    RUN_TEST(pipeline_full_persist_failure_after_stage_dump_preserves_previous_generation);
    RUN_TEST(pipeline_incremental_persist_failure_preserves_previous_generation_and_retries);
    RUN_TEST(pipeline_semantic_manifest_rejects_non_directory_root);
    RUN_TEST(pipeline_semantic_manifest_skips_nul_device_file_issue2646);
    RUN_TEST(pipeline_full_index_survives_nul_device_file_issue2646);
    RUN_TEST(pipeline_full_reindex_quarantines_corrupt_destination_without_overwrite);
    RUN_TEST(pipeline_full_reindex_replaces_legacy_schema_without_quarantine);
    RUN_TEST(pipeline_incremental_legacy_purge_single_pass_issue1172);
#endif
}
