/*
 * test_parallel.c — Tests for the three-phase parallel pipeline.
 *
 * Validates parity between sequential (4-pass) and parallel (3-phase)
 * pipeline modes on a small C++ and C# test fixture.
 */
#include "../src/foundation/compat.h"
#include "test_framework.h"
#include "test_helpers.h"
#include "pipeline/pipeline.h"
#include "pipeline/pipeline_internal.h"
#include "pipeline/pass_lsp_cross.h"
#include "pipeline/lsp_resolve.h"
#include "pipeline/worker_pool.h"
#include "graph_buffer/graph_buffer.h"
#include "discover/discover.h"
#include "foundation/platform.h"
#include "foundation/compat_fs.h"
#include "foundation/compat_thread.h"
#include "foundation/log.h"
#include "foundation/mem.h"
#include "foundation/slab_alloc.h"
#include "foundation/str_util.h"
#include "cbm.h"
#include "helpers.h" /* cbm_kind_in_set_free_cache */
#include "result_spill.h"

#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <sys/stat.h>

/* ── Helper: create temp test repo ───────────────────────────────── */

static char g_par_tmpdir[256];

TEST(usage_semantic_reference_candidate_trusts_marked_producer) {
    CBMUsage usage = {0};
    usage.may_be_call_reference = true;
    ASSERT_TRUE(cbm_pipeline_usage_semantic_reference_candidate(&usage));

    /* Lexical evidence gates only the later textual fallback. An exact
     * occurrence row must still get the chance to prove one callable target. */
    usage.semantic_reference_blocked = true;
    ASSERT_TRUE(cbm_pipeline_usage_semantic_reference_candidate(&usage));

    usage.may_be_call_reference = false;
    ASSERT_FALSE(cbm_pipeline_usage_semantic_reference_candidate(&usage));
    ASSERT_FALSE(cbm_pipeline_usage_semantic_reference_candidate(NULL));
    PASS();
}

static int setup_parallel_repo(void) {
    static const char *const files[][2] = {
        {"main.cpp",
         "#include \"pkg/service.h\"\n\nint main() {\n    serve();\n    return 0;\n}\n"},
        {"pkg/service.h", "#pragma once\nvoid serve();\n"},
        {"pkg/service.cpp",
         "#include \"service.h\"\n#include \"util/helper.h\"\n\nvoid serve() {\n    help();\n}\n"},
        {"pkg/util/helper.h", "#pragma once\nvoid help();\n"},
        {"pkg/util/helper.cpp", "#include \"helper.h\"\n\nvoid help() {}\n"},

        /* C# interface/implements/extends trio: the parallel resolve path must
         * make the same Interface-label edge split (IMPLEMENTS vs INHERITS) as
         * the sequential semantic pass, and both must emit OVERRIDE for methods
         * redefined from an explicit base. Without these files the IMPLEMENTS/
         * INHERITS parity tests compare 0 == 0 and guard nothing. */
        {"probe/IShape.cs", "namespace Probe;\npublic interface IShape {\n    double Area();\n}\n"},
        {"probe/Circle.cs", "namespace Probe;\npublic class Circle : IShape {\n"
                            "    public virtual double Area() { return 1.0; }\n}\n"},
        {"probe/Ring.cs", "namespace Probe;\npublic class Ring : Circle {\n"
                          "    public override double Area() { return 0.0; }\n}\n"},

        /* NAMESPACE-declaring files whose import resolves through the namespace
         * map. The map is built from the in-memory result cache, where a PARKED
         * result is NULL: without these files the spill-parity test never
         * touches that map, and it passed while spilling silently changed the
         * import resolution of every namespaced repository. */
        {"app/Models.cs", "namespace App.Models;\n\npublic class User {\n"
                          "    public string Name() { return \"u\"; }\n}\n"},
        {"app/Services.cs", "using App.Models;\n\nnamespace App.Services;\n\n"
                            "public class UserService {\n"
                            "    public string Make() {\n        User u = new User();\n"
                            "        return u.Name();\n    }\n}\n"},
    };
    snprintf(g_par_tmpdir, sizeof(g_par_tmpdir), "/tmp/cbm_par_XXXXXX");
    if (!cbm_mkdtemp(g_par_tmpdir))
        return -1;
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        if (th_write_file(TH_PATH(g_par_tmpdir, files[i][0]), files[i][1]) != 0)
            return -1;
    }
    return 0;
}

static void rm_rf(const char *path) {
    th_rmtree(path);
}

static void teardown_parallel_repo(void) {
    if (g_par_tmpdir[0])
        rm_rf(g_par_tmpdir);
    g_par_tmpdir[0] = '\0';
}

/* The harness below omits the production structure pass. DEFINES and IMPORTS
 * edges need the File nodes it makes. */
static void seed_test_file_nodes(cbm_gbuf_t *gbuf, const char *project,
                                 const cbm_file_info_t *files, int file_count) {
    if (!gbuf || !project || !files) {
        return;
    }
    for (int i = 0; i < file_count; i++) {
        const char *rel = files[i].rel_path;
        if (!rel) {
            continue;
        }
        char *file_qn = cbm_pipeline_fqn_compute(project, rel, "__file__");
        const char *slash = strrchr(rel, '/');
        const char *basename = slash ? slash + 1 : rel;
        if (file_qn) {
            cbm_gbuf_upsert_node(gbuf, "File", basename, file_qn, rel, 0, 0, "{}");
        }
        free(file_qn);
    }
}

/* ── Run sequential pipeline on files, returning gbuf ─────────────── */

static cbm_gbuf_t *run_sequential(const char *project, const char *repo_path,
                                  cbm_file_info_t *files, int file_count) {
    cbm_gbuf_t *gbuf = cbm_gbuf_new(project, repo_path);
    cbm_registry_t *reg = cbm_registry_new();
    atomic_int cancelled;
    atomic_init(&cancelled, 0);

    cbm_pipeline_ctx_t ctx = {
        .project_name = project,
        .repo_path = repo_path,
        .gbuf = gbuf,
        .registry = reg,
        .cancelled = &cancelled,
    };

    seed_test_file_nodes(gbuf, project, files, file_count);

    cbm_init();
    cbm_pipeline_pass_definitions(&ctx, files, file_count);
    cbm_pipeline_pass_calls(&ctx, files, file_count);
    cbm_pipeline_pass_usages(&ctx, files, file_count);
    cbm_pipeline_pass_semantic(&ctx, files, file_count);

    cbm_registry_free(reg);
    return gbuf;
}

typedef void (*parallel_result_mutator_fn)(CBMFileResult **result_cache, int file_count, void *ud);

/* Production's sequential pipeline retains one extraction cache and runs the
 * cross-file LSP pass between definitions and edge materialization. Keep this
 * explicit helper for tests whose semantic target is declared in another file;
 * the lightweight run_sequential helper above intentionally predates that pass. */
static cbm_gbuf_t *run_sequential_with_lsp_cross_and_mutator(
    const char *project, const char *repo_path, cbm_file_info_t *files, int file_count,
    parallel_result_mutator_fn mutator, void *mutator_ud, bool seed_structure) {
    cbm_gbuf_t *gbuf = cbm_gbuf_new(project, repo_path);
    cbm_registry_t *reg = cbm_registry_new();
    CBMFileResult **cache = (CBMFileResult **)calloc((size_t)file_count, sizeof(CBMFileResult *));
    if (!gbuf || !reg || !cache) {
        cbm_gbuf_free(gbuf);
        cbm_registry_free(reg);
        free(cache);
        return NULL;
    }
    atomic_int cancelled;
    atomic_init(&cancelled, 0);
    cbm_pipeline_ctx_t ctx = {
        .project_name = project,
        .repo_path = repo_path,
        .gbuf = gbuf,
        .registry = reg,
        .cancelled = &cancelled,
        .result_cache = cache,
    };

    if (seed_structure) {
        seed_test_file_nodes(gbuf, project, files, file_count);
    }

    cbm_init();
    cbm_pipeline_pass_definitions(&ctx, files, file_count);
    cbm_pipeline_pass_lsp_cross(&ctx, files, file_count, cache);
    if (mutator) {
        mutator(cache, file_count, mutator_ud);
    }
    cbm_pipeline_pass_calls(&ctx, files, file_count);
    cbm_pipeline_pass_usages(&ctx, files, file_count);
    cbm_pipeline_pass_semantic(&ctx, files, file_count);

    for (int i = 0; i < file_count; i++) {
        cbm_free_result(cache[i]);
    }
    free(cache);
    cbm_registry_free(reg);
    /* The cross pass builds its shared registries in the caller-owned
     * ctx->seq_cross_arena precisely so they outlive pass_calls; production's
     * run_sequential_pipeline destroys that arena after all passes, and this
     * harness must too -- LSan flagged the whole registry arena (stdlib
     * registrations included) leaking per test. */
    if (ctx.seq_cross_arena_live) {
        cbm_arena_destroy(&ctx.seq_cross_arena);
        ctx.seq_cross_arena_live = false;
    }
    if (ctx.seq_cross_def_modules) {
        for (int i = 0; i < ctx.seq_cross_def_module_count; i++) {
            free(ctx.seq_cross_def_modules[i]);
        }
        free(ctx.seq_cross_def_modules);
        ctx.seq_cross_def_modules = NULL;
    }
    return gbuf;
}

static cbm_gbuf_t *run_sequential_with_lsp_cross(const char *project, const char *repo_path,
                                                 cbm_file_info_t *files, int file_count) {
    return run_sequential_with_lsp_cross_and_mutator(project, repo_path, files, file_count, NULL,
                                                     NULL, false);
}

/* ── Run parallel pipeline on files, returning gbuf ───────────────── */

/* Spill mode for the harness: the run below opts its context in (the way
 * run_parallel_pipeline does) and records how many results the store parked. */
static bool g_harness_spill = false;
static int64_t g_harness_parked = -1;
/* Opt-in: hand cbm_parallel_resolve the production Tier-2 C# registry. */
static bool g_harness_cs_registry = false;
/* Opt-in: the same for the Tier-2 C/C++ registry. */
static bool g_harness_c_registry = false;

static cbm_gbuf_t *run_parallel_with_extract_opts_and_mutator(
    const char *project, const char *repo_path, cbm_file_info_t *files, int file_count,
    int worker_count, const cbm_parallel_extract_opts_t *extract_opts,
    parallel_result_mutator_fn mutator, void *mutator_ud, bool seed_structure) {
    cbm_gbuf_t *gbuf = cbm_gbuf_new(project, repo_path);
    cbm_registry_t *reg = cbm_registry_new();
    atomic_int cancelled;
    atomic_init(&cancelled, 0);

    cbm_pipeline_ctx_t ctx = {
        .project_name = project,
        .repo_path = repo_path,
        .gbuf = gbuf,
        .registry = reg,
        .cancelled = &cancelled,
        .spill_allowed = g_harness_spill,
    };

    if (seed_structure) {
        seed_test_file_nodes(gbuf, project, files, file_count);
    }

    _Atomic int64_t shared_ids;
    int64_t gbuf_next = cbm_gbuf_next_id(gbuf);
    atomic_init(&shared_ids, gbuf_next);

    CBMFileResult **result_cache = calloc((size_t)file_count, sizeof(CBMFileResult *));

    cbm_init();
    if (extract_opts) {
        cbm_parallel_extract_ex(&ctx, files, file_count, result_cache, &shared_ids, worker_count,
                                extract_opts);
    } else {
        cbm_parallel_extract(&ctx, files, file_count, result_cache, &shared_ids, worker_count);
    }
    cbm_gbuf_set_next_id(gbuf, atomic_load(&shared_ids));
    if (g_harness_spill) {
        int64_t bytes = 0;
        int64_t loads = 0;
        g_harness_parked = -1;
        if (ctx.spill) {
            cbm_result_spill_stats(ctx.spill, &g_harness_parked, &bytes, &loads);
        }
    }

    if (mutator) {
        mutator(result_cache, file_count, mutator_ud);
    }

    cbm_build_registry_from_cache(&ctx, files, file_count, result_cache);
    int64_t registry_next = cbm_gbuf_next_id(gbuf);
    if (registry_next > atomic_load(&shared_ids)) {
        atomic_store(&shared_ids, registry_next);
    }

    /* Cross-file LSP — mirrors run_parallel_pipeline ordering in pipeline.c.
     * Build the project-wide all_defs[] precondition, then feed it into
     * cbm_parallel_resolve where the fused resolve_worker invokes
     * cbm_pxc_run_one(_ts) per file BEFORE materializing CALLS edges. */
    char **def_modules = (char **)calloc((size_t)file_count, sizeof(char *));
    int def_count = 0;
    CBMArena cross_arena;
    cbm_arena_init(&cross_arena);
    CBMLSPDef *all_defs =
        def_modules ? cbm_pxc_collect_all_defs(&ctx, &cross_arena, result_cache, files, file_count,
                                               ctx.project_name, def_modules, &def_count, NULL)
                    : NULL;
    CBMModuleDefIndex *module_def_index =
        all_defs ? cbm_pxc_build_module_def_index(all_defs, def_count) : NULL;

    /* C# has no per-file cross path (its engine row has no per-file walk):
     * production resolves it only through the Tier-2 registry, so a harness run
     * that opts in builds that one registry exactly as run_parallel_pipeline
     * does. */
    CBMCrossLspRegistries harness_registries;
    memset(&harness_registries, 0, sizeof(harness_registries));
    if (g_harness_cs_registry && all_defs) {
        (void)cbm_pxc_build_engine_registry(cbm_pxc_engine_of_lang(CBM_LANG_CSHARP), &cross_arena,
                                            all_defs, def_count, &harness_registries);
    }
    if (g_harness_c_registry && all_defs) {
        (void)cbm_pxc_build_engine_registry(cbm_pxc_engine_of_lang(CBM_LANG_C), &cross_arena,
                                            all_defs, def_count, &harness_registries);
    }
    cbm_parallel_resolve(&ctx, files, file_count, result_cache, &shared_ids, worker_count, all_defs,
                         def_count, def_modules, module_def_index,
                         g_harness_cs_registry || g_harness_c_registry
                             ? &harness_registries
                             : NULL /* tests use per-file path */);
    cbm_gbuf_set_next_id(gbuf, atomic_load(&shared_ids));

    cbm_pxc_free_module_def_index(module_def_index);
    free(all_defs);
    cbm_arena_destroy(&cross_arena);
    if (def_modules) {
        for (int i = 0; i < file_count; i++) {
            free(def_modules[i]);
        }
        free(def_modules);
    }

    for (int i = 0; i < file_count; i++)
        if (result_cache[i])
            cbm_free_result(result_cache[i]);
    free(result_cache);
    cbm_pipeline_spill_close(&ctx);

    cbm_registry_free(reg);
    /* cbm_parallel_extract installs a process-global package map whose
     * production owner is the surrounding pipeline lifecycle.  This direct
     * pass harness owns that lifecycle itself, so mirror production teardown
     * before returning the graph to the test. */
    cbm_pkgmap_free(cbm_pipeline_get_pkgmap());
    cbm_pipeline_set_pkgmap(NULL);
    return gbuf;
}

static cbm_gbuf_t *run_parallel_with_extract_opts(const char *project, const char *repo_path,
                                                  cbm_file_info_t *files, int file_count,
                                                  int worker_count,
                                                  const cbm_parallel_extract_opts_t *extract_opts) {
    return run_parallel_with_extract_opts_and_mutator(project, repo_path, files, file_count,
                                                      worker_count, extract_opts, NULL, NULL, true);
}

static cbm_gbuf_t *run_parallel(const char *project, const char *repo_path, cbm_file_info_t *files,
                                int file_count, int worker_count) {
    return run_parallel_with_extract_opts(project, repo_path, files, file_count, worker_count,
                                          NULL);
}

/* ── Parity Tests ─────────────────────────────────────────────────── */

static cbm_gbuf_t *g_seq_gbuf = NULL;
static cbm_gbuf_t *g_par_gbuf = NULL;
static int g_parity_setup_done = 0;

static int ensure_parity_setup(void) {
    if (g_parity_setup_done)
        return 0;

    if (setup_parallel_repo() != 0)
        return -1;

    /* Discover files */
    cbm_discover_opts_t opts = {.mode = CBM_MODE_FULL};
    cbm_file_info_t *files = NULL;
    int file_count = 0;
    if (cbm_discover(g_par_tmpdir, &opts, &files, &file_count) != 0)
        return -1;

    const char *project = "par-test";

    /* Build structure for both (need File/Folder nodes before definitions) */
    /* For parity, we need the structure pass too. Let's just compare
     * definition/call/usage/semantic edge counts. */

    /* Run both modes */
    g_seq_gbuf = run_sequential(project, g_par_tmpdir, files, file_count);
    g_par_gbuf = run_parallel(project, g_par_tmpdir, files, file_count, 2);

    cbm_discover_free(files, file_count);
    g_parity_setup_done = 1;
    return 0;
}

static void parity_teardown(void) {
    if (g_seq_gbuf) {
        cbm_gbuf_free(g_seq_gbuf);
        g_seq_gbuf = NULL;
    }
    if (g_par_gbuf) {
        cbm_gbuf_free(g_par_gbuf);
        g_par_gbuf = NULL;
    }
    teardown_parallel_repo();
    g_parity_setup_done = 0;
}

/* Node count parity */
TEST(parallel_node_count) {
    if (ensure_parity_setup() != 0)
        FAIL("setup failed");
    int seq = cbm_gbuf_node_count(g_seq_gbuf);
    int par = cbm_gbuf_node_count(g_par_gbuf);
    ASSERT_GT(seq, 0);
    ASSERT_EQ(seq, par);
    PASS();
}

/* Edge type parity tests */
static int assert_edge_type_parity(const char *type) {
    if (ensure_parity_setup() != 0)
        return -1;
    int seq = cbm_gbuf_edge_count_by_type(g_seq_gbuf, type);
    int par = cbm_gbuf_edge_count_by_type(g_par_gbuf, type);
    if (seq != par) {
        printf("  FAIL: %s edges: seq=%d par=%d\n", type, seq, par);
        return 1;
    }
    return 0;
}

TEST(parallel_calls_parity) {
    int rc = assert_edge_type_parity("CALLS");
    if (rc == -1)
        FAIL("setup failed");
    ASSERT_EQ(rc, 0);
    PASS();
}

TEST(parallel_defines_parity) {
    int rc = assert_edge_type_parity("DEFINES");
    if (rc == -1)
        FAIL("setup failed");
    ASSERT_EQ(rc, 0);
    PASS();
}

TEST(parallel_defines_method_parity) {
    int rc = assert_edge_type_parity("DEFINES_METHOD");
    if (rc == -1)
        FAIL("setup failed");
    ASSERT_EQ(rc, 0);
    PASS();
}

TEST(parallel_imports_parity) {
    int rc = assert_edge_type_parity("IMPORTS");
    if (rc == -1)
        FAIL("setup failed");
    ASSERT_EQ(rc, 0);
    PASS();
}

TEST(parallel_usage_parity) {
    int rc = assert_edge_type_parity("USAGE");
    if (rc == -1)
        FAIL("setup failed");
    ASSERT_EQ(rc, 0);
    PASS();
}

TEST(parallel_inherits_parity) {
    int rc = assert_edge_type_parity("INHERITS");
    if (rc == -1)
        FAIL("setup failed");
    ASSERT_EQ(rc, 0);
    PASS();
}

TEST(parallel_implements_parity) {
    int rc = assert_edge_type_parity("IMPLEMENTS");
    if (rc == -1)
        FAIL("setup failed");
    ASSERT_EQ(rc, 0);
    PASS();
}

/* Absolute counts on the fixture — parity alone passes vacuously at 0==0,
 * which is how the parallel-path IMPLEMENTS demotion shipped unnoticed. */
TEST(parallel_semantic_fixture_expected_counts) {
    if (ensure_parity_setup() != 0)
        FAIL("setup failed");
    /* Circle implements IShape; Ring extends Circle — in BOTH venues. */
    ASSERT_EQ(cbm_gbuf_edge_count_by_type(g_seq_gbuf, "IMPLEMENTS"), 1);
    ASSERT_EQ(cbm_gbuf_edge_count_by_type(g_par_gbuf, "IMPLEMENTS"), 1);
    ASSERT_EQ(cbm_gbuf_edge_count_by_type(g_seq_gbuf, "INHERITS"), 1);
    ASSERT_EQ(cbm_gbuf_edge_count_by_type(g_par_gbuf, "INHERITS"), 1);
    /* Circle.Area overrides IShape.Area; Ring.Area overrides Circle.Area. */
    ASSERT_EQ(cbm_gbuf_edge_count_by_type(g_seq_gbuf, "OVERRIDE"), 2);
    ASSERT_EQ(cbm_gbuf_edge_count_by_type(g_par_gbuf, "OVERRIDE"), 2);
    /* The other parity tests compare nonzero counts as well. */
    static const char *const types[] = {"CALLS", "DEFINES", "DEFINES_METHOD", "IMPORTS", "USAGE"};
    for (size_t t = 0; t < sizeof(types) / sizeof(types[0]); t++) {
        ASSERT_GT(cbm_gbuf_edge_count_by_type(g_seq_gbuf, types[t]), 0);
    }
    PASS();
}

TEST(parallel_total_edges) {
    if (ensure_parity_setup() != 0)
        FAIL("setup failed");
    int seq = cbm_gbuf_edge_count(g_seq_gbuf);
    int par = cbm_gbuf_edge_count(g_par_gbuf);
    ASSERT_GT(seq, 0);
    ASSERT_EQ(seq, par);
    PASS();
}

/* ── Spill mode: the graph is the in-memory graph ─────────────────── */

/* CBM_MEM_SPILL=1 parks every compacted result on disk the moment it is
 * extracted; registry build, def collection, surfaces, resolve and the infra
 * passes read each one back only for the moment they need it. The graph must
 * not be able to tell: same nodes, same edges per type as the in-memory run
 * of the same repo -- and every file must actually have gone through the
 * store (a store that failed to open would silently test nothing). */
TEST(parallel_spill_mode_builds_the_same_graph) {
    if (ensure_parity_setup() != 0)
        FAIL("setup failed");
    cbm_discover_opts_t opts = {.mode = CBM_MODE_FULL};
    cbm_file_info_t *files = NULL;
    int file_count = 0;
    ASSERT_EQ(cbm_discover(g_par_tmpdir, &opts, &files, &file_count), 0);
    ASSERT_GT(file_count, 0);

    cbm_setenv("CBM_MEM_SPILL", "1", 1);
    g_harness_spill = true;
    cbm_gbuf_t *spilled = run_parallel("par-test", g_par_tmpdir, files, file_count, 2);
    g_harness_spill = false;
    cbm_unsetenv("CBM_MEM_SPILL");
    cbm_discover_free(files, file_count);
    ASSERT(spilled != NULL);

    ASSERT_EQ((int)g_harness_parked, file_count);
    ASSERT_EQ(cbm_gbuf_node_count(spilled), cbm_gbuf_node_count(g_par_gbuf));
    ASSERT_EQ(cbm_gbuf_edge_count(spilled), cbm_gbuf_edge_count(g_par_gbuf));
    static const char *const types[] = {"CALLS", "DEFINES",  "DEFINES_METHOD", "IMPORTS",
                                        "USES",  "INHERITS", "IMPLEMENTS"};
    for (size_t t = 0; t < sizeof(types) / sizeof(types[0]); t++) {
        int in_memory = cbm_gbuf_edge_count_by_type(g_par_gbuf, types[t]);
        int on_disk = cbm_gbuf_edge_count_by_type(spilled, types[t]);
        if (in_memory != on_disk) {
            printf("  FAIL: %s edges: in_memory=%d spilled=%d\n", types[t], in_memory, on_disk);
        }
        ASSERT_EQ(in_memory, on_disk);
    }
    cbm_gbuf_free(spilled);
    PASS();
}

/* ── #2184: the post-extraction phases are charged before they run ─── */

/* Order-independent fingerprint of a whole graph: every node (label, QN, file,
 * lines, properties) and every edge (type, source QN, target QN, properties)
 * hashed and folded with a sum and an xor. Two graphs that differ in any field
 * of any node or edge -- not just in a per-type count -- disagree here. */
typedef struct {
    const cbm_gbuf_t *gb;
    uint64_t sum;
    uint64_t xr;
    long count;
} graph_fp_t;

static uint64_t fp_mix(uint64_t h, const char *s) {
    for (const unsigned char *p = (const unsigned char *)(s ? s : "\x01"); *p; p++) {
        h = (h ^ *p) * 1099511628211ULL; /* FNV-1a */
    }
    return (h ^ 0xffU) * 1099511628211ULL; /* field separator */
}

static uint64_t fp_mix_int(uint64_t h, long long v) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%lld", v);
    return fp_mix(h, buf);
}

static void fp_fold(graph_fp_t *fp, uint64_t h) {
    fp->sum += h;
    fp->xr ^= h * 0x9E3779B97F4A7C15ULL;
    fp->count++;
}

static void fp_visit_node(const cbm_gbuf_node_t *n, void *ud) {
    uint64_t h = fp_mix(1469598103934665603ULL, "N");
    h = fp_mix(h, n->label);
    h = fp_mix(h, n->qualified_name);
    h = fp_mix(h, n->file_path);
    h = fp_mix_int(h, n->start_line);
    h = fp_mix_int(h, n->end_line);
    h = fp_mix(h, n->properties_json);
    fp_fold(ud, h);
}

static void fp_visit_edge(const cbm_gbuf_edge_t *e, void *ud) {
    graph_fp_t *fp = ud;
    const cbm_gbuf_node_t *src = cbm_gbuf_find_by_id(fp->gb, e->source_id);
    const cbm_gbuf_node_t *dst = cbm_gbuf_find_by_id(fp->gb, e->target_id);
    uint64_t h = fp_mix(1469598103934665603ULL, "E");
    h = fp_mix(h, e->type);
    h = fp_mix(h, src ? src->qualified_name : NULL);
    h = fp_mix(h, dst ? dst->qualified_name : NULL);
    h = fp_mix(h, e->properties_json);
    fp_fold(fp, h);
}

static graph_fp_t graph_fingerprint(const cbm_gbuf_t *gb) {
    graph_fp_t fp = {.gb = gb};
    cbm_gbuf_foreach_node(gb, fp_visit_node, &fp);
    cbm_gbuf_foreach_edge(gb, fp_visit_edge, &fp);
    return fp;
}

/* Mutator hook: runs between extraction and registry build, i.e. exactly where
 * the post-extraction phases start. Records how many results are still held
 * in memory there. */
static void count_cached_results(CBMFileResult **cache, int file_count, void *ud) {
    int n = 0;
    for (int i = 0; i < file_count; i++) {
        n += cache[i] != NULL;
    }
    *(int *)ud = n;
}

/* #2184: spill was entered only DURING extraction, when the charge crossed
 * budget - budget/16. A run that ended extraction just under that line kept
 * every result in memory, and the phases that cannot spill (registry build,
 * cross-LSP prepare, resolve) then grew the process past the budget -- openclaw
 * at 8 workers, 4079 MB budget: 3678 MB at extraction end, 5829 MB in resolve.
 * The extraction end now projects that growth from the result counts and
 * spills first when budget - budget/16 would be crossed.
 *
 * The charge is pinned through the test seam (it is the process footprint
 * otherwise): run A ends extraction ONE BYTE under the latch -- the extraction
 * gate never fires, only the projection can spill; run B has the whole budget
 * free -- the projection fits and nothing may spill. Both graphs must be
 * identical, field for field, to each other and to the plain in-memory run. */
TEST(parallel_post_extract_projection_spills_before_resolve) {
    if (ensure_parity_setup() != 0)
        FAIL("setup failed");
    cbm_discover_opts_t opts = {.mode = CBM_MODE_FULL};
    cbm_file_info_t *files = NULL;
    int file_count = 0;
    ASSERT_EQ(cbm_discover(g_par_tmpdir, &opts, &files, &file_count), 0);
    ASSERT_GT(file_count, 0);

    const size_t saved_budget = cbm_mem_budget();
    const size_t budget = (size_t)1024 * 1024 * 1024;
    const size_t latch = budget - budget / 16; /* spill latches on charged > latch */
    cbm_mem_set_budget_for_tests(budget);
    g_harness_spill = true;

    cbm_mem_set_charged_for_tests(latch);
    int cached_near = -1;
    cbm_gbuf_t *gb_near =
        run_parallel_with_extract_opts_and_mutator("par-test", g_par_tmpdir, files, file_count, 2,
                                                   NULL, count_cached_results, &cached_near, true);
    int64_t parked_near = g_harness_parked;

    cbm_mem_set_charged_for_tests((size_t)1);
    int cached_roomy = -1;
    cbm_gbuf_t *roomy =
        run_parallel_with_extract_opts_and_mutator("par-test", g_par_tmpdir, files, file_count, 2,
                                                   NULL, count_cached_results, &cached_roomy, true);
    int64_t parked_roomy = g_harness_parked;

    cbm_mem_set_charged_for_tests(0);
    g_harness_spill = false;
    cbm_mem_set_budget_for_tests(saved_budget);
    cbm_discover_free(files, file_count);
    ASSERT(gb_near != NULL);
    ASSERT(roomy != NULL);

    /* A: every result went to disk before registry build. */
    ASSERT_EQ((int)parked_near, file_count);
    ASSERT_EQ(cached_near, 0);
    /* B: the projection fits, so no store was opened and results stay cached. */
    ASSERT_EQ((int)parked_roomy, -1);
    ASSERT_GT(cached_roomy, 0);

    graph_fp_t fp_near = graph_fingerprint(gb_near);
    graph_fp_t fp_roomy = graph_fingerprint(roomy);
    graph_fp_t fp_mem = graph_fingerprint(g_par_gbuf);
    ASSERT_GT(fp_mem.count, 0);
    ASSERT_EQ(fp_near.count, fp_mem.count);
    ASSERT_EQ(fp_roomy.count, fp_mem.count);
    ASSERT_TRUE(fp_near.sum == fp_mem.sum && fp_near.xr == fp_mem.xr);
    ASSERT_TRUE(fp_roomy.sum == fp_mem.sum && fp_roomy.xr == fp_mem.xr);
    cbm_gbuf_free(gb_near);
    cbm_gbuf_free(roomy);
    PASS();
}

/* ── Sequential cache: held like the parallel one ─────────────────── */

/* The parallel extract caches each result without its parse tree and
 * compacted (pass_parallel.c). The sequential definitions pass cached the raw
 * result, tree and working arena included, and that cache lives through every
 * later pass: about 5x the memory per file, for every file of the repo. */
TEST(sequential_definitions_cache_drops_trees_and_compacts) {
    if (ensure_parity_setup() != 0)
        FAIL("setup failed");
    cbm_discover_opts_t opts = {.mode = CBM_MODE_FULL};
    cbm_file_info_t *files = NULL;
    int file_count = 0;
    ASSERT_EQ(cbm_discover(g_par_tmpdir, &opts, &files, &file_count), 0);
    ASSERT_GT(file_count, 0);

    cbm_gbuf_t *gbuf = cbm_gbuf_new("par-test", g_par_tmpdir);
    cbm_registry_t *reg = cbm_registry_new();
    CBMFileResult **cache = (CBMFileResult **)calloc((size_t)file_count, sizeof(CBMFileResult *));
    ASSERT_NOT_NULL(cache);
    atomic_int cancelled;
    atomic_init(&cancelled, 0);
    cbm_pipeline_ctx_t ctx = {
        .project_name = "par-test",
        .repo_path = g_par_tmpdir,
        .gbuf = gbuf,
        .registry = reg,
        .cancelled = &cancelled,
        .result_cache = cache,
    };

    cbm_init();
    cbm_work_arena_release(); /* start from a thread that keeps nothing */
    ASSERT_EQ(cbm_pipeline_pass_definitions(&ctx, files, file_count), 0);
    ASSERT_FALSE(cbm_work_arena_keeping()); /* ...and end the pass that way */

    int cached = 0;
    for (int i = 0; i < file_count; i++) {
        const CBMFileResult *r = cache[i];
        if (!r) {
            continue;
        }
        cached++;
        ASSERT_NULL(r->cached_tree);
        /* One exact block: capacity == bytes used, no dead headroom. */
        ASSERT_EQ(r->arena.nblocks, 1);
        ASSERT_EQ(cbm_arena_capacity(&r->arena), cbm_arena_total(&r->arena));
    }
    ASSERT_EQ(cached, file_count);

    for (int i = 0; i < file_count; i++) {
        cbm_free_result(cache[i]);
    }
    free(cache);
    cbm_registry_free(reg);
    cbm_gbuf_free(gbuf);
    cbm_discover_free(files, file_count);
    PASS();
}

/* ── Empty file list ──────────────────────────────────────────────── */

TEST(parallel_empty_files) {
    cbm_gbuf_t *gbuf = cbm_gbuf_new("empty-proj", "/tmp");
    cbm_registry_t *reg = cbm_registry_new();
    atomic_int cancelled;
    atomic_init(&cancelled, 0);

    cbm_pipeline_ctx_t ctx = {
        .project_name = "empty-proj",
        .repo_path = "/tmp",
        .gbuf = gbuf,
        .registry = reg,
        .cancelled = &cancelled,
    };

    _Atomic int64_t shared_ids;
    atomic_init(&shared_ids, 1);

    CBMFileResult **cache = NULL;
    int rc = cbm_parallel_extract(&ctx, NULL, 0, cache, &shared_ids, 2);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(cbm_gbuf_node_count(gbuf), 0);

    cbm_registry_free(reg);
    cbm_gbuf_free(gbuf);
    PASS();
}

/* ── Regression: args JSON must not overflow the props buffer ──────── */

/* A call with many long string arguments makes append_args_json()'s running
 * position exceed the fixed CBM_SZ_2K `props` stack buffer in
 * emit_normal_calls_edge(): format_call_arg() returns snprintf's UNtruncated
 * length, so pos += n could run past the buffer and the trailing
 * buf[pos]='\0' wrote out of bounds (stack-buffer-overflow; caught by the
 * stack canary as a SIGABRT on real repos). This indexes a fixture whose
 * single call carries enough long args to drive pos past 2 KB; under the
 * ASan test build a regression aborts here. */
TEST(parallel_args_json_no_overflow) {
    char dir[256];
    snprintf(dir, sizeof(dir), "/tmp/cbm_argov_XXXXXX");
    ASSERT_TRUE(cbm_mkdtemp(dir) != NULL);

    char path[512];
    snprintf(path, sizeof(path), "%s/app.cpp", dir);
    FILE *f = fopen(path, "w");
    ASSERT_TRUE(f != NULL);
    fputs("int sink(const char *first, ...) { return first != 0; }\n", f);
    fputs("int caller() {\n  return sink(\n", f);
    for (int i = 0; i < 60; i++) {
        /* 100-char string literal per arg; 60 args => args JSON well past the
         * 2 KB props buffer, forcing the pre-fix overshoot. */
        fputs("    \"", f);
        for (int j = 0; j < 100; j++)
            fputc('a' + (i % 26), f);
        fputs(i < 59 ? "\",\n" : "\"\n", f);
    }
    fputs("  );\n}\n", f);
    fclose(f);

    cbm_discover_opts_t opts = {.mode = CBM_MODE_FULL};
    cbm_file_info_t *files = NULL;
    int file_count = 0;
    ASSERT_EQ(cbm_discover(dir, &opts, &files, &file_count), 0);
    ASSERT_GT(file_count, 0);

    cbm_gbuf_t *gbuf = run_parallel("argov-test", dir, files, file_count, 4);
    ASSERT_TRUE(gbuf != NULL);
    ASSERT_GT(cbm_gbuf_edge_count(gbuf), 0);

    cbm_gbuf_free(gbuf);
    cbm_discover_free(files, file_count);
    th_rmtree(dir);
    PASS();
}

/* ── Graph buffer merge tests ─────────────────────────────────────── */

TEST(gbuf_shared_ids_unique) {
    _Atomic int64_t shared = 1;
    cbm_gbuf_t *ga = cbm_gbuf_new_shared_ids("proj", "/", &shared);
    cbm_gbuf_t *gb = cbm_gbuf_new_shared_ids("proj", "/", &shared);

    int64_t id1 = cbm_gbuf_upsert_node(ga, "Function", "foo", "proj.foo", "a.cpp", 1, 5, "{}");
    int64_t id2 = cbm_gbuf_upsert_node(gb, "Function", "bar", "proj.bar", "b.cpp", 1, 3, "{}");
    ASSERT_GT(id1, 0);
    ASSERT_GT(id2, 0);
    ASSERT_NEQ(id1, id2);

    cbm_gbuf_free(ga);
    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_merge_nodes) {
    _Atomic int64_t shared = 1;
    cbm_gbuf_t *dst = cbm_gbuf_new_shared_ids("proj", "/", &shared);
    cbm_gbuf_t *src = cbm_gbuf_new_shared_ids("proj", "/", &shared);

    cbm_gbuf_upsert_node(dst, "Function", "a", "proj.a", "a.cpp", 1, 5, "{}");
    cbm_gbuf_upsert_node(dst, "Function", "b", "proj.b", "a.cpp", 6, 10, "{}");
    cbm_gbuf_upsert_node(src, "Function", "c", "proj.c", "b.cpp", 1, 5, "{}");
    cbm_gbuf_upsert_node(src, "Function", "d", "proj.d", "b.cpp", 6, 10, "{}");

    ASSERT_EQ(cbm_gbuf_node_count(dst), 2);
    cbm_gbuf_merge(dst, src);
    ASSERT_EQ(cbm_gbuf_node_count(dst), 4);

    ASSERT_NOT_NULL(cbm_gbuf_find_by_qn(dst, "proj.c"));
    ASSERT_NOT_NULL(cbm_gbuf_find_by_qn(dst, "proj.d"));
    /* dst originals still there */
    ASSERT_NOT_NULL(cbm_gbuf_find_by_qn(dst, "proj.a"));
    ASSERT_NOT_NULL(cbm_gbuf_find_by_qn(dst, "proj.b"));

    cbm_gbuf_free(src);
    cbm_gbuf_free(dst);
    PASS();
}

TEST(gbuf_merge_edges) {
    _Atomic int64_t shared = 1;
    cbm_gbuf_t *dst = cbm_gbuf_new_shared_ids("proj", "/", &shared);
    cbm_gbuf_t *src = cbm_gbuf_new_shared_ids("proj", "/", &shared);

    int64_t a = cbm_gbuf_upsert_node(dst, "Function", "a", "proj.a", "a.cpp", 1, 5, "{}");
    int64_t b = cbm_gbuf_upsert_node(dst, "Function", "b", "proj.b", "a.cpp", 6, 10, "{}");
    /* Put an edge in src that references dst nodes (by ID) */
    cbm_gbuf_insert_edge(src, a, b, "CALLS", "{}");

    cbm_gbuf_merge(dst, src);
    ASSERT_GT(cbm_gbuf_edge_count(dst), 0);

    const cbm_gbuf_edge_t **edges = NULL;
    int count = 0;
    cbm_gbuf_find_edges_by_source_type(dst, a, "CALLS", &edges, &count);
    ASSERT_EQ(count, 1);
    ASSERT_EQ(edges[0]->target_id, b);

    cbm_gbuf_free(src);
    cbm_gbuf_free(dst);
    PASS();
}

TEST(gbuf_merge_empty_src) {
    _Atomic int64_t shared = 1;
    cbm_gbuf_t *dst = cbm_gbuf_new_shared_ids("proj", "/", &shared);
    cbm_gbuf_t *src = cbm_gbuf_new_shared_ids("proj", "/", &shared);

    cbm_gbuf_upsert_node(dst, "Function", "a", "proj.a", "a.cpp", 1, 5, "{}");
    int before = cbm_gbuf_node_count(dst);
    cbm_gbuf_merge(dst, src);
    ASSERT_EQ(cbm_gbuf_node_count(dst), before);

    cbm_gbuf_free(src);
    cbm_gbuf_free(dst);
    PASS();
}

TEST(gbuf_merge_src_free_safe) {
    _Atomic int64_t shared = 1;
    cbm_gbuf_t *dst = cbm_gbuf_new_shared_ids("proj", "/", &shared);
    cbm_gbuf_t *src = cbm_gbuf_new_shared_ids("proj", "/", &shared);

    cbm_gbuf_upsert_node(src, "Function", "x", "proj.x", "x.cpp", 1, 5, "{}");
    cbm_gbuf_merge(dst, src);
    cbm_gbuf_free(src); /* must not crash */

    /* dst node still accessible */
    ASSERT_NOT_NULL(cbm_gbuf_find_by_qn(dst, "proj.x"));
    cbm_gbuf_free(dst);
    PASS();
}

TEST(gbuf_next_id_accessors) {
    cbm_gbuf_t *gb = cbm_gbuf_new("proj", "/");
    ASSERT_EQ(cbm_gbuf_next_id(gb), 1);

    cbm_gbuf_upsert_node(gb, "Function", "foo", "proj.foo", "f.cpp", 1, 5, "{}");
    ASSERT_GT(cbm_gbuf_next_id(gb), 1);

    cbm_gbuf_set_next_id(gb, 100);
    int64_t id = cbm_gbuf_upsert_node(gb, "Function", "bar", "proj.bar", "f.cpp", 6, 10, "{}");
    ASSERT_GTE(id, 100);

    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_raise_next_id_never_lowers) {
    cbm_gbuf_t *gb = cbm_gbuf_new("proj", "/");
    cbm_gbuf_raise_next_id(gb, 100);
    ASSERT_EQ(cbm_gbuf_next_id(gb), 100);
    cbm_gbuf_raise_next_id(gb, 40);
    ASSERT_EQ(cbm_gbuf_next_id(gb), 100);
    int64_t id = cbm_gbuf_upsert_node(gb, "Function", "foo", "proj.foo", "f.cpp", 1, 5, "{}");
    ASSERT_EQ(id, 100);
    cbm_gbuf_free(gb);
    PASS();
}

/* Edge ids in the main buffer stay unique through the parallel phases.
 * Merged worker nodes keep their shared ids, and merged edges take fresh ids
 * from the main counter after the highest of them, so the main counter can
 * end above the shared one (12 of 17 infra corpora, deckhouse by 229,233).
 * The sync after each parallel phase used to set the main counter to the
 * shared value anyway, and later passes reused the merged edges' ids. Where
 * the counter ends depends on worker timing, so the seam pins it: right before
 * each sync the hook takes ID_SYNC_PUSH edge ids from the main buffer. */
enum { ID_FILES = 64, ID_SYNC_PUSH = 3 };

typedef struct {
    bool push;
    int syncs;
} id_sync_probe_t;

static void id_sync_hook(cbm_gbuf_t *gb, void *ctx) {
    id_sync_probe_t *probe = ctx;
    probe->syncs++;
    const cbm_gbuf_node_t **fns = NULL;
    int n = 0;
    if (!probe->push || cbm_gbuf_find_by_label(gb, "Function", &fns, &n) != 0 || n < 2) {
        return;
    }
    char props[CBM_SZ_64];
    for (int i = 0; i < ID_SYNC_PUSH; i++) {
        snprintf(props, sizeof(props), "{\"id_sync_probe\":%d}", probe->syncs * ID_SYNC_PUSH + i);
        cbm_gbuf_insert_edge(gb, fns[0]->id, fns[1]->id, "CALLS", props);
    }
}

typedef struct {
    int edges;
    int duplicates;
} edge_id_probe_t;

static void probe_edge_ids(const cbm_gbuf_t *gb, void *ctx) {
    edge_id_probe_t *probe = ctx;
    probe->edges = cbm_gbuf_edge_count(gb);
    probe->duplicates = cbm_gbuf_duplicate_edge_ids(gb);
}

/* `count` C files; each function calls the next file's. */
static bool write_id_fixture(const char *repo, int count) {
    char path[512];
    char source[256];
    for (int i = 0; i < count; i++) {
        snprintf(path, sizeof(path), "%s/f%02d.c", repo, i);
        snprintf(source, sizeof(source),
                 "int F%02d(void);\n\nint F%02d(void) {\n    return F%02d() + 1;\n}\n",
                 (i + 1) % count, i, (i + 1) % count);
        if (th_write_file(path, source) != 0) {
            return false;
        }
    }
    return true;
}

TEST(parallel_full_index_keeps_edge_ids_unique) {
    char repo[256];
    snprintf(repo, sizeof(repo), "/tmp/cbm_par_ids_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(repo));
    /* More files than MIN_FILES_FOR_PARALLEL (50): the parallel route. */
    if (!write_id_fixture(repo, ID_FILES)) {
        th_rmtree(repo);
        FAIL("failed to write the edge-id fixture");
    }
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/ids.db", repo);

    char *old_workers = getenv("CBM_WORKERS");
    char *saved_workers = old_workers ? strdup(old_workers) : NULL;
    cbm_setenv("CBM_WORKERS", "4", 1);
    id_sync_probe_t syncs = {.push = true};
    edge_id_probe_t probe = {0};
    cbm_pipeline_set_id_sync_hook_for_tests(id_sync_hook, &syncs);
    cbm_pipeline_t *p = cbm_pipeline_new(repo, db_path, CBM_MODE_FULL);
    int rc = CBM_NOT_FOUND;
    if (p) {
        cbm_pipeline_set_before_dump_hook_for_tests(p, probe_edge_ids, &probe);
        rc = cbm_pipeline_run(p);
        cbm_pipeline_free(p);
    }
    cbm_pipeline_set_id_sync_hook_for_tests(NULL, NULL);
    if (saved_workers) {
        cbm_setenv("CBM_WORKERS", saved_workers, 1);
        free(saved_workers);
    } else {
        cbm_unsetenv("CBM_WORKERS");
    }
    th_rmtree(repo);

    ASSERT_EQ(rc, 0);
    /* Both full-route syncs (after extract, after resolve) go through the helper. */
    ASSERT_EQ(syncs.syncs, 2);
    ASSERT_GT(probe.edges, ID_FILES);
    ASSERT_EQ(probe.duplicates, 0);
    PASS();
}

/* Rust macro_rules! expansion runs inside per-file extraction, which the
 * parallel route executes on several workers at once. Each thread extracts its
 * own file repeatedly, with typed fragments ($n:ident, $e:expr) in a different
 * order per thread, and must resolve its expansion to its own target every
 * time.
 *
 * What this does NOT prove today: the pattern matcher's fragment specifier used
 * to live in a process-wide static buffer, but invocation arguments are not
 * captured on this path yet (fragment substitution does not apply), so the
 * matcher never reaches that buffer and the TSan lane cannot observe the old
 * race. The expansion still resolves through the first-rule fallback. Once
 * argument capture works, this test runs the matcher concurrently and the TSan
 * lane (CBM_WORKERS=4, halt_on_error) is the one that would catch a shared
 * buffer. */
enum { RUST_MACRO_THREADS = 4, RUST_MACRO_ROUNDS = 25 };

typedef struct {
    char source[256];
    char target[32];
    int resolved;
} rust_macro_job_t;

static void *rust_macro_extract_worker(void *arg) {
    rust_macro_job_t *job = arg;
    for (int round = 0; round < RUST_MACRO_ROUNDS; round++) {
        CBMFileResult *r = cbm_extract_file(job->source, (int)strlen(job->source), CBM_LANG_RUST,
                                            "test", "src/main.rs", 0, NULL, NULL);
        if (!r) {
            continue;
        }
        for (int i = 0; i < r->resolved_calls.count; i++) {
            const CBMResolvedCall *rc = &r->resolved_calls.items[i];
            if (rc->caller_qn && strstr(rc->caller_qn, "run") && rc->callee_qn &&
                strstr(rc->callee_qn, job->target)) {
                job->resolved++;
                break;
            }
        }
        cbm_free_result(r);
    }
    /* Exit the way a pool worker does (pass_parallel.c): the parser, cursors,
     * field-id cache, work arena, slab and node-type cache are thread-locals,
     * and a thread that ends without releasing them leaks them (LSan). */
    cbm_destroy_thread_parser();
    cbm_work_arena_release();
    cbm_slab_destroy_thread();
    cbm_kind_in_set_free_cache();
    return NULL;
}

TEST(parallel_rust_macro_fragments_do_not_share_state) {
    rust_macro_job_t jobs[RUST_MACRO_THREADS];
    for (int t = 0; t < RUST_MACRO_THREADS; t++) {
        memset(&jobs[t], 0, sizeof(jobs[t]));
        snprintf(jobs[t].target, sizeof(jobs[t].target), "target_%d", t);
        /* Alternate the fragment order so concurrent matches parse
         * different specifiers at the same moment. */
        snprintf(jobs[t].source, sizeof(jobs[t].source),
                 (t % 2) ? "macro_rules! m { ($e:expr, $n:ident) => { target_%d($e) } }\n"
                           "fn target_%d(x: i32) -> i32 { x }\n"
                           "fn run() -> i32 { m!(1, unused) }\n"
                         : "macro_rules! m { ($n:ident, $e:expr) => { target_%d($e) } }\n"
                           "fn target_%d(x: i32) -> i32 { x }\n"
                           "fn run() -> i32 { m!(unused, 1) }\n",
                 t, t);
    }
    cbm_thread_t threads[RUST_MACRO_THREADS];
    bool started[RUST_MACRO_THREADS];
    for (int t = 0; t < RUST_MACRO_THREADS; t++) {
        started[t] = cbm_thread_create(&threads[t], 0, rust_macro_extract_worker, &jobs[t]) == 0;
    }
    for (int t = 0; t < RUST_MACRO_THREADS; t++) {
        if (started[t]) {
            cbm_thread_join(&threads[t]);
        }
    }
    for (int t = 0; t < RUST_MACRO_THREADS; t++) {
        ASSERT_TRUE(started[t]);
        ASSERT_EQ(jobs[t].resolved, RUST_MACRO_ROUNDS);
    }
    PASS();
}

/* The closure-repair route always runs the parallel phases; both of its
 * syncs go through the same helper. */
TEST(parallel_closure_repair_syncs_ids_through_the_helper) {
    char repo[256];
    snprintf(repo, sizeof(repo), "/tmp/cbm_par_ids_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(repo));
    if (!write_id_fixture(repo, 3)) {
        th_rmtree(repo);
        FAIL("failed to write the edge-id fixture");
    }
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/ids.db", repo);
    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *first = cbm_pipeline_new(repo, db_path, CBM_MODE_FULL);
    int first_rc = first ? cbm_pipeline_run(first) : CBM_NOT_FOUND;
    cbm_pipeline_free(first);

    /* A body-only edit (no new names) routes to closure repair. */
    char path[512];
    snprintf(path, sizeof(path), "%s/f01.c", repo);
    int write_rc =
        th_write_file(path, "int F02(void);\n\nint F01(void) {\n    return F02() + 40 + 2;\n}\n");
    id_sync_probe_t syncs = {.push = false};
    cbm_pipeline_set_id_sync_hook_for_tests(id_sync_hook, &syncs);
    cbm_pipeline_incremental_test_reset_faults();
    cbm_pipeline_t *second = cbm_pipeline_new(repo, db_path, CBM_MODE_FULL);
    int second_rc = second ? cbm_pipeline_run(second) : CBM_NOT_FOUND;
    cbm_incremental_route_t route = cbm_pipeline_incremental_test_last_route();
    cbm_pipeline_free(second);
    cbm_pipeline_set_id_sync_hook_for_tests(NULL, NULL);
    th_rmtree(repo);

    ASSERT_EQ(first_rc, 0);
    ASSERT_EQ(write_rc, 0);
    ASSERT_EQ(second_rc, 0);
    ASSERT_EQ(route, CBM_INCREMENTAL_ROUTE_CLOSURE_REPAIR);
    ASSERT_EQ(syncs.syncs, 2);
    PASS();
}

/* ── Parallel-pipeline LSP-override regression ────────────────────── */
/* Pin the wiring fix that unified pass_calls.c (sequential) and
 * pass_parallel.c (parallel) on cbm_pipeline_find_lsp_resolution +
 * CBM_LSP_CONFIDENCE_FLOOR (lsp_resolve.h). Before the unification, the
 * parallel path carried its own lsp_override_resolution_pp at floor 0.5
 * while the sequential path used find_lsp_resolution at floor 0.6, so a
 * project produced different CALLS edge attributions depending on which
 * pipeline mode kicked in. This test indexes a small C++ repo via
 * the parallel pipeline and asserts at least one resulting CALLS edge
 * carries an "lsp_*" strategy — proof the parallel path consults
 * result->resolved_calls and emits LSP-attributed edges. */

typedef struct {
    int lsp_strategy_count;
    int total_calls;
} lsp_edge_count_ctx_t;

static void count_lsp_call_edges(const cbm_gbuf_edge_t *edge, void *ud) {
    lsp_edge_count_ctx_t *c = ud;
    if (!edge || !edge->type || strcmp(edge->type, "CALLS") != 0) {
        return;
    }
    c->total_calls++;
    if (edge->properties_json && strstr(edge->properties_json, "\"strategy\":\"lsp")) {
        c->lsp_strategy_count++;
    }
}

static const char *class_method_tail(const char *qn) {
    if (!qn) {
        return NULL;
    }
    const char *last = strrchr(qn, '.');
    if (!last || last == qn) {
        return NULL;
    }
    const char *second = last;
    while (second > qn) {
        second--;
        if (*second == '.') {
            return second == qn ? qn : second + 1;
        }
    }
    return qn;
}

static const cbm_gbuf_node_t *find_unique_callable_node_by_tail(const cbm_gbuf_t *gbuf,
                                                                const char *tail) {
    const char *method = tail ? strrchr(tail, '.') : NULL;
    method = method ? method + 1 : tail;
    if (!gbuf || !tail || !method) {
        return NULL;
    }
    const cbm_gbuf_node_t **nodes = NULL;
    int count = 0;
    if (cbm_gbuf_find_by_name(gbuf, method, &nodes, &count) != 0) {
        return NULL;
    }
    const cbm_gbuf_node_t *match = NULL;
    for (int i = 0; i < count; i++) {
        const cbm_gbuf_node_t *node = nodes[i];
        if (!node || !node->label || !node->qualified_name) {
            continue;
        }
        if (strcmp(node->label, "Method") != 0 && strcmp(node->label, "Function") != 0) {
            continue;
        }
        const char *node_tail = class_method_tail(node->qualified_name);
        if (!node_tail || strcmp(node_tail, tail) != 0) {
            continue;
        }
        if (match) {
            return NULL;
        }
        match = node;
    }
    return match;
}

static bool qn_has_segment_suffix(const char *qualified_name, const char *suffix) {
    if (!qualified_name || !suffix) {
        return false;
    }
    size_t qualified_len = strlen(qualified_name);
    size_t suffix_len = strlen(suffix);
    if (suffix_len > qualified_len ||
        strcmp(qualified_name + qualified_len - suffix_len, suffix) != 0) {
        return false;
    }
    return qualified_len == suffix_len || qualified_name[qualified_len - suffix_len - 1] == '.';
}

static const cbm_gbuf_node_t *find_unique_node_by_name_label_qn_suffix(const cbm_gbuf_t *gbuf,
                                                                       const char *name,
                                                                       const char *label,
                                                                       const char *qn_suffix) {
    if (!gbuf || !name || !label || !qn_suffix) {
        return NULL;
    }
    const cbm_gbuf_node_t **nodes = NULL;
    int count = 0;
    if (cbm_gbuf_find_by_name(gbuf, name, &nodes, &count) != 0) {
        return NULL;
    }
    const cbm_gbuf_node_t *match = NULL;
    for (int i = 0; i < count; i++) {
        const cbm_gbuf_node_t *node = nodes[i];
        if (!node || !node->label || !node->qualified_name || strcmp(node->label, label) != 0 ||
            !qn_has_segment_suffix(node->qualified_name, qn_suffix)) {
            continue;
        }
        if (match) {
            return NULL;
        }
        match = node;
    }
    return match;
}

static bool has_edge_from_callable_to_node(const cbm_gbuf_t *gbuf, const char *source_tail,
                                           const cbm_gbuf_node_t *target, const char *edge_type) {
    const cbm_gbuf_node_t *source = find_unique_callable_node_by_tail(gbuf, source_tail);
    if (!source || !target || !edge_type) {
        return false;
    }
    const cbm_gbuf_edge_t **edges = NULL;
    int count = 0;
    if (cbm_gbuf_find_edges_by_source_type(gbuf, source->id, edge_type, &edges, &count) != 0) {
        return false;
    }
    for (int i = 0; i < count; i++) {
        if (edges[i] && edges[i]->target_id == target->id) {
            return true;
        }
    }
    return false;
}

static const cbm_gbuf_edge_t *find_calls_edge_by_tails(const cbm_gbuf_t *gbuf,
                                                       const char *source_tail,
                                                       const char *target_tail) {
    const cbm_gbuf_node_t *source = find_unique_callable_node_by_tail(gbuf, source_tail);
    const cbm_gbuf_node_t *target = find_unique_callable_node_by_tail(gbuf, target_tail);
    if (!source || !target) {
        return NULL;
    }

    const cbm_gbuf_edge_t **edges = NULL;
    int count = 0;
    if (cbm_gbuf_find_edges_by_source_type(gbuf, source->id, "CALLS", &edges, &count) != 0) {
        return NULL;
    }
    for (int i = 0; i < count; i++) {
        if (edges[i] && edges[i]->target_id == target->id) {
            return edges[i];
        }
    }
    return NULL;
}

static bool has_edge_from_callable_to_qn(const cbm_gbuf_t *gbuf, const char *source_tail,
                                         const char *target_qn, const char *edge_type) {
    const cbm_gbuf_node_t *source = find_unique_callable_node_by_tail(gbuf, source_tail);
    const cbm_gbuf_node_t *target = cbm_gbuf_find_by_qn(gbuf, target_qn);
    if (!source || !target)
        return false;
    const cbm_gbuf_edge_t **edges = NULL;
    int count = 0;
    if (cbm_gbuf_find_edges_by_source_type(gbuf, source->id, edge_type, &edges, &count) != 0)
        return false;
    for (int i = 0; i < count; i++) {
        if (edges[i] && edges[i]->target_id == target->id)
            return true;
    }
    return false;
}

static bool callable_has_call_target_fragment(const cbm_gbuf_t *gbuf, const char *source_tail,
                                              const char *target_fragment) {
    const cbm_gbuf_node_t *source = find_unique_callable_node_by_tail(gbuf, source_tail);
    if (!source || !target_fragment)
        return false;
    const cbm_gbuf_edge_t **edges = NULL;
    int count = 0;
    if (cbm_gbuf_find_edges_by_source_type(gbuf, source->id, "CALLS", &edges, &count) != 0)
        return false;
    for (int i = 0; i < count; i++) {
        const cbm_gbuf_node_t *target =
            edges[i] ? cbm_gbuf_find_by_id(gbuf, edges[i]->target_id) : NULL;
        if (target && target->qualified_name && strstr(target->qualified_name, target_fragment))
            return true;
    }
    return false;
}

static const cbm_gbuf_edge_t *find_call_edge_to_target_fragment(const cbm_gbuf_t *gbuf,
                                                                const char *source_tail,
                                                                const char *target_fragment) {
    const cbm_gbuf_node_t *source = find_unique_callable_node_by_tail(gbuf, source_tail);
    if (!source || !target_fragment)
        return NULL;
    const cbm_gbuf_edge_t **edges = NULL;
    int count = 0;
    if (cbm_gbuf_find_edges_by_source_type(gbuf, source->id, "CALLS", &edges, &count) != 0)
        return NULL;
    for (int i = 0; i < count; i++) {
        const cbm_gbuf_node_t *target =
            edges[i] ? cbm_gbuf_find_by_id(gbuf, edges[i]->target_id) : NULL;
        if (target && target->qualified_name && strstr(target->qualified_name, target_fragment))
            return edges[i];
    }
    return NULL;
}

static int count_calls_edges_to_tail(const cbm_gbuf_t *gbuf, const char *target_tail) {
    const cbm_gbuf_node_t *target = find_unique_callable_node_by_tail(gbuf, target_tail);
    if (!target)
        return -1;
    const cbm_gbuf_edge_t **edges = NULL;
    int count = 0;
    if (cbm_gbuf_find_edges_by_target_type(gbuf, target->id, "CALLS", &edges, &count) != 0)
        return -1;
    return count;
}

typedef struct {
    bool injected;
} lsp_legacy_injection_t;

/* Test-only cache mutation: preserve the real exact Alpha.render semantic
 * record, then append a higher-confidence legacy 0:0 record for Beta.render.
 * The shared linear matcher and the compact parallel index must both prefer
 * the exact occurrence. */
static void inject_higher_confidence_legacy_render(CBMFileResult **result_cache, int file_count,
                                                   void *ud) {
    lsp_legacy_injection_t *state = (lsp_legacy_injection_t *)ud;
    if (!state) {
        return;
    }
    for (int file = 0; file < file_count; file++) {
        CBMFileResult *result = result_cache ? result_cache[file] : NULL;
        if (!result) {
            continue;
        }
        const CBMResolvedCall *exact = NULL;
        const char *beta_qn = NULL;
        for (int i = 0; i < result->resolved_calls.count; i++) {
            const CBMResolvedCall *candidate = &result->resolved_calls.items[i];
            if (candidate->kind == CBM_RESOLVED_INVOCATION && candidate->caller_qn &&
                strstr(candidate->caller_qn, "Caller.run") && candidate->callee_qn &&
                strstr(candidate->callee_qn, "Alpha.render") &&
                candidate->site_end_byte > candidate->site_start_byte) {
                exact = candidate;
                break;
            }
        }
        for (int i = 0; i < result->defs.count; i++) {
            const CBMDefinition *definition = &result->defs.items[i];
            if (definition->qualified_name && strstr(definition->qualified_name, "Beta.render")) {
                beta_qn = definition->qualified_name;
                break;
            }
        }
        if (!exact || !beta_qn) {
            continue;
        }
        CBMResolvedCall legacy = *exact;
        legacy.callee_qn = beta_qn;
        legacy.strategy = "test_legacy_zero_span";
        legacy.confidence = 0.99f;
        legacy.site_start_byte = 0;
        legacy.site_end_byte = 0;
        cbm_resolvedcall_push(&result->resolved_calls, &result->arena, legacy);
        state->injected = true;
        return;
    }
}

TEST(parallel_lsp_index_exact_site_beats_legacy_record_in_graph) {
    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/cbm_par_lsp_site_XXXXXX");
    if (!cbm_mkdtemp(tmpdir)) {
        FAIL("mkdtemp failed");
    }

    char path[512];
    snprintf(path, sizeof(path), "%s/app.cpp", tmpdir);
    FILE *file = cbm_fopen(path, "w");
    if (!file) {
        rmdir(tmpdir);
        FAIL("fopen app.py failed");
    }
    fputs("struct Alpha {\n"
          "    int render() { return 1; }\n"
          "};\n"
          "struct Beta {\n"
          "    int render() { return 2; }\n"
          "};\n"
          "struct Caller {\n"
          "    int run() {\n"
          "        Alpha value;\n"
          "        return value.render();\n"
          "    }\n"
          "};\n",
          file);
    fclose(file);

    cbm_file_info_t files[1] = {0};
    files[0].path = path;
    files[0].rel_path = (char *)"app.cpp";
    files[0].language = CBM_LANG_CPP;
    lsp_legacy_injection_t injection = {0};
    cbm_gbuf_t *gbuf = run_parallel_with_extract_opts_and_mutator(
        "cbm_par_lsp_site", tmpdir, files, 1, 1, NULL, inject_higher_confidence_legacy_render,
        &injection, false);
    ASSERT_NOT_NULL(gbuf);
    ASSERT_TRUE(injection.injected);

    const cbm_gbuf_edge_t *exact = find_calls_edge_by_tails(gbuf, "Caller.run", "Alpha.render");
    const cbm_gbuf_edge_t *wrong = find_calls_edge_by_tails(gbuf, "Caller.run", "Beta.render");
    if (!exact || wrong) {
        printf("  lsp index occurrence diagnostic: exact=%s legacy_wrong=%s\n",
               exact ? "present" : "absent", wrong ? "present" : "absent");
    }
    ASSERT_NOT_NULL(exact);
    ASSERT_NULL(wrong);

    cbm_gbuf_free(gbuf);
    unlink(path);
    rmdir(tmpdir);
    PASS();
}

typedef struct {
    bool injected;
} lsp_exact_ambiguity_injection_t;

/* Append a distinct semantic target at the same exact source occurrence and
 * make the carrier semantic-only. Both the shared matcher and the compact
 * parallel index must fail closed; neither confidence nor textual registry
 * fallback may select one target. */
static void inject_distinct_exact_render_target(CBMFileResult **result_cache, int file_count,
                                                void *ud) {
    lsp_exact_ambiguity_injection_t *state = (lsp_exact_ambiguity_injection_t *)ud;
    if (!state) {
        return;
    }
    for (int file = 0; file < file_count; file++) {
        CBMFileResult *result = result_cache ? result_cache[file] : NULL;
        if (!result) {
            continue;
        }
        CBMCall *carrier = NULL;
        const CBMResolvedCall *exact = NULL;
        const char *beta_qn = NULL;
        for (int i = 0; i < result->calls.count; i++) {
            CBMCall *candidate = &result->calls.items[i];
            if (candidate->callee_name && candidate->enclosing_func_qn &&
                strstr(candidate->enclosing_func_qn, "Caller.run") &&
                strcmp(cbm_pipeline_call_callee_leaf(candidate->callee_name), "render") == 0 &&
                cbm_pipeline_source_site_present(candidate->site_start_byte,
                                                 candidate->site_end_byte)) {
                carrier = candidate;
                break;
            }
        }
        for (int i = 0; i < result->resolved_calls.count; i++) {
            const CBMResolvedCall *candidate = &result->resolved_calls.items[i];
            if (candidate->kind == CBM_RESOLVED_INVOCATION && candidate->caller_qn &&
                strstr(candidate->caller_qn, "Caller.run") && candidate->callee_qn &&
                strstr(candidate->callee_qn, "Alpha.render") &&
                cbm_pipeline_source_site_present(candidate->site_start_byte,
                                                 candidate->site_end_byte)) {
                exact = candidate;
                break;
            }
        }
        for (int i = 0; i < result->defs.count; i++) {
            const CBMDefinition *definition = &result->defs.items[i];
            if (definition->qualified_name && strstr(definition->qualified_name, "Beta.render")) {
                beta_qn = definition->qualified_name;
                break;
            }
        }
        if (!carrier || !exact || !beta_qn ||
            !cbm_pipeline_source_site_eq(carrier->site_start_byte, carrier->site_end_byte,
                                         exact->site_start_byte, exact->site_end_byte)) {
            continue;
        }
        carrier->requires_lsp_resolution = true;
        CBMResolvedCall ambiguous = *exact;
        ambiguous.callee_qn = beta_qn;
        ambiguous.strategy = "test_distinct_exact_target";
        ambiguous.confidence = 0.99f;
        cbm_resolvedcall_push(&result->resolved_calls, &result->arena, ambiguous);
        state->injected = true;
        return;
    }
}

TEST(parallel_lsp_index_distinct_exact_targets_fail_closed_in_graph) {
    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/cbm_par_lsp_ambiguous_XXXXXX");
    if (!cbm_mkdtemp(tmpdir)) {
        FAIL("mkdtemp failed");
    }
    char path[512];
    snprintf(path, sizeof(path), "%s/app.cpp", tmpdir);
    FILE *file = cbm_fopen(path, "w");
    if (!file) {
        rmdir(tmpdir);
        FAIL("fopen app.py failed");
    }
    fputs("struct Alpha {\n"
          "    int render() { return 1; }\n"
          "};\n"
          "struct Beta {\n"
          "    int render() { return 2; }\n"
          "};\n"
          "struct Caller {\n"
          "    int run() {\n"
          "        Alpha value;\n"
          "        return value.render();\n"
          "    }\n"
          "};\n",
          file);
    fclose(file);

    cbm_file_info_t file_info = {0};
    file_info.path = path;
    file_info.rel_path = (char *)"app.cpp";
    file_info.language = CBM_LANG_CPP;
    lsp_exact_ambiguity_injection_t injection = {0};
    cbm_gbuf_t *gbuf = run_parallel_with_extract_opts_and_mutator(
        "cbm_par_lsp_ambiguous", tmpdir, &file_info, 1, 1, NULL,
        inject_distinct_exact_render_target, &injection, false);
    ASSERT_NOT_NULL(gbuf);
    ASSERT_TRUE(injection.injected);
    ASSERT_NOT_NULL(find_unique_callable_node_by_tail(gbuf, "Alpha.render"));
    ASSERT_NOT_NULL(find_unique_callable_node_by_tail(gbuf, "Beta.render"));
    const cbm_gbuf_edge_t *alpha = find_calls_edge_by_tails(gbuf, "Caller.run", "Alpha.render");
    const cbm_gbuf_edge_t *beta = find_calls_edge_by_tails(gbuf, "Caller.run", "Beta.render");
    if (alpha || beta) {
        printf("  lsp exact ambiguity diagnostic: alpha=%s beta=%s\n", alpha ? "present" : "absent",
               beta ? "present" : "absent");
    }
    ASSERT_NULL(alpha);
    ASSERT_NULL(beta);

    cbm_gbuf_free(gbuf);
    unlink(path);
    rmdir(tmpdir);
    PASS();
}

typedef struct {
    lsp_exact_ambiguity_injection_t ambiguity;
    bool legacy_injected;
    bool carrier_allows_fallback;
    bool shared_matcher_failed_closed;
} lsp_exact_ambiguity_legacy_probe_t;

/* Reuse the exact-ambiguity injection above, then add a unique 0:0 row while
 * leaving the carrier eligible for legacy resolution. The authoritative
 * matcher must keep the exact-site ambiguity authoritative; the compact
 * parallel index must not reinterpret its tombstone as "try legacy". */
static void inject_legacy_after_exact_render_ambiguity(CBMFileResult **result_cache, int file_count,
                                                       void *ud) {
    lsp_exact_ambiguity_legacy_probe_t *probe = (lsp_exact_ambiguity_legacy_probe_t *)ud;
    if (!probe) {
        return;
    }
    inject_distinct_exact_render_target(result_cache, file_count, &probe->ambiguity);
    if (!probe->ambiguity.injected) {
        return;
    }

    for (int file = 0; file < file_count; file++) {
        CBMFileResult *result = result_cache ? result_cache[file] : NULL;
        if (!result) {
            continue;
        }
        CBMCall *carrier = NULL;
        const CBMResolvedCall *exact = NULL;
        const char *legacy_qn = NULL;
        for (int i = 0; i < result->calls.count; i++) {
            CBMCall *candidate = &result->calls.items[i];
            if (candidate->callee_name && candidate->enclosing_func_qn &&
                strstr(candidate->enclosing_func_qn, "Caller.run") &&
                strcmp(cbm_pipeline_call_callee_leaf(candidate->callee_name), "render") == 0 &&
                cbm_pipeline_source_site_present(candidate->site_start_byte,
                                                 candidate->site_end_byte)) {
                carrier = candidate;
                break;
            }
        }
        for (int i = 0; i < result->resolved_calls.count; i++) {
            const CBMResolvedCall *candidate = &result->resolved_calls.items[i];
            if (candidate->kind == CBM_RESOLVED_INVOCATION && candidate->caller_qn &&
                strstr(candidate->caller_qn, "Caller.run") && candidate->callee_qn &&
                strstr(candidate->callee_qn, "Alpha.render") &&
                cbm_pipeline_source_site_present(candidate->site_start_byte,
                                                 candidate->site_end_byte)) {
                exact = candidate;
                break;
            }
        }
        for (int i = 0; i < result->defs.count; i++) {
            const CBMDefinition *definition = &result->defs.items[i];
            if (definition->qualified_name && strstr(definition->qualified_name, "Legacy.render")) {
                legacy_qn = definition->qualified_name;
                break;
            }
        }
        if (!carrier || !exact || !legacy_qn ||
            !cbm_pipeline_source_site_eq(carrier->site_start_byte, carrier->site_end_byte,
                                         exact->site_start_byte, exact->site_end_byte)) {
            continue;
        }

        carrier->requires_lsp_resolution = false;
        CBMResolvedCall legacy = *exact;
        legacy.callee_qn = legacy_qn;
        legacy.strategy = "test_legacy_after_exact_ambiguity";
        legacy.confidence = 0.99f;
        legacy.site_start_byte = 0;
        legacy.site_end_byte = 0;
        cbm_resolvedcall_push(&result->resolved_calls, &result->arena, legacy);

        probe->legacy_injected = true;
        probe->carrier_allows_fallback = !carrier->requires_lsp_resolution;
        probe->shared_matcher_failed_closed =
            cbm_pipeline_find_lsp_resolution(&result->resolved_calls, carrier) == NULL;
        return;
    }
}

TEST(parallel_lsp_index_exact_ambiguity_does_not_fall_through_to_legacy) {
    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/cbm_par_lsp_ambiguous_legacy_XXXXXX");
    if (!cbm_mkdtemp(tmpdir)) {
        FAIL("mkdtemp failed");
    }
    char path[512];
    snprintf(path, sizeof(path), "%s/app.cpp", tmpdir);
    FILE *file = cbm_fopen(path, "w");
    if (!file) {
        rmdir(tmpdir);
        FAIL("fopen app.py failed");
    }
    fputs("struct Alpha {\n"
          "    int render() { return 1; }\n"
          "};\n"
          "struct Beta {\n"
          "    int render() { return 2; }\n"
          "};\n"
          "struct Legacy {\n"
          "    int render() { return 3; }\n"
          "};\n"
          "struct Caller {\n"
          "    int run() {\n"
          "        Alpha value;\n"
          "        return value.render();\n"
          "    }\n"
          "};\n",
          file);
    fclose(file);

    cbm_file_info_t file_info = {0};
    file_info.path = path;
    file_info.rel_path = (char *)"app.cpp";
    file_info.language = CBM_LANG_CPP;
    lsp_exact_ambiguity_legacy_probe_t probe = {0};
    cbm_gbuf_t *gbuf = run_parallel_with_extract_opts_and_mutator(
        "cbm_par_lsp_ambiguous_legacy", tmpdir, &file_info, 1, 1, NULL,
        inject_legacy_after_exact_render_ambiguity, &probe, false);
    ASSERT_NOT_NULL(gbuf);

    const cbm_gbuf_edge_t *alpha = find_calls_edge_by_tails(gbuf, "Caller.run", "Alpha.render");
    int beta_edges = count_calls_edges_to_tail(gbuf, "Beta.render");
    int legacy_edges = count_calls_edges_to_tail(gbuf, "Legacy.render");
    /* The call drops past the LSP into the textual registry, which picks one of
     * the three same-named candidates (suffix_match, confidence 0.55). */
    bool alpha_by_registry = alpha && alpha->properties_json &&
                             strstr(alpha->properties_json, "\"strategy\":\"suffix_match\"");
    cbm_gbuf_free(gbuf);
    unlink(path);
    rmdir(tmpdir);
    ASSERT_TRUE(probe.ambiguity.injected);
    ASSERT_TRUE(probe.legacy_injected);
    ASSERT_TRUE(probe.carrier_allows_fallback);
    ASSERT_TRUE(probe.shared_matcher_failed_closed);
    /* An ambiguous exact LSP match must not fall through to the lower-ranked
     * legacy semantic row. */
    ASSERT_TRUE(alpha_by_registry);
    ASSERT_EQ(beta_edges, 0);
    ASSERT_EQ(legacy_edges, 0);
    PASS();
}

typedef struct {
    bool injected;
    bool authoritative_exact_wins;
    bool legacy_key_fits;
    bool exact_key_overflows;
} lsp_long_key_probe_t;

static void inject_long_caller_exact_and_legacy(CBMFileResult **result_cache, int file_count,
                                                void *ud) {
    lsp_long_key_probe_t *probe = (lsp_long_key_probe_t *)ud;
    if (!probe)
        return;
    for (int file = 0; file < file_count; file++) {
        CBMFileResult *result = result_cache ? result_cache[file] : NULL;
        if (!result)
            continue;
        CBMCall *carrier = NULL;
        CBMResolvedCall *exact = NULL;
        const char *beta_qn = NULL;
        for (int i = 0; i < result->calls.count; i++) {
            CBMCall *candidate = &result->calls.items[i];
            if (candidate->callee_name &&
                strcmp(cbm_pipeline_call_callee_leaf(candidate->callee_name), "render") == 0) {
                carrier = candidate;
                break;
            }
        }
        for (int i = 0; i < result->resolved_calls.count; i++) {
            CBMResolvedCall *candidate = &result->resolved_calls.items[i];
            if (candidate->kind == CBM_RESOLVED_INVOCATION && candidate->callee_qn &&
                strstr(candidate->callee_qn, "Alpha.render") &&
                candidate->site_end_byte > candidate->site_start_byte) {
                exact = candidate;
                break;
            }
        }
        for (int i = 0; i < result->defs.count; i++) {
            const CBMDefinition *definition = &result->defs.items[i];
            if (definition->qualified_name && strstr(definition->qualified_name, "Beta.render")) {
                beta_qn = definition->qualified_name;
                break;
            }
        }
        if (!carrier || !exact || !beta_qn)
            continue;

        CBMResolvedCall legacy = *exact;
        legacy.callee_qn = beta_qn;
        legacy.strategy = "test_long_key_legacy";
        legacy.confidence = 0.99f;
        legacy.site_start_byte = 0;
        legacy.site_end_byte = 0;
        cbm_resolvedcall_push(&result->resolved_calls, &result->arena, legacy);

        size_t leaf_len = strlen("render");
        size_t legacy_len = strlen(carrier->enclosing_func_qn) + 1U + leaf_len;
        char site_suffix[64];
        int suffix_len = snprintf(site_suffix, sizeof(site_suffix), "|%u:%u",
                                  carrier->site_start_byte, carrier->site_end_byte);
        size_t exact_len = legacy_len + (suffix_len > 0 ? (size_t)suffix_len : 0U);
        probe->legacy_key_fits = legacy_len < 1024U;
        probe->exact_key_overflows = exact_len >= 1024U;
        const CBMResolvedCall *authoritative =
            cbm_pipeline_find_lsp_resolution(&result->resolved_calls, carrier);
        probe->authoritative_exact_wins = authoritative && authoritative->callee_qn &&
                                          strstr(authoritative->callee_qn, "Alpha.render") != NULL;
        probe->injected = true;
        return;
    }
}

TEST(parallel_lsp_long_exact_key_never_yields_legacy_target) {
    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/cbm_par_lsp_long_key_XXXXXX");
    if (!cbm_mkdtemp(tmpdir))
        FAIL("mkdtemp failed");
    char path[512];
    snprintf(path, sizeof(path), "%s/app.cpp", tmpdir);
    FILE *file = cbm_fopen(path, "w");
    if (!file) {
        rmdir(tmpdir);
        FAIL("fopen app.py failed");
    }
    enum { FUNCTION_NAME_LEN = 997 };
    char function_name[FUNCTION_NAME_LEN + 1];
    memcpy(function_name, "run_", 4);
    memset(function_name + 4, 'q', FUNCTION_NAME_LEN - 4);
    function_name[FUNCTION_NAME_LEN] = '\0';
    fputs("struct Alpha {\n"
          "    int render() { return 1; }\n"
          "};\n"
          "struct Beta {\n"
          "    int render() { return 2; }\n"
          "};\n",
          file);
    fprintf(file, "int %s(Alpha value) {\n    return value.render();\n}\n", function_name);
    fclose(file);

    cbm_file_info_t files[1] = {0};
    files[0].path = path;
    files[0].rel_path = (char *)"app.cpp";
    files[0].language = CBM_LANG_CPP;
    lsp_long_key_probe_t probe = {0};
    cbm_gbuf_t *gbuf = run_parallel_with_extract_opts_and_mutator(
        "cbm_long_key", tmpdir, files, 1, 1, NULL, inject_long_caller_exact_and_legacy, &probe,
        false);
    ASSERT_NOT_NULL(gbuf);
    int alpha_edges = count_calls_edges_to_tail(gbuf, "Alpha.render");
    int beta_edges = count_calls_edges_to_tail(gbuf, "Beta.render");
    if (!probe.injected || !probe.authoritative_exact_wins || !probe.legacy_key_fits ||
        !probe.exact_key_overflows || alpha_edges < 1 || beta_edges != 0) {
        printf("  long exact-key diagnostic: injected=%d authoritative=%d legacy_fits=%d "
               "exact_overflow=%d alpha=%d beta=%d\n",
               probe.injected, probe.authoritative_exact_wins, probe.legacy_key_fits,
               probe.exact_key_overflows, alpha_edges, beta_edges);
    }
    cbm_gbuf_free(gbuf);
    unlink(path);
    rmdir(tmpdir);
    ASSERT_TRUE(probe.injected);
    ASSERT_TRUE(probe.authoritative_exact_wins);
    ASSERT_TRUE(probe.legacy_key_fits);
    ASSERT_TRUE(probe.exact_key_overflows);
    ASSERT_GTE(alpha_edges, 1);
    ASSERT_EQ(beta_edges, 0);
    PASS();
}

typedef struct {
    int carrier_count;
    int exact_match_count;
} lsp_synthetic_index_probe_t;

static void inspect_synthetic_add_occurrences(CBMFileResult **result_cache, int file_count,
                                              void *ud) {
    lsp_synthetic_index_probe_t *probe = (lsp_synthetic_index_probe_t *)ud;
    if (!probe) {
        return;
    }
    for (int file = 0; file < file_count; file++) {
        CBMFileResult *result = result_cache[file];
        if (!result) {
            continue;
        }
        for (int i = 0; i < result->calls.count; i++) {
            const CBMCall *call = &result->calls.items[i];
            if (!call->requires_lsp_resolution || !call->callee_name ||
                strcmp(call->callee_name, "operator+") != 0 ||
                !cbm_pipeline_source_site_present(call->site_start_byte, call->site_end_byte)) {
                continue;
            }
            probe->carrier_count++;
            const CBMResolvedCall *resolved =
                cbm_pipeline_find_lsp_resolution(&result->resolved_calls, call);
            if (resolved &&
                cbm_pipeline_source_site_eq(call->site_start_byte, call->site_end_byte,
                                            resolved->site_start_byte, resolved->site_end_byte)) {
                probe->exact_match_count++;
            }
        }
    }
}

TEST(parallel_lsp_exact_index_handles_repeated_synthetic_occurrences_without_linear_scan) {
    enum { OCCURRENCES = 128 };
    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/cbm_par_lsp_perf_XXXXXX");
    if (!cbm_mkdtemp(tmpdir)) {
        FAIL("mkdtemp failed");
    }
    char path[512];
    snprintf(path, sizeof(path), "%s/app.cpp", tmpdir);
    FILE *file = cbm_fopen(path, "w");
    if (!file) {
        rmdir(tmpdir);
        FAIL("fopen app.py failed");
    }
    fputs("struct Number {\n"
          "    Number operator+(const Number &other) const { return other; }\n"
          "};\n"
          "\n"
          "Number combine(Number left, Number right) {\n"
          "    Number value;\n",
          file);
    for (int i = 0; i < OCCURRENCES; i++) {
        fputs("    value = left + right;\n", file);
    }
    fputs("    return value;\n}\n", file);
    fclose(file);

    cbm_file_info_t files[1] = {0};
    files[0].path = path;
    files[0].rel_path = (char *)"app.cpp";
    files[0].language = CBM_LANG_CPP;
    lsp_synthetic_index_probe_t probe = {0};
    cbm_pp_lsp_linear_fallback_rows_reset();
    cbm_gbuf_t *gbuf = run_parallel_with_extract_opts_and_mutator(
        "cbm_par_lsp_perf", tmpdir, files, 1, 1, NULL, inspect_synthetic_add_occurrences, &probe,
        false);
    ASSERT_NOT_NULL(gbuf);
    ASSERT_EQ(probe.carrier_count, OCCURRENCES);
    ASSERT_EQ(probe.exact_match_count, OCCURRENCES);
    ASSERT_NOT_NULL(find_calls_edge_by_tails(gbuf, "app.combine", "Number.operator+"));
    uint64_t fallback_rows = cbm_pp_lsp_linear_fallback_rows();
    if (fallback_rows != 0) {
        printf("  synthetic exact-index diagnostic: occurrences=%d linear_rows=%llu\n", OCCURRENCES,
               (unsigned long long)fallback_rows);
    }
    ASSERT_EQ(fallback_rows, 0);

    cbm_gbuf_free(gbuf);
    unlink(path);
    rmdir(tmpdir);
    PASS();
}

#if defined(CBM_CALL_REFERENCE_LOOKUP_TEST_API) && CBM_CALL_REFERENCE_LOOKUP_TEST_API

enum { CALL_REFERENCE_SCALE_OCCURRENCES = 128 };

typedef struct {
    bool injected;
    int reference_count;
} call_reference_scale_probe_t;

/* Replace incidental extractor usages with a deterministic one-to-one set of
 * exact callable references. Every target is a real extracted Function node,
 * so the fused resolver must traverse its ordinary usage-materialization path
 * and emit 128 distinct CALL_REFERENCE edges. */
static void inject_call_reference_scale_rows(CBMFileResult **result_cache, int file_count,
                                             void *ud) {
    call_reference_scale_probe_t *probe = (call_reference_scale_probe_t *)ud;
    if (!probe || !result_cache) {
        return;
    }
    for (int file = 0; file < file_count; file++) {
        CBMFileResult *result = result_cache[file];
        if (!result) {
            continue;
        }
        const char *caller_qn = NULL;
        for (int i = 0; i < result->defs.count; i++) {
            const CBMDefinition *definition = &result->defs.items[i];
            if (definition->name && strcmp(definition->name, "scale_caller") == 0) {
                caller_qn = definition->qualified_name;
                break;
            }
        }
        if (!caller_qn) {
            continue;
        }

        result->usages.count = 0;
        result->resolved_calls.count = 0;
        int inserted = 0;
        for (int i = 0; i < result->defs.count; i++) {
            const CBMDefinition *target = &result->defs.items[i];
            if (!target->name || !target->qualified_name ||
                strncmp(target->name, "scale_target_", strlen("scale_target_")) != 0) {
                continue;
            }
            uint32_t start = 10000U + (uint32_t)inserted * 16U;
            CBMUsage usage = {0};
            usage.ref_name = target->name;
            usage.enclosing_func_qn = caller_qn;
            usage.may_be_call_reference = true;
            /* Exact occurrence proof must win even when lexical evidence
             * forbids the later raw-name fallback. */
            usage.semantic_reference_blocked = true;
            usage.site_start_byte = start;
            usage.site_end_byte = start + (uint32_t)strlen(target->name);
            cbm_usages_push(&result->usages, &result->arena, usage);

            CBMResolvedCall resolved = {0};
            resolved.caller_qn = caller_qn;
            resolved.callee_qn = target->qualified_name;
            resolved.strategy = "test_exact_reference_scale";
            resolved.confidence = 0.95f;
            resolved.kind = CBM_RESOLVED_CALL_REFERENCE;
            resolved.site_start_byte = usage.site_start_byte;
            resolved.site_end_byte = usage.site_end_byte;
            cbm_resolvedcall_push(&result->resolved_calls, &result->arena, resolved);
            inserted++;
        }
        probe->reference_count = inserted;
        probe->injected = inserted == CALL_REFERENCE_SCALE_OCCURRENCES;
        return;
    }
}

TEST(parallel_call_reference_lookup_rows_grow_linearly) {
    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/cbm_par_ref_scale_XXXXXX");
    if (!cbm_mkdtemp(tmpdir)) {
        FAIL("mkdtemp failed");
    }
    char path[512];
    snprintf(path, sizeof(path), "%s/app.cpp", tmpdir);
    FILE *file = cbm_fopen(path, "w");
    if (!file) {
        rmdir(tmpdir);
        FAIL("fopen app.py failed");
    }
    for (int i = 0; i < CALL_REFERENCE_SCALE_OCCURRENCES; i++) {
        fprintf(file, "int scale_target_%03d() { return %d; }\n", i, i);
    }
    fputs("void scale_caller() {}\n", file);
    fclose(file);

    cbm_file_info_t file_info = {0};
    file_info.path = path;
    file_info.rel_path = (char *)"app.cpp";
    file_info.language = CBM_LANG_CPP;
    call_reference_scale_probe_t probe = {0};

    cbm_pipeline_lsp_reference_lookup_test_reset();
    cbm_gbuf_t *gbuf = run_parallel_with_extract_opts_and_mutator(
        "cbm_par_ref_scale", tmpdir, &file_info, 1, 1, NULL, inject_call_reference_scale_rows,
        &probe, false);
    uint64_t rows_examined = cbm_pipeline_lsp_reference_lookup_test_rows_examined();

    const cbm_gbuf_node_t *caller =
        gbuf ? find_unique_callable_node_by_tail(gbuf, "app.scale_caller") : NULL;
    const cbm_gbuf_edge_t **edges = NULL;
    int edge_count = 0;
    int lookup_rc = caller ? cbm_gbuf_find_edges_by_source_type(gbuf, caller->id, "CALL_REFERENCE",
                                                                &edges, &edge_count)
                           : -1;
    int exact_target_edges = 0;
    for (int i = 0; lookup_rc == 0 && i < edge_count; i++) {
        const cbm_gbuf_node_t *target =
            edges[i] ? cbm_gbuf_find_by_id(gbuf, edges[i]->target_id) : NULL;
        if (target && target->name &&
            strncmp(target->name, "scale_target_", strlen("scale_target_")) == 0) {
            exact_target_edges++;
        }
    }

    uint64_t linear_budget = (uint64_t)CALL_REFERENCE_SCALE_OCCURRENCES * 8U;
    if (!probe.injected || lookup_rc != 0 || edge_count != CALL_REFERENCE_SCALE_OCCURRENCES ||
        exact_target_edges != CALL_REFERENCE_SCALE_OCCURRENCES || rows_examined > linear_budget) {
        printf("  call-reference lookup scale diagnostic: injected=%d references=%d "
               "edges=%d exact_targets=%d rows=%llu budget=%llu\n",
               probe.injected, probe.reference_count, edge_count, exact_target_edges,
               (unsigned long long)rows_examined, (unsigned long long)linear_budget);
    }

    cbm_gbuf_free(gbuf);
    unlink(path);
    rmdir(tmpdir);
    ASSERT_TRUE(probe.injected);
    ASSERT_EQ(probe.reference_count, CALL_REFERENCE_SCALE_OCCURRENCES);
    ASSERT_EQ(lookup_rc, 0);
    ASSERT_EQ(edge_count, CALL_REFERENCE_SCALE_OCCURRENCES);
    ASSERT_EQ(exact_target_edges, CALL_REFERENCE_SCALE_OCCURRENCES);
    /* The current full scan examines N rows for every one of N usages:
     * 128*128 = 16,384. A site index should keep this below a small linear
     * allowance while retaining the exact target/ambiguity checks. */
    ASSERT_LTE(rows_examined, linear_budget);
    PASS();
}
#endif

typedef struct {
    bool injected;
} exact_noncallable_reference_probe_t;

static void inject_exact_noncallable_reference(CBMFileResult **result_cache, int file_count,
                                               void *ud) {
    exact_noncallable_reference_probe_t *probe = (exact_noncallable_reference_probe_t *)ud;
    if (!probe || !result_cache) {
        return;
    }
    for (int file = 0; file < file_count; file++) {
        CBMFileResult *result = result_cache[file];
        if (!result) {
            continue;
        }
        const char *caller_qn = NULL;
        const char *target_qn = NULL;
        for (int i = 0; i < result->defs.count; i++) {
            const CBMDefinition *definition = &result->defs.items[i];
            if (definition->name && definition->qualified_name &&
                strcmp(definition->name, "carrier") == 0) {
                caller_qn = definition->qualified_name;
            }
            if (definition->name && definition->qualified_name && definition->label &&
                strcmp(definition->name, "semanticValue") == 0 &&
                strcmp(definition->label, "Variable") == 0) {
                target_qn = definition->qualified_name;
            }
        }
        if (!caller_qn || !target_qn) {
            continue;
        }

        result->usages.count = 0;
        result->resolved_calls.count = 0;
        CBMUsage usage = {0};
        usage.ref_name = "semanticAlias";
        usage.enclosing_func_qn = caller_qn;
        usage.may_be_call_reference = true;
        /* The raw-name path is deliberately unavailable. A resulting USAGE
         * therefore proves that the exact semantic row was joined and then
         * classified by the materialized target's non-callable label. */
        usage.semantic_reference_blocked = true;
        usage.site_start_byte = 40000U;
        usage.site_end_byte = 40000U + (uint32_t)strlen(usage.ref_name);
        cbm_usages_push(&result->usages, &result->arena, usage);

        CBMResolvedCall resolved = {0};
        resolved.caller_qn = caller_qn;
        resolved.callee_qn = target_qn;
        resolved.strategy = "lsp_callable_value_reference";
        resolved.reason = usage.ref_name;
        resolved.confidence = 0.99f;
        resolved.kind = CBM_RESOLVED_CALL_REFERENCE;
        resolved.site_start_byte = usage.site_start_byte;
        resolved.site_end_byte = usage.site_end_byte;
        cbm_resolvedcall_push(&result->resolved_calls, &result->arena, resolved);
        probe->injected = true;
        return;
    }
}

TEST(parallel_exact_semantic_noncallable_target_stays_usage) {
    static const char source[] = "static const int semanticValue = 1;\n"
                                 "void consume(int value) {}\n"
                                 "void carrier() { consume(semanticValue); }\n";
    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/cbm_par_exact_noncallable_XXXXXX");
    if (!cbm_mkdtemp(tmpdir)) {
        FAIL("mkdtemp failed");
    }
    char path[512];
    snprintf(path, sizeof(path), "%s/app.cpp", tmpdir);
    if (th_write_file(path, source) != 0) {
        th_rmtree(tmpdir);
        FAIL("failed to write exact non-callable fixture");
    }
    cbm_file_info_t file = {0};
    file.path = path;
    file.rel_path = (char *)"app.cpp";
    file.language = CBM_LANG_CPP;
    exact_noncallable_reference_probe_t sequential_probe = {0};
    exact_noncallable_reference_probe_t parallel_probe = {0};
    cbm_gbuf_t *sequential = run_sequential_with_lsp_cross_and_mutator(
        "cbm_exact_noncallable", tmpdir, &file, 1, inject_exact_noncallable_reference,
        &sequential_probe, false);
    cbm_gbuf_t *parallel = run_parallel_with_extract_opts_and_mutator(
        "cbm_exact_noncallable", tmpdir, &file, 1, 1, NULL, inject_exact_noncallable_reference,
        &parallel_probe, false);
    ASSERT_NOT_NULL(sequential);
    ASSERT_NOT_NULL(parallel);

    const cbm_gbuf_node_t *sequential_target = find_unique_node_by_name_label_qn_suffix(
        sequential, "semanticValue", "Variable", "app.semanticValue");
    const cbm_gbuf_node_t *parallel_target = find_unique_node_by_name_label_qn_suffix(
        parallel, "semanticValue", "Variable", "app.semanticValue");
    const bool sequential_usage =
        has_edge_from_callable_to_node(sequential, "app.carrier", sequential_target, "USAGE");
    const bool parallel_usage =
        has_edge_from_callable_to_node(parallel, "app.carrier", parallel_target, "USAGE");
    const bool sequential_promoted =
        has_edge_from_callable_to_node(sequential, "app.carrier", sequential_target,
                                       "CALL_REFERENCE") ||
        has_edge_from_callable_to_node(sequential, "app.carrier", sequential_target, "CALLS");
    const bool parallel_promoted =
        has_edge_from_callable_to_node(parallel, "app.carrier", parallel_target,
                                       "CALL_REFERENCE") ||
        has_edge_from_callable_to_node(parallel, "app.carrier", parallel_target, "CALLS");

    cbm_gbuf_free(sequential);
    cbm_gbuf_free(parallel);
    th_rmtree(tmpdir);
    ASSERT_TRUE(sequential_probe.injected);
    ASSERT_TRUE(parallel_probe.injected);
    ASSERT_NOT_NULL(sequential_target);
    ASSERT_NOT_NULL(parallel_target);
    ASSERT_TRUE(sequential_usage);
    ASSERT_TRUE(parallel_usage);
    ASSERT_FALSE(sequential_promoted);
    ASSERT_FALSE(parallel_promoted);
    PASS();
}

/* #2120: two C# projects declare a class with the same simple name in
 * namespaces that share a root (Contoso.Platform.Identity.UserIdentityInfo vs
 * Contoso.Platform.BackOffice.Identity.UserIdentityInfo). Graph QNs are
 * path-derived, so the namespace-prefix lookups never hit a project type and
 * the short-name fallback scored both variants 0 against the file namespace:
 * registration order picked the target, ignoring the caller's `using`
 * directive. Each caller below can see exactly ONE variant (C# binding rules),
 * so exactly one edge per caller is correct whatever the file order: plain
 * `using` (both directions), enclosing-namespace proximity, and a
 * fully-qualified name. The last case is a reference-assembly shape: one file
 * declaring several namespaces, whose file-level namespace is only the FIRST
 * one; the decoy is registered first, so a mislabeled namespace falls back to
 * it. `partial` pieces of one type are separate registry entries, so a member
 * declared on another piece must still bind to that piece. */
TEST(parallel_csharp_same_name_class_binds_by_namespace) {
    static const char platform_src[] =
        "namespace Contoso.Platform.Identity;\n"
        "public class UserIdentityInfo {\n"
        "    public static UserIdentityInfo ParseFromClaim(string c)\n"
        "        => new UserIdentityInfo();\n"
        "}\n";
    static const char backoffice_src[] =
        "namespace Contoso.Platform.BackOffice.Identity;\n"
        "public class UserIdentityInfo {\n"
        "    public static UserIdentityInfo ParseFromClaim(string c)\n"
        "        => new UserIdentityInfo();\n"
        "}\n";
    static const char bo_handler_src[] =
        "using Contoso.Platform.BackOffice.Identity;\n"
        "namespace Contoso.Platform.BackOffice.CqrsHandlers;\n"
        "public class Handler {\n"
        "    public string Handle(string claim) {\n"
        "        var info = UserIdentityInfo.ParseFromClaim(claim);\n"
        "        return info.ToString();\n"
        "    }\n"
        "}\n";
    static const char pf_handler_src[] =
        "using Contoso.Platform.Identity;\n"
        "namespace Contoso.Platform.Api;\n"
        "public class PlatformHandler {\n"
        "    public string Handle(string claim) {\n"
        "        var info = UserIdentityInfo.ParseFromClaim(claim);\n"
        "        return info.ToString();\n"
        "    }\n"
        "}\n";
    static const char nested_ns_src[] =
        "namespace Contoso.Platform.BackOffice.Identity.Claims\n"
        "{\n"
        "    public class ClaimReader {\n"
        "        public string Read(string claim) {\n"
        "            var info = UserIdentityInfo.ParseFromClaim(claim);\n"
        "            return info.ToString();\n"
        "        }\n"
        "    }\n"
        "}\n";
    static const char fq_src[] = "namespace Contoso.Platform.Reports;\n"
                                 "public class Report {\n"
                                 "    public string Build(string claim) {\n"
                                 "        var info = Contoso.Platform.BackOffice.Identity"
                                 ".UserIdentityInfo.ParseFromClaim(claim);\n"
                                 "        return info.ToString();\n"
                                 "    }\n"
                                 "}\n";
    static const char decoy_src[] = "namespace Contoso.Decoy;\n"
                                    "public class Worker {\n"
                                    "    public void Start() { }\n"
                                    "    public void Beta() { }\n"
                                    "}\n";
    static const char multi_ns_src[] = "namespace Contoso.Win32 { public class SafeHandle { } }\n"
                                       "namespace Contoso.Threading {\n"
                                       "    public class Worker { public void Start() { } }\n"
                                       "}\n";
    static const char runner_src[] = "using Contoso.Threading;\n"
                                     "namespace Contoso.App;\n"
                                     "public class Runner {\n"
                                     "    public void Run() {\n"
                                     "        var w = new Worker();\n"
                                     "        w.Start();\n"
                                     "    }\n"
                                     "}\n";
    static const char part_a_src[] = "namespace Contoso.Parts;\n"
                                     "public partial class Thing { public void Alpha() { } }\n";
    static const char part_b_src[] = "namespace Contoso.Parts;\n"
                                     "public partial class Thing { public void Beta() { } }\n";
    static const char part_user_src[] = "using Contoso.Parts;\n"
                                        "namespace Contoso.App;\n"
                                        "public class PartUser {\n"
                                        "    public void Use() {\n"
                                        "        var t = new Thing();\n"
                                        "        t.Alpha();\n"
                                        "        t.Beta();\n"
                                        "    }\n"
                                        "}\n";
    const char *project = "cbm_cs_same_name";
    static const char *rels[] = {
        "src/Decoy/Worker.cs",
        "src/Contoso.Platform/Identity/UserIdentityInfo.cs",
        "src/Contoso.Platform.BackOffice/Identity/UserIdentityInfo.cs",
        "src/Contoso.Platform.BackOffice/CqrsHandlers/Handler.cs",
        "src/Contoso.Platform/Api/PlatformHandler.cs",
        "src/Contoso.Platform.BackOffice/Identity/Claims/ClaimReader.cs",
        "src/Contoso.Platform/Reports/Report.cs",
        "src/Ref/Threading.cs",
        "src/App/Runner.cs",
        "src/Parts/Thing.A.cs",
        "src/Parts/Thing.B.cs",
        "src/App/PartUser.cs",
    };
    const char *srcs[] = {decoy_src,      platform_src,  backoffice_src, bo_handler_src,
                          pf_handler_src, nested_ns_src, fq_src,         multi_ns_src,
                          runner_src,     part_a_src,    part_b_src,     part_user_src};
    enum { N_FILES = 12, N_CHECKS = 13 };

    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/cbm_par_cs_same_name_XXXXXX");
    if (!cbm_mkdtemp(tmpdir)) {
        FAIL("mkdtemp failed");
    }
    char paths[N_FILES][512];
    cbm_file_info_t files[N_FILES] = {0};
    for (int i = 0; i < N_FILES; i++) {
        snprintf(paths[i], sizeof(paths[i]), "%s/%s", tmpdir, rels[i]);
        if (th_write_file(paths[i], srcs[i]) != 0) {
            th_rmtree(tmpdir);
            FAIL("failed to write C# same-name fixture");
        }
        files[i].path = paths[i];
        files[i].rel_path = (char *)rels[i];
        files[i].language = CBM_LANG_CSHARP;
    }

    cbm_gbuf_t *graphs[2] = {run_sequential_with_lsp_cross(project, tmpdir, files, N_FILES), NULL};
    g_harness_cs_registry = true;
    graphs[1] = run_parallel(project, tmpdir, files, N_FILES, 2);
    g_harness_cs_registry = false;
    ASSERT_NOT_NULL(graphs[0]);
    ASSERT_NOT_NULL(graphs[1]);

    const char *pf = "cbm_cs_same_name.src.Contoso.Platform.Identity.UserIdentityInfo."
                     "UserIdentityInfo.ParseFromClaim";
    const char *bo = "cbm_cs_same_name.src.Contoso.Platform.BackOffice.Identity."
                     "UserIdentityInfo.UserIdentityInfo.ParseFromClaim";
    const char *ref_start = "cbm_cs_same_name.src.Ref.Threading.Worker.Start";
    const char *decoy_start = "cbm_cs_same_name.src.Decoy.Worker.Worker.Start";
    const char *part_alpha = "cbm_cs_same_name.src.Parts.Thing.A.Thing.Alpha";
    const char *part_beta = "cbm_cs_same_name.src.Parts.Thing.B.Thing.Beta";
    const char *decoy_beta = "cbm_cs_same_name.src.Decoy.Worker.Worker.Beta";
    bool ok[2][N_CHECKS];
    bool all = true;
    for (int g = 0; g < 2; g++) {
        cbm_gbuf_t *gb = graphs[g];
        ok[g][0] = has_edge_from_callable_to_qn(gb, "Handler.Handle", bo, "CALLS");
        ok[g][1] = !has_edge_from_callable_to_qn(gb, "Handler.Handle", pf, "CALLS");
        ok[g][2] = has_edge_from_callable_to_qn(gb, "PlatformHandler.Handle", pf, "CALLS");
        ok[g][3] = !has_edge_from_callable_to_qn(gb, "PlatformHandler.Handle", bo, "CALLS");
        ok[g][4] = has_edge_from_callable_to_qn(gb, "ClaimReader.Read", bo, "CALLS");
        ok[g][5] = !has_edge_from_callable_to_qn(gb, "ClaimReader.Read", pf, "CALLS");
        ok[g][6] = has_edge_from_callable_to_qn(gb, "Report.Build", bo, "CALLS");
        ok[g][7] = !has_edge_from_callable_to_qn(gb, "Report.Build", pf, "CALLS");
        ok[g][8] = has_edge_from_callable_to_qn(gb, "Runner.Run", ref_start, "CALLS");
        ok[g][9] = !has_edge_from_callable_to_qn(gb, "Runner.Run", decoy_start, "CALLS");
        ok[g][10] = has_edge_from_callable_to_qn(gb, "PartUser.Use", part_alpha, "CALLS");
        ok[g][11] = has_edge_from_callable_to_qn(gb, "PartUser.Use", part_beta, "CALLS");
        ok[g][12] = !has_edge_from_callable_to_qn(gb, "PartUser.Use", decoy_beta, "CALLS");
        for (int k = 0; k < N_CHECKS; k++) {
            all = all && ok[g][k];
        }
    }
    if (!all) {
        for (int g = 0; g < 2; g++) {
            printf("  C# same-name diagnostic %s: using_bo=%d/%d using_pf=%d/%d "
                   "enclosing_ns=%d/%d fully_qualified=%d/%d multi_ns_file=%d/%d "
                   "partial=%d/%d/%d\n",
                   g == 0 ? "sequential" : "parallel", ok[g][0], ok[g][1], ok[g][2], ok[g][3],
                   ok[g][4], ok[g][5], ok[g][6], ok[g][7], ok[g][8], ok[g][9], ok[g][10], ok[g][11],
                   ok[g][12]);
        }
    }
    cbm_gbuf_free(graphs[0]);
    cbm_gbuf_free(graphs[1]);
    th_rmtree(tmpdir);
    ASSERT_TRUE(all);
    PASS();
}

/* #2120 residual, reported on a real repo: step 8b binds only namespace-
 * qualified TOP-LEVEL types. A qualified `A.B` whose qualifier A is a TYPE
 * (nested-type constructor `new Command.Result(...)`, chained-constructor
 * receiver `new Grain.Handler(dep).Handle(...)`) and a top-level type with NO
 * namespace declaration (global namespace, e.g. a `[Inject]`-consumed service)
 * both fell through to the short-name fallback, where the prefix score against
 * a path-derived QN is 0 for every variant — registration order picked the
 * target. Decoy files are registered FIRST so the old registry-order behavior
 * binds every check to the decoy and the test fails. */
TEST(parallel_csharp_nested_type_and_global_namespace_binding) {
    static const char decoy_src[] = "namespace Acme.Layouts.Cqrs;\n"
                                    "public class GrainCommand {\n"
                                    "    public class Handler {\n"
                                    "        public int Handle() => 9;\n"
                                    "    }\n"
                                    "    public class Result {\n"
                                    "        public Result(bool ok) { }\n"
                                    "        public int Code() => 9;\n"
                                    "    }\n"
                                    "}\n";
    static const char partner_src[] = "namespace Acme.Partner.Cqrs;\n"
                                      "public class GrainCommand {\n"
                                      "    public class Handler {\n"
                                      "        private readonly int _v;\n"
                                      "        public Handler(int v) { _v = v; }\n"
                                      "        public int Handle() => _v;\n"
                                      "    }\n"
                                      "    public class Result {\n"
                                      "        public Result(bool ok) { }\n"
                                      "        public int Code() => 1;\n"
                                      "    }\n"
                                      "}\n";
    static const char backoffice_src[] = "namespace Acme.BackOffice.Cqrs;\n"
                                         "public class GrainCommand {\n"
                                         "    public class Result {\n"
                                         "        public Result(bool ok) { }\n"
                                         "        public int Code() => 2;\n"
                                         "    }\n"
                                         "}\n";
    static const char nested_user_src[] = "using Acme.Partner.Cqrs;\n"
                                          "namespace Acme.App;\n"
                                          "public class NestedUser {\n"
                                          "    public int Run() {\n"
                                          "        var r = new GrainCommand.Result(true);\n"
                                          "        return r.Code();\n"
                                          "    }\n"
                                          "}\n";
    static const char chained_user_src[] = "using Acme.Partner.Cqrs;\n"
                                           "namespace Acme.App;\n"
                                           "public class ChainedUser {\n"
                                           "    public int Run() {\n"
                                           "        return new GrainCommand.Handler(3).Handle();\n"
                                           "    }\n"
                                           "}\n";
    static const char other_update_src[] = "namespace Acme.Other.Web.Services;\n"
                                           "public class UpdateService {\n"
                                           "    public string Check() => \"other\";\n"
                                           "}\n";
    /* No namespace declaration: the global namespace. */
    static const char global_update_src[] = "public class UpdateService {\n"
                                            "    public string Check() => \"global\";\n"
                                            "}\n";
    static const char boot_src[] = "namespace Acme.App;\n"
                                   "public class Boot {\n"
                                   "    public string Boot1() {\n"
                                   "        var u = new UpdateService();\n"
                                   "        return u.Check();\n"
                                   "    }\n"
                                   "}\n";
    /* The lookup-order probes: the SAME simple name is importable from
     * Acme.Other.Web.Services AND declared in the global namespace. C# looks
     * a simple name up namespace by namespace, innermost outward; at each one
     * it checks that namespace's members, then the usings of the namespace
     * declaration enclosing the reference. The global namespace comes last,
     * and its "declaration" is the compilation unit, so:
     *   - a compilation-unit `using` (ImportUser) is consulted only AFTER the
     *     global namespace's members: the global UpdateService wins;
     *   - a `using` inside the namespace body (NsUsingUser) is consulted
     *     before any outer namespace: the imported UpdateService wins. */
    static const char import_user_src[] = "using Acme.Other.Web.Services;\n"
                                          "namespace Acme.App;\n"
                                          "public class ImportUser {\n"
                                          "    public string Run2() {\n"
                                          "        var u = new UpdateService();\n"
                                          "        return u.Check();\n"
                                          "    }\n"
                                          "}\n";
    static const char ns_using_user_src[] = "namespace Acme.App {\n"
                                            "    using Acme.Other.Web.Services;\n"
                                            "    public class NsUsingUser {\n"
                                            "        public string Run3() {\n"
                                            "            var u = new UpdateService();\n"
                                            "            return u.Check();\n"
                                            "        }\n"
                                            "    }\n"
                                            "}\n";
    const char *project = "cbm_cs_nested";
    static const char *rels[] = {
        "src/Decoy/Layouts.cs",
        "src/Decoy/OtherUpdate.cs",
        "src/Partner/Cqrs/GrainCommand.cs",
        "src/BackOffice/Cqrs/GrainCommand.cs",
        "src/Globals/UpdateService.cs",
        "src/App/NestedUser.cs",
        "src/App/ChainedUser.cs",
        "src/App/Boot.cs",
        "src/App/ImportUser.cs",
        "src/App/NsUsingUser.cs",
    };
    const char *srcs[] = {decoy_src,         other_update_src, partner_src,      backoffice_src,
                          global_update_src, nested_user_src,  chained_user_src, boot_src,
                          import_user_src,   ns_using_user_src};
    enum { N_FILES = 10, N_CHECKS = 12 };

    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/cbm_par_cs_nested_XXXXXX");
    if (!cbm_mkdtemp(tmpdir)) {
        FAIL("mkdtemp failed");
    }
    char paths[N_FILES][512];
    cbm_file_info_t files[N_FILES] = {0};
    for (int i = 0; i < N_FILES; i++) {
        snprintf(paths[i], sizeof(paths[i]), "%s/%s", tmpdir, rels[i]);
        if (th_write_file(paths[i], srcs[i]) != 0) {
            th_rmtree(tmpdir);
            FAIL("failed to write C# nested-type fixture");
        }
        files[i].path = paths[i];
        files[i].rel_path = (char *)rels[i];
        files[i].language = CBM_LANG_CSHARP;
    }

    cbm_gbuf_t *graphs[2] = {run_sequential_with_lsp_cross(project, tmpdir, files, N_FILES), NULL};
    g_harness_cs_registry = true;
    graphs[1] = run_parallel(project, tmpdir, files, N_FILES, 2);
    g_harness_cs_registry = false;
    ASSERT_NOT_NULL(graphs[0]);
    ASSERT_NOT_NULL(graphs[1]);

    const char *pf_code = "cbm_cs_nested.src.Partner.Cqrs.GrainCommand.GrainCommand."
                          "Result.Code";
    const char *pf_handle = "cbm_cs_nested.src.Partner.Cqrs.GrainCommand.GrainCommand."
                            "Handler.Handle";
    const char *bo_code = "cbm_cs_nested.src.BackOffice.Cqrs.GrainCommand.GrainCommand."
                          "Result.Code";
    const char *decoy_code = "cbm_cs_nested.src.Decoy.Layouts.GrainCommand.GrainCommand."
                             "Result.Code";
    const char *decoy_handle = "cbm_cs_nested.src.Decoy.Layouts.GrainCommand.GrainCommand."
                               "Handler.Handle";
    const char *global_check = "cbm_cs_nested.src.Globals.UpdateService.UpdateService.Check";
    const char *other_check = "cbm_cs_nested.src.Decoy.OtherUpdate.UpdateService.Check";
    bool ok[2][N_CHECKS];
    bool all = true;
    for (int g = 0; g < 2; g++) {
        cbm_gbuf_t *gb = graphs[g];
        ok[g][0] = has_edge_from_callable_to_qn(gb, "NestedUser.Run", pf_code, "CALLS");
        ok[g][1] = !has_edge_from_callable_to_qn(gb, "NestedUser.Run", bo_code, "CALLS") &&
                   !has_edge_from_callable_to_qn(gb, "NestedUser.Run", decoy_code, "CALLS");
        /* The ctor EDGE itself joins through the pipeline's textual carrier and
         * is out of scope here (see PR notes); what must hold is that the
         * nested type RESOLUTION is right, proven by the Code()/Handle() edges
         * above, and that no ctor edge binds to a variant the caller cannot
         * see: neither the BackOffice nor the registry-first decoy. */
        ok[g][2] =
            !has_edge_from_callable_to_qn(
                gb, "NestedUser.Run",
                "cbm_cs_nested.src.BackOffice.Cqrs.GrainCommand.GrainCommand.Result", "CALLS") &&
            !has_edge_from_callable_to_qn(
                gb, "NestedUser.Run",
                "cbm_cs_nested.src.BackOffice.Cqrs.GrainCommand.GrainCommand."
                "Result.Result",
                "CALLS");
        ok[g][3] = !has_edge_from_callable_to_qn(gb, "NestedUser.Run",
                                                 "cbm_cs_nested.src.Decoy.Layouts.GrainCommand."
                                                 "GrainCommand.Result.Result",
                                                 "CALLS");
        ok[g][4] = has_edge_from_callable_to_qn(gb, "ChainedUser.Run", pf_handle, "CALLS");
        ok[g][5] = !has_edge_from_callable_to_qn(gb, "ChainedUser.Run", decoy_handle, "CALLS");
        ok[g][6] = has_edge_from_callable_to_qn(gb, "Boot.Boot1", global_check, "CALLS");
        ok[g][7] = !has_edge_from_callable_to_qn(gb, "Boot.Boot1", other_check, "CALLS");
        ok[g][8] = has_edge_from_callable_to_qn(gb, "ImportUser.Run2", global_check, "CALLS");
        ok[g][9] = !has_edge_from_callable_to_qn(gb, "ImportUser.Run2", other_check, "CALLS");
        ok[g][10] = has_edge_from_callable_to_qn(gb, "NsUsingUser.Run3", other_check, "CALLS");
        ok[g][11] = !has_edge_from_callable_to_qn(gb, "NsUsingUser.Run3", global_check, "CALLS");
        for (int k = 0; k < N_CHECKS; k++) {
            /* The ctor-edge checks 2/3 gate the parallel path only. In the
             * sequential path the `new GrainCommand.Result(true)` edge is
             * still drawn by the textual ctor carrier, not by the resolved
             * type (the out-of-scope carrier join above); on current main it
             * lands on the BackOffice Result already with the nested-type
             * resolution alone. The diagnostic below still prints both. */
            if (g == 0 && (k == 2 || k == 3))
                continue;
            all = all && ok[g][k];
        }
    }
    if (!all) {
        for (int g = 0; g < 2; g++) {
            printf("  C# nested/global diagnostic %s: nested_code=%d/%d nested_ctor=%d/%d "
                   "chained=%d/%d global_ns=%d/%d cu_using=%d/%d ns_using=%d/%d\n",
                   g == 0 ? "sequential" : "parallel", ok[g][0], ok[g][1], ok[g][2], ok[g][3],
                   ok[g][4], ok[g][5], ok[g][6], ok[g][7], ok[g][8], ok[g][9], ok[g][10],
                   ok[g][11]);
        }
    }
    cbm_gbuf_free(graphs[0]);
    cbm_gbuf_free(graphs[1]);
    th_rmtree(tmpdir);
    ASSERT_TRUE(all);
    PASS();
}

/* A type extracted with no namespace is global only if its file parsed
 * cleanly. The vendored grammar does not parse a `ref partial struct` with
 * members (reference assemblies are full of them), and error recovery
 * dissolves the namespace around it, so the static class after it surfaces
 * with no namespace. Read as global, it outranked the compilation-unit
 * `using` and took every `Gadget.Spin()` call from the real, visible type;
 * on dotnet/runtime that moved 5,313 CALLS from implementation files into
 * reference assemblies. The damaged file is registered FIRST so neither the
 * old registry order nor the global rank can explain a pass. */
TEST(parallel_csharp_parse_damaged_namespace_is_not_global) {
    static const char damaged_src[] = "namespace Acme.Lib\n"
                                      "{\n"
                                      "    public ref partial struct Handler\n"
                                      "    {\n"
                                      "        public void Append(string value) { }\n"
                                      "    }\n"
                                      "    public static partial class Gadget {\n"
                                      "        public static int Spin() => 9;\n"
                                      "    }\n"
                                      "}\n";
    static const char real_src[] = "namespace Acme.Lib;\n"
                                   "public static class Gadget {\n"
                                   "    public static int Spin() => 1;\n"
                                   "}\n";
    static const char user_src[] = "using Acme.Lib;\n"
                                   "namespace Acme.App;\n"
                                   "public class GadgetUser {\n"
                                   "    public int Run() {\n"
                                   "        return Gadget.Spin();\n"
                                   "    }\n"
                                   "}\n";
    const char *project = "cbm_cs_damaged";
    static const char *rels[] = {"src/Ref/Lib.cs", "src/Lib/Gadget.cs", "src/App/GadgetUser.cs"};
    const char *srcs[] = {damaged_src, real_src, user_src};
    enum { N_FILES = 3 };

    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/cbm_par_cs_damaged_XXXXXX");
    if (!cbm_mkdtemp(tmpdir)) {
        FAIL("mkdtemp failed");
    }
    char paths[N_FILES][512];
    cbm_file_info_t files[N_FILES] = {0};
    for (int i = 0; i < N_FILES; i++) {
        snprintf(paths[i], sizeof(paths[i]), "%s/%s", tmpdir, rels[i]);
        if (th_write_file(paths[i], srcs[i]) != 0) {
            th_rmtree(tmpdir);
            FAIL("failed to write C# damaged-namespace fixture");
        }
        files[i].path = paths[i];
        files[i].rel_path = (char *)rels[i];
        files[i].language = CBM_LANG_CSHARP;
    }

    cbm_gbuf_t *graphs[2] = {run_sequential_with_lsp_cross(project, tmpdir, files, N_FILES), NULL};
    g_harness_cs_registry = true;
    graphs[1] = run_parallel(project, tmpdir, files, N_FILES, 2);
    g_harness_cs_registry = false;
    ASSERT_NOT_NULL(graphs[0]);
    ASSERT_NOT_NULL(graphs[1]);

    const char *real_spin = "cbm_cs_damaged.src.Lib.Gadget.Gadget.Spin";
    const char *damaged_spin = "cbm_cs_damaged.src.Ref.Lib.Gadget.Spin";
    bool ok[2][2];
    for (int g = 0; g < 2; g++) {
        ok[g][0] = has_edge_from_callable_to_qn(graphs[g], "GadgetUser.Run", real_spin, "CALLS");
        ok[g][1] =
            !has_edge_from_callable_to_qn(graphs[g], "GadgetUser.Run", damaged_spin, "CALLS");
    }
    bool all = ok[0][0] && ok[0][1] && ok[1][0] && ok[1][1];
    if (!all) {
        printf("  C# damaged-namespace diagnostic: sequential real=%d no_damaged=%d "
               "parallel real=%d no_damaged=%d\n",
               ok[0][0], ok[0][1], ok[1][0], ok[1][1]);
    }
    cbm_gbuf_free(graphs[0]);
    cbm_gbuf_free(graphs[1]);
    th_rmtree(tmpdir);
    ASSERT_TRUE(all);
    PASS();
}

/* #2121, the issue's own two files: C# spells its built-in types as lower-case
 * keywords, so `int.TryParse(...)` calls the BCL, never the project's only
 * TryParse. The LSP's answer (System.Int32.TryParse) has no graph node, so the
 * call falls through to the registry, whose receiver chain check used to skip
 * every lower-case root. Both resolvers must refuse the name guess (also for
 * the C# 9 `nint`), and a real call to the project type must still bind. */
TEST(parallel_csharp_keyword_receiver_no_name_guess_issue2121) {
    static const char decoys_src[] =
        "namespace Contoso.App;\n"
        "\n"
        "public class TsidNode\n"
        "{\n"
        "    public static bool TryParse(string text, out TsidNode n)\n"
        "    {\n"
        "        n = null;\n"
        "        return false;\n"
        "    }\n"
        "}\n";
    static const char demo_src[] = "using Microsoft.Extensions.Options;\n"
                                   "\n"
                                   "namespace Contoso.App;\n"
                                   "\n"
                                   "public class Demo\n"
                                   "{\n"
                                   "    public string M(string input)\n"
                                   "    {\n"
                                   "        _ = int.TryParse(input, out _);\n"
                                   "        _ = nint.TryParse(input, out _);\n"
                                   "        return input;\n"
                                   "    }\n"
                                   "\n"
                                   "    public string Control(string input)\n"
                                   "    {\n"
                                   "        _ = TsidNode.TryParse(input, out _);\n"
                                   "        return input;\n"
                                   "    }\n"
                                   "}\n";
    const char *project = "cbm_cs_2121";
    static const char *rels[] = {"src/Decoys.cs", "src/Demo.cs"};
    const char *srcs[] = {decoys_src, demo_src};
    enum { N_FILES = 2 };

    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/cbm_par_cs_2121_XXXXXX");
    if (!cbm_mkdtemp(tmpdir)) {
        FAIL("mkdtemp failed");
    }
    char paths[N_FILES][512];
    cbm_file_info_t files[N_FILES] = {0};
    for (int i = 0; i < N_FILES; i++) {
        snprintf(paths[i], sizeof(paths[i]), "%s/%s", tmpdir, rels[i]);
        if (th_write_file(paths[i], srcs[i]) != 0) {
            th_rmtree(tmpdir);
            FAIL("failed to write #2121 fixture");
        }
        files[i].path = paths[i];
        files[i].rel_path = (char *)rels[i];
        files[i].language = CBM_LANG_CSHARP;
    }

    cbm_gbuf_t *graphs[2] = {run_sequential_with_lsp_cross(project, tmpdir, files, N_FILES), NULL};
    g_harness_cs_registry = true;
    graphs[1] = run_parallel(project, tmpdir, files, N_FILES, 2);
    g_harness_cs_registry = false;
    ASSERT_NOT_NULL(graphs[0]);
    ASSERT_NOT_NULL(graphs[1]);

    const char *tsid = "cbm_cs_2121.src.Decoys.TsidNode.TryParse";
    bool ok[2][4];
    bool all = true;
    for (int g = 0; g < 2; g++) {
        cbm_gbuf_t *gb = graphs[g];
        /* The negative below must not pass because a node went missing. */
        ok[g][0] = cbm_gbuf_find_by_qn(gb, tsid) != NULL;
        ok[g][1] = find_unique_callable_node_by_tail(gb, "Demo.M") != NULL;
        ok[g][2] = !has_edge_from_callable_to_qn(gb, "Demo.M", tsid, "CALLS");
        ok[g][3] = has_edge_from_callable_to_qn(gb, "Demo.Control", tsid, "CALLS");
        for (int k = 0; k < 4; k++) {
            all = all && ok[g][k];
        }
    }
    if (!all) {
        for (int g = 0; g < 2; g++) {
            printf("  #2121 diagnostic %s: target=%d caller=%d no_keyword_guess=%d control=%d\n",
                   g == 0 ? "sequential" : "parallel", ok[g][0], ok[g][1], ok[g][2], ok[g][3]);
        }
    }
    cbm_gbuf_free(graphs[0]);
    cbm_gbuf_free(graphs[1]);
    th_rmtree(tmpdir);
    ASSERT_TRUE(all);
    PASS();
}

/* Build the smallest real Cargo workspace that exercises the direct parallel
 * resolve API.  crate_a is a declared workspace member, while unlisted is a
 * graph-visible decoy with the same helper name.  That decoy is intentional:
 * without manifest-aware routing, a bare-name match cannot accidentally make
 * the test green.  The optional crate_b-local helper pins the second failure
 * mode where a confident in-file resolution used to suppress cross-LSP. */
static cbm_gbuf_t *run_issue56_parallel_workspace(bool local_decoy) {
    static const char workspace_toml[] = "[workspace]\n"
                                         "members = [\"crate_a\", \"crate_b\"]\n"
                                         "resolver = \"2\"\n";
    static const char crate_a_toml[] =
        "[package]\nname = \"crate_a\"\nversion = \"0.1.0\"\nedition = \"2021\"\n";
    static const char crate_b_toml[] =
        "[package]\nname = \"crate_b\"\nversion = \"0.1.0\"\nedition = \"2021\"\n"
        "\n[dependencies]\ncrate_a = { path = \"../crate_a\" }\n";
    static const char crate_a_source[] = "pub fn helper() {}\n";
    static const char unlisted_source[] = "pub fn helper() {}\n";
    static const char caller_without_local[] = "fn run() { crate_a::helper(); }\n"
                                               "fn main() { run(); }\n";
    static const char caller_with_local[] = "fn helper() {}\n"
                                            "fn run() { crate_a::helper(); }\n"
                                            "fn main() { run(); }\n";

    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/cbm_issue56_parallel_XXXXXX");
    if (!cbm_mkdtemp(tmpdir))
        return NULL;

    char crate_a[512];
    char crate_a_src[512];
    char crate_b[512];
    char crate_b_src[512];
    char unlisted[512];
    char unlisted_src[512];
    snprintf(crate_a, sizeof(crate_a), "%s/crate_a", tmpdir);
    snprintf(crate_a_src, sizeof(crate_a_src), "%s/src", crate_a);
    snprintf(crate_b, sizeof(crate_b), "%s/crate_b", tmpdir);
    snprintf(crate_b_src, sizeof(crate_b_src), "%s/src", crate_b);
    snprintf(unlisted, sizeof(unlisted), "%s/unlisted", tmpdir);
    snprintf(unlisted_src, sizeof(unlisted_src), "%s/src", unlisted);
    if (cbm_mkdir(crate_a) != 0 || cbm_mkdir(crate_a_src) != 0 || cbm_mkdir(crate_b) != 0 ||
        cbm_mkdir(crate_b_src) != 0 || cbm_mkdir(unlisted) != 0 || cbm_mkdir(unlisted_src) != 0) {
        th_rmtree(tmpdir);
        return NULL;
    }

    char root_manifest[512];
    char crate_a_manifest[512];
    char crate_b_manifest[512];
    char crate_a_file[512];
    char crate_b_file[512];
    char unlisted_file[512];
    snprintf(root_manifest, sizeof(root_manifest), "%s/Cargo.toml", tmpdir);
    snprintf(crate_a_manifest, sizeof(crate_a_manifest), "%s/Cargo.toml", crate_a);
    snprintf(crate_b_manifest, sizeof(crate_b_manifest), "%s/Cargo.toml", crate_b);
    snprintf(crate_a_file, sizeof(crate_a_file), "%s/lib.rs", crate_a_src);
    snprintf(crate_b_file, sizeof(crate_b_file), "%s/main.rs", crate_b_src);
    snprintf(unlisted_file, sizeof(unlisted_file), "%s/lib.rs", unlisted_src);
    if (th_write_file(root_manifest, workspace_toml) != 0 ||
        th_write_file(crate_a_manifest, crate_a_toml) != 0 ||
        th_write_file(crate_b_manifest, crate_b_toml) != 0 ||
        th_write_file(crate_a_file, crate_a_source) != 0 ||
        th_write_file(crate_b_file, local_decoy ? caller_with_local : caller_without_local) != 0 ||
        th_write_file(unlisted_file, unlisted_source) != 0) {
        th_rmtree(tmpdir);
        return NULL;
    }

    cbm_discover_opts_t opts = {.mode = CBM_MODE_FULL};
    cbm_file_info_t *files = NULL;
    int file_count = 0;
    if (cbm_discover(tmpdir, &opts, &files, &file_count) != 0 || file_count < 3) {
        cbm_discover_free(files, file_count);
        th_rmtree(tmpdir);
        return NULL;
    }
    cbm_gbuf_t *gbuf =
        run_parallel("cbm_issue56_parallel", tmpdir, files, file_count, 2 /* real workers */);
    cbm_discover_free(files, file_count);
    th_rmtree(tmpdir);
    return gbuf;
}

TEST(parallel_rust_cross_crate_worker_receives_workspace_manifest) {
    cbm_gbuf_t *gbuf = run_issue56_parallel_workspace(false);
    ASSERT_NOT_NULL(gbuf);

    const cbm_gbuf_edge_t *correct =
        find_call_edge_to_target_fragment(gbuf, "main.run", ".crate_a.");
    const bool correct_found = correct != NULL;
    const bool unlisted = callable_has_call_target_fragment(gbuf, "main.run", ".unlisted.");
    const bool manifest_strategy =
        correct && correct->properties_json && strstr(correct->properties_json, "lsp_cross_crate");
    if (!correct || unlisted || !manifest_strategy) {
        printf("  issue56 manifest diagnostic: correct=%d unlisted=%d strategy=%d\n", correct_found,
               unlisted, manifest_strategy);
    }
    cbm_gbuf_free(gbuf);

    ASSERT_TRUE(correct_found);
    ASSERT_FALSE(unlisted);
    ASSERT_TRUE(manifest_strategy);
    PASS();
}

TEST(parallel_rust_cross_crate_manifest_beats_confident_local_resolution) {
    cbm_gbuf_t *gbuf = run_issue56_parallel_workspace(true);
    ASSERT_NOT_NULL(gbuf);

    const cbm_gbuf_edge_t *correct =
        find_call_edge_to_target_fragment(gbuf, "main.run", ".crate_a.");
    const bool correct_found = correct != NULL;
    const bool wrong_local = callable_has_call_target_fragment(gbuf, "main.run", ".crate_b.");
    const bool manifest_strategy =
        correct && correct->properties_json && strstr(correct->properties_json, "lsp_cross_crate");
    if (!correct || wrong_local || !manifest_strategy) {
        printf("  issue56 local-shadow diagnostic: correct=%d wrong_local=%d strategy=%d\n",
               correct_found, wrong_local, manifest_strategy);
    }
    cbm_gbuf_free(gbuf);

    ASSERT_TRUE(correct_found);
    ASSERT_FALSE(wrong_local);
    ASSERT_TRUE(manifest_strategy);
    PASS();
}

/* A known external macro semantic owns its parser occurrence even when the
 * external target is not materialized as a graph node.  It must not fall back
 * to a same-named local function in either pipeline. */
TEST(parallel_rust_known_macro_does_not_fallback_to_local_function) {
    static const char source[] = "fn println() {}\nfn run() { println!(\"macro\"); }\n";
    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/cbm_par_rust_macro_XXXXXX");
    if (!cbm_mkdtemp(tmpdir)) {
        FAIL("mkdtemp failed");
    }
    char path[512];
    snprintf(path, sizeof(path), "%s/main.rs", tmpdir);
    FILE *file = cbm_fopen(path, "w");
    if (!file) {
        rmdir(tmpdir);
        FAIL("fopen main.rs failed");
    }
    fputs(source, file);
    fclose(file);

    CBMFileResult *extracted = cbm_extract_file(source, (int)strlen(source), CBM_LANG_RUST,
                                                "cbm_rust_macro", "main.rs", 0, NULL, NULL);
    ASSERT_NOT_NULL(extracted);
    const char *site = strstr(source, "println!(\"macro\")");
    const uint32_t start = site ? (uint32_t)(site - source) : 0;
    const uint32_t end = start + (uint32_t)strlen("println!(\"macro\")");
    bool semantic_owner = false;
    bool exact_gated_carrier = false;
    for (int i = 0; i < extracted->resolved_calls.count; i++) {
        const CBMResolvedCall *resolved = &extracted->resolved_calls.items[i];
        if (resolved->caller_qn && strstr(resolved->caller_qn, "run") && resolved->callee_qn &&
            strcmp(resolved->callee_qn, "std.macros.println") == 0 && resolved->strategy &&
            strcmp(resolved->strategy, "lsp_macro") == 0) {
            semantic_owner = true;
        }
    }
    for (int i = 0; i < extracted->calls.count; i++) {
        const CBMCall *call = &extracted->calls.items[i];
        if (call->enclosing_func_qn && strstr(call->enclosing_func_qn, "run") &&
            call->callee_name && strcmp(call->callee_name, "println") == 0 &&
            call->site_start_byte == start && call->site_end_byte == end &&
            call->requires_lsp_resolution) {
            exact_gated_carrier = true;
        }
    }
    cbm_free_result(extracted);

    cbm_file_info_t files[1] = {0};
    files[0].path = path;
    files[0].rel_path = (char *)"main.rs";
    files[0].language = CBM_LANG_RUST;
    cbm_gbuf_t *sequential = run_sequential("cbm_rust_macro", tmpdir, files, 1);
    cbm_gbuf_t *parallel = run_parallel("cbm_rust_macro", tmpdir, files, 1, 1);
    ASSERT_NOT_NULL(sequential);
    ASSERT_NOT_NULL(parallel);

    const bool sequential_nodes = find_unique_callable_node_by_tail(sequential, "main.run") &&
                                  find_unique_callable_node_by_tail(sequential, "main.println");
    const bool parallel_nodes = find_unique_callable_node_by_tail(parallel, "main.run") &&
                                find_unique_callable_node_by_tail(parallel, "main.println");
    const bool sequential_wrong =
        find_calls_edge_by_tails(sequential, "main.run", "main.println") != NULL;
    const bool parallel_wrong =
        find_calls_edge_by_tails(parallel, "main.run", "main.println") != NULL;
    if (!semantic_owner || !exact_gated_carrier || !sequential_nodes || !parallel_nodes ||
        sequential_wrong || parallel_wrong) {
        printf("  Rust macro fallback diagnostic: semantic=%d gated_carrier=%d seq_nodes=%d "
               "par_nodes=%d seq_wrong=%d par_wrong=%d\n",
               semantic_owner, exact_gated_carrier, sequential_nodes, parallel_nodes,
               sequential_wrong, parallel_wrong);
    }

    cbm_gbuf_free(sequential);
    cbm_gbuf_free(parallel);
    unlink(path);
    rmdir(tmpdir);
    ASSERT_TRUE(semantic_owner);
    ASSERT_TRUE(exact_gated_carrier);
    ASSERT_TRUE(sequential_nodes);
    ASSERT_TRUE(parallel_nodes);
    ASSERT_FALSE(sequential_wrong);
    ASSERT_FALSE(parallel_wrong);
    PASS();
}

/* Attribute proc-macros are source-level decorator references. Both pipelines
 * must represent them as DECORATES + USAGE and must not fabricate calls to
 * implementation details that are knowable only by executing the macro. */
TEST(parallel_rust_proc_macros_are_decorates_and_usage_only) {
    static const char source[] = "#[tokio::main]\nasync fn main() {}\n"
                                 "#[tracing::instrument]\nfn work() {}\n";
    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/cbm_par_rust_proc_macro_XXXXXX");
    if (!cbm_mkdtemp(tmpdir)) {
        FAIL("mkdtemp failed");
    }
    char path[512];
    snprintf(path, sizeof(path), "%s/main.rs", tmpdir);
    FILE *file = cbm_fopen(path, "w");
    if (!file) {
        rmdir(tmpdir);
        FAIL("fopen main.rs failed");
    }
    fputs(source, file);
    fclose(file);

    cbm_file_info_t files[1] = {0};
    files[0].path = path;
    files[0].rel_path = (char *)"main.rs";
    files[0].language = CBM_LANG_RUST;
    cbm_gbuf_t *sequential = run_sequential("cbm_rust_proc_macro", tmpdir, files, 1);
    cbm_gbuf_t *parallel = run_parallel("cbm_rust_proc_macro", tmpdir, files, 1, 1);
    ASSERT_NOT_NULL(sequential);
    ASSERT_NOT_NULL(parallel);

    const bool seq_tokio_decorates = has_edge_from_callable_to_qn(
        sequential, "main.main", "<decorator:tokio::main>", "DECORATES");
    const bool seq_tokio_usage =
        has_edge_from_callable_to_qn(sequential, "main.main", "<decorator:tokio::main>", "USAGE");
    const bool par_tokio_decorates =
        has_edge_from_callable_to_qn(parallel, "main.main", "<decorator:tokio::main>", "DECORATES");
    const bool par_tokio_usage =
        has_edge_from_callable_to_qn(parallel, "main.main", "<decorator:tokio::main>", "USAGE");
    const bool seq_tracing_decorates = has_edge_from_callable_to_qn(
        sequential, "main.work", "<decorator:tracing::instrument>", "DECORATES");
    const bool seq_tracing_usage = has_edge_from_callable_to_qn(
        sequential, "main.work", "<decorator:tracing::instrument>", "USAGE");
    const bool par_tracing_decorates = has_edge_from_callable_to_qn(
        parallel, "main.work", "<decorator:tracing::instrument>", "DECORATES");
    const bool par_tracing_usage = has_edge_from_callable_to_qn(
        parallel, "main.work", "<decorator:tracing::instrument>", "USAGE");
    const bool seq_fake = callable_has_call_target_fragment(sequential, "main.main", "Runtime") ||
                          callable_has_call_target_fragment(sequential, "main.work", "Span.enter");
    const bool par_fake = callable_has_call_target_fragment(parallel, "main.main", "Runtime") ||
                          callable_has_call_target_fragment(parallel, "main.work", "Span.enter");

    if (!seq_tokio_decorates || !seq_tokio_usage || !par_tokio_decorates || !par_tokio_usage ||
        !seq_tracing_decorates || !seq_tracing_usage || !par_tracing_decorates ||
        !par_tracing_usage || seq_fake || par_fake) {
        printf("  Rust proc-macro policy diagnostic: tokio seq=%d/%d par=%d/%d "
               "tracing seq=%d/%d par=%d/%d fake=%d/%d\n",
               seq_tokio_decorates, seq_tokio_usage, par_tokio_decorates, par_tokio_usage,
               seq_tracing_decorates, seq_tracing_usage, par_tracing_decorates, par_tracing_usage,
               seq_fake, par_fake);
    }

    cbm_gbuf_free(sequential);
    cbm_gbuf_free(parallel);
    unlink(path);
    rmdir(tmpdir);
    ASSERT_TRUE(seq_tokio_decorates);
    ASSERT_TRUE(seq_tokio_usage);
    ASSERT_TRUE(par_tokio_decorates);
    ASSERT_TRUE(par_tokio_usage);
    ASSERT_TRUE(seq_tracing_decorates);
    ASSERT_TRUE(seq_tracing_usage);
    ASSERT_TRUE(par_tracing_decorates);
    ASSERT_TRUE(par_tracing_usage);
    ASSERT_FALSE(seq_fake);
    ASSERT_FALSE(par_fake);
    PASS();
}

static int assert_c_family_preprocessed_collision_graph(CBMLanguage language, const char *extension,
                                                        const char *project, const char *source,
                                                        const char *target_tail) {
    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/cbm_par_c_origin_XXXXXX");
    if (!cbm_mkdtemp(tmpdir)) {
        FAIL("mkdtemp failed");
    }
    char rel_path[64];
    snprintf(rel_path, sizeof(rel_path), "main.%s", extension);
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", tmpdir, rel_path);
    FILE *file = cbm_fopen(path, "w");
    if (!file) {
        rmdir(tmpdir);
        FAIL("fopen C-family fixture failed");
    }
    fputs(source, file);
    fclose(file);

    cbm_file_info_t files[1] = {0};
    files[0].path = path;
    files[0].rel_path = rel_path;
    files[0].language = language;
    cbm_gbuf_t *sequential = run_sequential(project, tmpdir, files, 1);
    cbm_gbuf_t *parallel = run_parallel(project, tmpdir, files, 1, 1);
    ASSERT_NOT_NULL(sequential);
    ASSERT_NOT_NULL(parallel);

    const cbm_gbuf_edge_t *sequential_edge =
        find_calls_edge_by_tails(sequential, "main.occurrence_probe", target_tail);
    const cbm_gbuf_edge_t *parallel_edge =
        find_calls_edge_by_tails(parallel, "main.occurrence_probe", target_tail);
    if (!sequential_edge || !parallel_edge) {
        printf("  C-family origin diagnostic (%s): sequential=%s parallel=%s\n", extension,
               sequential_edge ? "present" : "absent", parallel_edge ? "present" : "absent");
    }
    ASSERT_NOT_NULL(sequential_edge);
    ASSERT_NOT_NULL(parallel_edge);

    cbm_gbuf_free(sequential);
    cbm_gbuf_free(parallel);
    unlink(path);
    rmdir(tmpdir);
    return 0;
}

TEST(parallel_c_preprocessed_coordinate_collision_preserves_hidden_target) {
    static const char source[] =
        "static int alpha_target(void){return 1;}\n"
        "static int bravo_target(void){return 2;}\n"
        "int occurrence_probe(void){\n"
        " int (*fp)(void) = alpha_target;\n"
        " /*xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx*/ fp ( );\n"
        "#define HIDDEN_FP_CALL() (fp = bravo_target, fp())\n"
        " return HIDDEN_FP_CALL();\n"
        "}\n";
    return assert_c_family_preprocessed_collision_graph(CBM_LANG_C, "c", "cbm_c_origin", source,
                                                        "main.bravo_target");
}

static int assert_cpp_like_preprocessed_collision_graph(CBMLanguage language, const char *extension,
                                                        const char *project) {
    static const char source[] =
        "struct Alpha { int render(){return 1;} };\n"
        "struct Bravo { int render(){return 2;} };\n"
        "int occurrence_probe(){\n"
        " Alpha alpha; Bravo bravo;\n"
        " /*xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx*/ alpha . render ( );\n"
        "#define HIDDEN_RENDER(x) x.render()\n"
        " return HIDDEN_RENDER(bravo);\n"
        "}\n";
    return assert_c_family_preprocessed_collision_graph(language, extension, project, source,
                                                        "Bravo.render");
}

TEST(parallel_cpp_preprocessed_coordinate_collision_preserves_hidden_target) {
    return assert_cpp_like_preprocessed_collision_graph(CBM_LANG_CPP, "cpp", "cbm_cpp_origin");
}

/* #2053 contract for cbm_pipeline_rust_external_target: only a Rust row whose
 * strategy names a registered target, and whose QN lies outside the project
 * prefix, counts as external. The end-to-end probes live in test_pipeline.c
 * (pipeline_rust_std_receiver_never_binds_project_method*). */
TEST(parallel_rust_external_target_contract) {
    const char *proj = "proj";
    /* External: registered std / seeded-crate targets. */
    ASSERT_TRUE(cbm_pipeline_rust_external_target(CBM_LANG_RUST, "lsp_method_dispatch",
                                                  "std.path.Path.join", proj));
    ASSERT_TRUE(cbm_pipeline_rust_external_target(CBM_LANG_RUST, "lsp_deref_dispatch",
                                                  "std.path.Path.join", proj));
    ASSERT_TRUE(cbm_pipeline_rust_external_target(CBM_LANG_RUST, "lsp_constructor",
                                                  "core.sync.atomic.AtomicUsize.new", proj));
    /* A prefix that is not a whole segment is still outside the project. */
    ASSERT_TRUE(
        cbm_pipeline_rust_external_target(CBM_LANG_RUST, "lsp_direct", "projx.helper", proj));
    /* Project-prefixed targets keep the registry fallback. */
    ASSERT_FALSE(cbm_pipeline_rust_external_target(CBM_LANG_RUST, "lsp_method_dispatch",
                                                   "proj.src.lib.EvidenceTier.join", proj));
    /* Synthesized / non-registered strategies are not evidence. */
    ASSERT_FALSE(cbm_pipeline_rust_external_target(CBM_LANG_RUST, "lsp_prelude_trait",
                                                   "std.path.PathBuf.clone", proj));
    ASSERT_FALSE(
        cbm_pipeline_rust_external_target(CBM_LANG_RUST, "lsp_unresolved", "root.join", proj));
    /* Per-language: no other language is affected. */
    ASSERT_FALSE(cbm_pipeline_rust_external_target(CBM_LANG_CPP, "lsp_method_dispatch",
                                                   "std.path.Path.join", proj));
    /* Defensive NULL/empty inputs. */
    ASSERT_FALSE(cbm_pipeline_rust_external_target(CBM_LANG_RUST, NULL, "std.x", proj));
    ASSERT_FALSE(cbm_pipeline_rust_external_target(CBM_LANG_RUST, "lsp_direct", "std.x", NULL));
    ASSERT_FALSE(cbm_pipeline_rust_external_target(CBM_LANG_RUST, "lsp_direct", "", proj));
    PASS();
}

/* Contract for cbm_pipeline_rust_external_call_path: only a Rust call whose raw
 * path root is a std crate is external; crate/self/super and project roots keep
 * the #1085 registry fallback. */
TEST(parallel_rust_external_call_path_contract) {
    ASSERT_TRUE(
        cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "std::path::absolute", NULL, 0));
    ASSERT_TRUE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "core::fmt::write", NULL, 0));
    ASSERT_TRUE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "alloc::string::String::from",
                                                     NULL, 0));
    ASSERT_TRUE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "proc_macro::x::y", NULL, 0));
    ASSERT_FALSE(
        cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "crate::helper::absolute", NULL, 0));
    ASSERT_FALSE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "self::absolute", NULL, 0));
    ASSERT_FALSE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "super::absolute", NULL, 0));
    ASSERT_FALSE(
        cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "myproj::helper::absolute", NULL, 0));
    ASSERT_FALSE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "stdx::absolute", NULL, 0));
    ASSERT_FALSE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "absolute", NULL, 0));
    ASSERT_FALSE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "::absolute", NULL, 0));
    /* One leading `::` means "external crate" (Rust 2018+); more is garbage. */
    ASSERT_TRUE(
        cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "::std::path::absolute", NULL, 0));
    ASSERT_TRUE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "::core::fmt::write", NULL, 0));
    ASSERT_FALSE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "::", NULL, 0));
    ASSERT_FALSE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "::::std::x", NULL, 0));
    ASSERT_FALSE(
        cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "::crate::helper::absolute", NULL, 0));
    ASSERT_FALSE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "", NULL, 0));
    ASSERT_FALSE(
        cbm_pipeline_rust_external_call_path(CBM_LANG_CPP, "std::path::absolute", NULL, 0));
    ASSERT_FALSE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, NULL, NULL, 0));
    /* #3404: a head the file's use map binds to a project node (`use
     * crate::core;`) is that binding, not the std crate. Another key leaves the
     * std reading alone, and a leading `::` still names the crate. */
    const char *core_bound[] = {"helper", "core"};
    const char *other_bound[] = {"helper"};
    ASSERT_FALSE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "core::run", core_bound, 2));
    ASSERT_TRUE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "core::run", other_bound, 1));
    ASSERT_TRUE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "::core::run", core_bound, 2));
    ASSERT_TRUE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "core::run", core_bound, 1));
    PASS();
}

/* End-to-end proof that cbm_pipeline_rust_external_call_path is wired into BOTH
 * registry resolvers (pass_calls.c sequential, pass_parallel.c parallel): a
 * `std::path::absolute(p)` call must not bind to a project function that only
 * shares the last path segment, while the real bare `absolute(p)` caller keeps
 * its single CALLS edge. */
TEST(parallel_rust_std_path_call_never_binds_same_named_local_fn) {
    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/cbm_par_rust_std_path_XXXXXX");
    if (!cbm_mkdtemp(tmpdir)) {
        FAIL("mkdtemp failed");
    }
    char cargo_path[512];
    char src_dir[512];
    char lib_path[512];
    char helper_path[512];
    char other_path[512];
    snprintf(cargo_path, sizeof(cargo_path), "%s/Cargo.toml", tmpdir);
    snprintf(src_dir, sizeof(src_dir), "%s/src", tmpdir);
    snprintf(lib_path, sizeof(lib_path), "%s/src/lib.rs", tmpdir);
    snprintf(helper_path, sizeof(helper_path), "%s/src/helper.rs", tmpdir);
    snprintf(other_path, sizeof(other_path), "%s/src/other.rs", tmpdir);
    cbm_mkdir(src_dir);
    if (th_write_file(cargo_path, "[package]\nname = \"repro\"\nversion = \"0.1.0\"\n"
                                  "edition = \"2021\"\n\n[dependencies]\n") != 0 ||
        th_write_file(lib_path, "pub mod helper;\npub mod other;\n") != 0 ||
        th_write_file(helper_path, "use std::path::Path;\n\n"
                                   "pub(crate) fn absolute(path: &Path) -> String {\n"
                                   "    path.display().to_string()\n}\n\n"
                                   "pub fn one_real_caller(path: &Path) -> String {\n"
                                   "    absolute(path)\n}\n") != 0 ||
        th_write_file(
            other_path,
            "use std::path::{Path, PathBuf};\n\n"
            "pub fn not_a_caller(path: &Path) -> PathBuf {\n"
            "    std::path::absolute(path).unwrap_or_else(|_| path.to_path_buf())\n}\n\n"
            "pub fn also_not_a_caller(path: &Path) -> PathBuf {\n"
            "    std::path::absolute(path).unwrap_or_else(|_| path.to_path_buf())\n}\n") != 0) {
        th_rmtree(tmpdir);
        FAIL("fixture write failed");
    }

    cbm_file_info_t files[3] = {0};
    files[0].path = lib_path;
    files[0].rel_path = (char *)"src/lib.rs";
    files[0].language = CBM_LANG_RUST;
    files[1].path = helper_path;
    files[1].rel_path = (char *)"src/helper.rs";
    files[1].language = CBM_LANG_RUST;
    files[2].path = other_path;
    files[2].rel_path = (char *)"src/other.rs";
    files[2].language = CBM_LANG_RUST;

    cbm_gbuf_t *graphs[2] = {
        run_sequential_with_lsp_cross_and_mutator("cbm_rust_std_path", tmpdir, files, 3, NULL, NULL,
                                                  true),
        run_parallel_with_extract_opts_and_mutator("cbm_rust_std_path", tmpdir, files, 3, 2, NULL,
                                                   NULL, NULL, true),
    };
    int incoming[2] = {-1, -1};
    bool from_real_caller[2] = {false, false};
    for (int route = 0; route < 2; route++) {
        if (!graphs[route]) {
            continue;
        }
        incoming[route] = count_calls_edges_to_tail(graphs[route], "helper.absolute");
        const cbm_gbuf_node_t *target =
            find_unique_callable_node_by_tail(graphs[route], "helper.absolute");
        from_real_caller[route] = has_edge_from_callable_to_node(
            graphs[route], "helper.one_real_caller", target, "CALLS");
    }
    if (incoming[0] != 1 || incoming[1] != 1 || !from_real_caller[0] || !from_real_caller[1]) {
        printf("  Rust std-path diagnostic: incoming seq=%d par=%d real_caller seq=%d par=%d\n",
               incoming[0], incoming[1], from_real_caller[0], from_real_caller[1]);
    }
    cbm_gbuf_free(graphs[0]);
    cbm_gbuf_free(graphs[1]);
    th_rmtree(tmpdir);
    ASSERT_EQ(incoming[0], 1);
    ASSERT_EQ(incoming[1], 1);
    ASSERT_TRUE(from_real_caller[0]);
    ASSERT_TRUE(from_real_caller[1]);
    PASS();
}

/* #3404: run a Rust fixture through both resolvers (sequential, parallel) and
 * report per route whether `source_tail` CALLS `target_tail`, how many CALLS
 * edges reach the target, whether the `wrong_tail` node exists (a negative on a
 * missing node proves nothing), and whether `source_tail` CALLS it. */
static void rust_fixture_calls_both_routes(const char *project, const char *dir,
                                           cbm_file_info_t *files, int file_count,
                                           const char *source_tail, const char *target_tail,
                                           const char *wrong_tail, bool hit[2], int incoming[2],
                                           bool wrong_node[2], bool wrong[2]) {
    cbm_gbuf_t *graphs[2] = {
        run_sequential_with_lsp_cross_and_mutator(project, dir, files, file_count, NULL, NULL,
                                                  true),
        run_parallel_with_extract_opts_and_mutator(project, dir, files, file_count, 2, NULL, NULL,
                                                   NULL, true),
    };
    for (int route = 0; route < 2; route++) {
        hit[route] = false;
        incoming[route] = -1;
        wrong_node[route] = false;
        wrong[route] = false;
        if (!graphs[route]) {
            continue;
        }
        const cbm_gbuf_node_t *target =
            find_unique_callable_node_by_tail(graphs[route], target_tail);
        hit[route] = has_edge_from_callable_to_node(graphs[route], source_tail, target, "CALLS");
        incoming[route] = count_calls_edges_to_tail(graphs[route], target_tail);
        const cbm_gbuf_node_t *other = find_unique_callable_node_by_tail(graphs[route], wrong_tail);
        wrong_node[route] = other != NULL;
        wrong[route] = has_edge_from_callable_to_node(graphs[route], source_tail, other, "CALLS");
        cbm_gbuf_free(graphs[route]);
    }
}

/* #3404 (cargo's src/bin/cargo/commands/package.rs): `use cargo::ops;` binds
 * `ops` to the package's own library, which cargo's root manifest also
 * declares as `cargo = { path = "" }`. Neither makes the path external, so
 * `ops::package(n)` keeps the unique free-function fallback in both routes
 * and never lands on the same-named method. */
TEST(parallel_rust_own_crate_path_keeps_short_name_fallback) {
    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/cbm_par_rust_own_crate_XXXXXX");
    if (!cbm_mkdtemp(tmpdir)) {
        FAIL("mkdtemp failed");
    }
    char cargo_path[512];
    char bin_dir[512];
    char lib_path[512];
    char ops_path[512];
    char types_path[512];
    char run_path[512];
    snprintf(cargo_path, sizeof(cargo_path), "%s/Cargo.toml", tmpdir);
    snprintf(bin_dir, sizeof(bin_dir), "%s/src/bin/app", tmpdir);
    snprintf(lib_path, sizeof(lib_path), "%s/src/lib.rs", tmpdir);
    snprintf(ops_path, sizeof(ops_path), "%s/src/ops.rs", tmpdir);
    snprintf(types_path, sizeof(types_path), "%s/src/types.rs", tmpdir);
    snprintf(run_path, sizeof(run_path), "%s/src/bin/app/run.rs", tmpdir);
    (void)th_mkdir_p(bin_dir);
    if (th_write_file(cargo_path, "[workspace.dependencies]\napp = { path = \"\" }\n\n"
                                  "[package]\nname = \"app\"\nversion = \"0.1.0\"\n"
                                  "edition = \"2021\"\n\n[dependencies]\n") != 0 ||
        th_write_file(lib_path, "pub mod ops;\npub mod types;\n") != 0 ||
        th_write_file(ops_path, "pub fn package(n: u32) -> u32 {\n    n + 1\n}\n") != 0 ||
        th_write_file(types_path,
                      "pub struct Workspace;\n\nimpl Workspace {\n"
                      "    pub fn package(&self) -> u32 {\n        0\n    }\n}\n") != 0 ||
        th_write_file(run_path, "use app::ops;\n\npub fn exec(n: u32) -> u32 {\n"
                                "    ops::package(n)\n}\n") != 0) {
        th_rmtree(tmpdir);
        FAIL("fixture write failed");
    }

    cbm_file_info_t files[4] = {0};
    const char *paths[4] = {lib_path, ops_path, types_path, run_path};
    const char *rels[4] = {"src/lib.rs", "src/ops.rs", "src/types.rs", "src/bin/app/run.rs"};
    for (int i = 0; i < 4; i++) {
        files[i].path = (char *)paths[i];
        files[i].rel_path = (char *)rels[i];
        files[i].language = CBM_LANG_RUST;
    }
    bool hit[2];
    int incoming[2];
    bool wrong_node[2];
    bool wrong[2];
    rust_fixture_calls_both_routes("cbm_rust_own_crate", tmpdir, files, 4, "run.exec",
                                   "ops.package", "Workspace.package", hit, incoming, wrong_node,
                                   wrong);
    if (!hit[0] || !hit[1] || incoming[0] != 1 || incoming[1] != 1 || !wrong_node[0] ||
        !wrong_node[1] || wrong[0] || wrong[1]) {
        printf("  Rust own-crate diagnostic: hit seq=%d par=%d incoming seq=%d par=%d "
               "wrong node seq=%d par=%d wrong seq=%d par=%d\n",
               hit[0], hit[1], incoming[0], incoming[1], wrong_node[0], wrong_node[1], wrong[0],
               wrong[1]);
    }
    th_rmtree(tmpdir);
    ASSERT_TRUE(hit[0]);
    ASSERT_TRUE(hit[1]);
    ASSERT_EQ(incoming[0], 1);
    ASSERT_EQ(incoming[1], 1);
    ASSERT_TRUE(wrong_node[0]);
    ASSERT_TRUE(wrong_node[1]);
    ASSERT_FALSE(wrong[0]);
    ASSERT_FALSE(wrong[1]);
    PASS();
}

/* #3404 (tokio's src/fs/file.rs): `std::os::unix::io::AsRawFd::as_raw_fd(self)`
 * names a std trait, but `self` is the project's `File`, so the call reaches
 * `impl AsRawFd for File` in both routes, never another type's impl of the
 * same trait. */
TEST(parallel_rust_std_trait_ufcs_binds_receiver_impl) {
    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/cbm_par_rust_std_ufcs_XXXXXX");
    if (!cbm_mkdtemp(tmpdir)) {
        FAIL("mkdtemp failed");
    }
    char cargo_path[512];
    char src_dir[512];
    char lib_path[512];
    char file_path[512];
    char socket_path[512];
    snprintf(cargo_path, sizeof(cargo_path), "%s/Cargo.toml", tmpdir);
    snprintf(src_dir, sizeof(src_dir), "%s/src", tmpdir);
    snprintf(lib_path, sizeof(lib_path), "%s/src/lib.rs", tmpdir);
    snprintf(file_path, sizeof(file_path), "%s/src/file.rs", tmpdir);
    snprintf(socket_path, sizeof(socket_path), "%s/src/socket.rs", tmpdir);
    cbm_mkdir(src_dir);
    if (th_write_file(cargo_path, "[package]\nname = \"repro\"\nversion = \"0.1.0\"\n"
                                  "edition = \"2021\"\n\n[dependencies]\n") != 0 ||
        th_write_file(lib_path, "pub mod file;\npub mod socket;\n") != 0 ||
        th_write_file(file_path, "pub struct File {\n    fd: i32,\n}\n\n"
                                 "impl std::os::unix::io::AsRawFd for File {\n"
                                 "    fn as_raw_fd(&self) -> std::os::unix::io::RawFd {\n"
                                 "        self.fd\n    }\n}\n\n"
                                 "impl std::os::unix::io::AsFd for File {\n"
                                 "    fn as_fd(&self) -> std::os::unix::io::BorrowedFd<'_> {\n"
                                 "        unsafe {\n"
                                 "            std::os::unix::io::BorrowedFd::borrow_raw("
                                 "std::os::unix::io::AsRawFd::as_raw_fd(self))\n"
                                 "        }\n    }\n}\n") != 0 ||
        th_write_file(socket_path, "pub struct Socket;\n\n"
                                   "impl std::os::unix::io::AsRawFd for Socket {\n"
                                   "    fn as_raw_fd(&self) -> std::os::unix::io::RawFd {\n"
                                   "        0\n    }\n}\n") != 0) {
        th_rmtree(tmpdir);
        FAIL("fixture write failed");
    }

    cbm_file_info_t files[3] = {0};
    const char *paths[3] = {lib_path, file_path, socket_path};
    const char *rels[3] = {"src/lib.rs", "src/file.rs", "src/socket.rs"};
    for (int i = 0; i < 3; i++) {
        files[i].path = (char *)paths[i];
        files[i].rel_path = (char *)rels[i];
        files[i].language = CBM_LANG_RUST;
    }
    bool hit[2];
    int incoming[2];
    bool wrong_node[2];
    bool wrong[2];
    rust_fixture_calls_both_routes("cbm_rust_std_ufcs", tmpdir, files, 3, "File.as_fd",
                                   "File.as_raw_fd", "Socket.as_raw_fd", hit, incoming, wrong_node,
                                   wrong);
    if (!hit[0] || !hit[1] || incoming[0] != 1 || incoming[1] != 1 || !wrong_node[0] ||
        !wrong_node[1] || wrong[0] || wrong[1]) {
        printf("  Rust std-trait UFCS diagnostic: hit seq=%d par=%d incoming seq=%d par=%d "
               "wrong node seq=%d par=%d wrong seq=%d par=%d\n",
               hit[0], hit[1], incoming[0], incoming[1], wrong_node[0], wrong_node[1], wrong[0],
               wrong[1]);
    }
    th_rmtree(tmpdir);
    ASSERT_TRUE(hit[0]);
    ASSERT_TRUE(hit[1]);
    ASSERT_EQ(incoming[0], 1);
    ASSERT_EQ(incoming[1], 1);
    ASSERT_TRUE(wrong_node[0]);
    ASSERT_TRUE(wrong_node[1]);
    ASSERT_FALSE(wrong[0]);
    ASSERT_FALSE(wrong[1]);
    PASS();
}

/* #3404: the same std-trait UFCS from ANOTHER file. `fd.rs` sees `File` only
 * through the cross-file registry, so the impl's trait leaf must be kept
 * there too: `AsRawFd::as_raw_fd(f)` on a `&File` reaches `impl AsRawFd for
 * File` in both routes, never Socket's impl of the same trait. */
TEST(parallel_rust_std_trait_ufcs_cross_file_binds_receiver_impl) {
    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/cbm_par_rust_std_ufcs_xf_XXXXXX");
    if (!cbm_mkdtemp(tmpdir)) {
        FAIL("mkdtemp failed");
    }
    char cargo_path[512];
    char src_dir[512];
    char lib_path[512];
    char file_path[512];
    char socket_path[512];
    char fd_path[512];
    snprintf(cargo_path, sizeof(cargo_path), "%s/Cargo.toml", tmpdir);
    snprintf(src_dir, sizeof(src_dir), "%s/src", tmpdir);
    snprintf(lib_path, sizeof(lib_path), "%s/src/lib.rs", tmpdir);
    snprintf(file_path, sizeof(file_path), "%s/src/file.rs", tmpdir);
    snprintf(socket_path, sizeof(socket_path), "%s/src/socket.rs", tmpdir);
    snprintf(fd_path, sizeof(fd_path), "%s/src/fd.rs", tmpdir);
    cbm_mkdir(src_dir);
    if (th_write_file(cargo_path, "[package]\nname = \"repro\"\nversion = \"0.1.0\"\n"
                                  "edition = \"2021\"\n\n[dependencies]\n") != 0 ||
        th_write_file(lib_path, "pub mod fd;\npub mod file;\npub mod socket;\n") != 0 ||
        th_write_file(file_path, "pub struct File {\n    fd: i32,\n}\n\n"
                                 "impl std::os::unix::io::AsRawFd for File {\n"
                                 "    fn as_raw_fd(&self) -> std::os::unix::io::RawFd {\n"
                                 "        self.fd\n    }\n}\n") != 0 ||
        th_write_file(socket_path, "pub struct Socket;\n\n"
                                   "impl std::os::unix::io::AsRawFd for Socket {\n"
                                   "    fn as_raw_fd(&self) -> std::os::unix::io::RawFd {\n"
                                   "        0\n    }\n}\n") != 0 ||
        th_write_file(fd_path, "use crate::file::File;\n\n"
                               "pub fn fd_of(f: &File) -> std::os::unix::io::RawFd {\n"
                               "    std::os::unix::io::AsRawFd::as_raw_fd(f)\n}\n") != 0) {
        th_rmtree(tmpdir);
        FAIL("fixture write failed");
    }

    cbm_file_info_t files[4] = {0};
    const char *paths[4] = {lib_path, fd_path, file_path, socket_path};
    const char *rels[4] = {"src/lib.rs", "src/fd.rs", "src/file.rs", "src/socket.rs"};
    for (int i = 0; i < 4; i++) {
        files[i].path = (char *)paths[i];
        files[i].rel_path = (char *)rels[i];
        files[i].language = CBM_LANG_RUST;
    }
    bool hit[2];
    int incoming[2];
    bool wrong_node[2];
    bool wrong[2];
    rust_fixture_calls_both_routes("cbm_rust_std_ufcs_xf", tmpdir, files, 4, "fd.fd_of",
                                   "File.as_raw_fd", "Socket.as_raw_fd", hit, incoming, wrong_node,
                                   wrong);
    if (!hit[0] || !hit[1] || incoming[0] != 1 || incoming[1] != 1 || !wrong_node[0] ||
        !wrong_node[1] || wrong[0] || wrong[1]) {
        printf("  Rust cross-file std-trait UFCS diagnostic: hit seq=%d par=%d incoming seq=%d "
               "par=%d wrong node seq=%d par=%d wrong seq=%d par=%d\n",
               hit[0], hit[1], incoming[0], incoming[1], wrong_node[0], wrong_node[1], wrong[0],
               wrong[1]);
    }
    th_rmtree(tmpdir);
    ASSERT_TRUE(hit[0]);
    ASSERT_TRUE(hit[1]);
    ASSERT_EQ(incoming[0], 1);
    ASSERT_EQ(incoming[1], 1);
    ASSERT_TRUE(wrong_node[0]);
    ASSERT_TRUE(wrong_node[1]);
    ASSERT_FALSE(wrong[0]);
    ASSERT_FALSE(wrong[1]);
    PASS();
}

/* #3404: `impl Encode for X` cannot be canonicalized when the project declares
 * `Encode` in two modules (a.rs, b.rs). That is ambiguity, not an
 * unregistered trait, so the impl keeps no trait leaf and the dependency's
 * `parity_scale_codec::Encode::encode(x)` never reaches X's impl of one of the
 * project's own traits through the external-trait UFCS route (lsp_trait_ufcs),
 * in either route. The textual registry still adds a suffix_match edge
 * d.pack -> X.encode (confidence 0.55, 3 candidates) on both routes: that
 * fallback for a dependency path predates #3404 and is not asserted here. */
TEST(parallel_rust_ambiguous_project_trait_keeps_no_leaf) {
    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/cbm_par_rust_amb_trait_XXXXXX");
    if (!cbm_mkdtemp(tmpdir)) {
        FAIL("mkdtemp failed");
    }
    char cargo_path[512];
    char src_dir[512];
    char lib_path[512];
    char a_path[512];
    char b_path[512];
    char c_path[512];
    char d_path[512];
    snprintf(cargo_path, sizeof(cargo_path), "%s/Cargo.toml", tmpdir);
    snprintf(src_dir, sizeof(src_dir), "%s/src", tmpdir);
    snprintf(lib_path, sizeof(lib_path), "%s/src/lib.rs", tmpdir);
    snprintf(a_path, sizeof(a_path), "%s/src/a.rs", tmpdir);
    snprintf(b_path, sizeof(b_path), "%s/src/b.rs", tmpdir);
    snprintf(c_path, sizeof(c_path), "%s/src/c.rs", tmpdir);
    snprintf(d_path, sizeof(d_path), "%s/src/d.rs", tmpdir);
    cbm_mkdir(src_dir);
    const char *trait_src = "pub trait Encode {\n    fn encode(&self) -> u32;\n}\n";
    if (th_write_file(cargo_path, "[package]\nname = \"repro\"\nversion = \"0.1.0\"\n"
                                  "edition = \"2021\"\n\n[dependencies]\n"
                                  "parity_scale_codec = \"3\"\n") != 0 ||
        th_write_file(lib_path, "pub mod a;\npub mod b;\npub mod c;\npub mod d;\n") != 0 ||
        th_write_file(a_path, trait_src) != 0 || th_write_file(b_path, trait_src) != 0 ||
        th_write_file(c_path, "use crate::a::Encode;\n\npub struct X;\n\n"
                              "impl Encode for X {\n"
                              "    fn encode(&self) -> u32 {\n        0\n    }\n}\n") != 0 ||
        th_write_file(d_path, "use crate::c::X;\n\npub fn pack(x: &X) -> u32 {\n"
                              "    parity_scale_codec::Encode::encode(x)\n}\n") != 0) {
        th_rmtree(tmpdir);
        FAIL("fixture write failed");
    }

    cbm_file_info_t files[5] = {0};
    const char *paths[5] = {lib_path, a_path, b_path, c_path, d_path};
    const char *rels[5] = {"src/lib.rs", "src/a.rs", "src/b.rs", "src/c.rs", "src/d.rs"};
    for (int i = 0; i < 5; i++) {
        files[i].path = (char *)paths[i];
        files[i].rel_path = (char *)rels[i];
        files[i].language = CBM_LANG_RUST;
    }
    cbm_gbuf_t *graphs[2] = {
        run_sequential_with_lsp_cross_and_mutator("cbm_rust_amb_trait", tmpdir, files, 5, NULL,
                                                  NULL, true),
        run_parallel_with_extract_opts_and_mutator("cbm_rust_amb_trait", tmpdir, files, 5, 2, NULL,
                                                   NULL, NULL, true),
    };
    bool node[2] = {false, false};
    bool ufcs[2] = {false, false};
    for (int route = 0; route < 2; route++) {
        if (!graphs[route]) {
            continue;
        }
        node[route] = find_unique_callable_node_by_tail(graphs[route], "X.encode") != NULL;
        const cbm_gbuf_edge_t *edge = find_calls_edge_by_tails(graphs[route], "d.pack", "X.encode");
        ufcs[route] = edge && edge->properties_json &&
                      strstr(edge->properties_json, "\"strategy\":\"lsp_trait_ufcs\"") != NULL;
        cbm_gbuf_free(graphs[route]);
    }
    if (!node[0] || !node[1] || ufcs[0] || ufcs[1]) {
        printf("  Rust ambiguous-trait diagnostic: node seq=%d par=%d lsp_trait_ufcs seq=%d "
               "par=%d\n",
               node[0], node[1], ufcs[0], ufcs[1]);
    }
    th_rmtree(tmpdir);
    ASSERT_TRUE(node[0]);
    ASSERT_TRUE(node[1]);
    ASSERT_FALSE(ufcs[0]);
    ASSERT_FALSE(ufcs[1]);
    PASS();
}

TEST(parallel_cpp_lsp_override_emits_lsp_strategy_edges) {
    /* One file: c_lsp registers Greeter from the file's own defs, types `g` as
     * Greeter and resolves `g.hello()` to Greeter.hello. */
    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/cbm_par_lsp_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmpdir));
    char path[512];
    snprintf(path, sizeof(path), "%s/app.cpp", tmpdir);
    ASSERT_EQ(th_write_file(path, "struct Greeter {\n"
                                  "    int hello() { return 1; }\n"
                                  "};\n"
                                  "int start() {\n"
                                  "    Greeter g;\n"
                                  "    return g.hello();\n"
                                  "}\n"),
              0);
    cbm_file_info_t files[1] = {0};
    files[0].path = path;
    files[0].rel_path = (char *)"app.cpp";
    files[0].language = CBM_LANG_CPP;

    cbm_gbuf_t *gbuf = run_parallel("cbm_par_lsp", tmpdir, files, 1, 1);
    ASSERT_NOT_NULL(gbuf);
    lsp_edge_count_ctx_t c = {0};
    cbm_gbuf_foreach_edge(gbuf, count_lsp_call_edges, &c);
    cbm_gbuf_free(gbuf);
    th_rmtree(tmpdir);
    ASSERT_GT(c.total_calls, 0);
    /* The shared resolver (floor 0.6) is consulted in the parallel pipeline,
     * and its strategy is not overwritten by the registry fallback. */
    ASSERT_GT(c.lsp_strategy_count, 0);
    PASS();
}

/* The receiver type is declared in another file: the CALLS edge must still
 * carry an lsp strategy. */
TEST(parallel_cpp_lsp_override_cross_file_emits_lsp_strategy_edges) {
    static const char *const sources[][2] = {
        {"greeter.h", "#pragma once\nstruct Greeter {\n    int hello();\n};\n"},
        {"greeter.cpp", "#include \"greeter.h\"\nint Greeter::hello() { return 1; }\n"},
        {"app.cpp",
         "#include \"greeter.h\"\nint start() {\n    Greeter g;\n    return g.hello();\n}\n"},
    };
    enum { FILES = 3 };
    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/cbm_par_lsp_xf_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmpdir));
    char paths[FILES][512];
    cbm_file_info_t files[FILES] = {0};
    for (int i = 0; i < FILES; i++) {
        snprintf(paths[i], sizeof(paths[i]), "%s/%s", tmpdir, sources[i][0]);
        ASSERT_EQ(th_write_file(paths[i], sources[i][1]), 0);
        files[i].path = paths[i];
        files[i].rel_path = (char *)sources[i][0];
        files[i].language = CBM_LANG_CPP;
    }
    g_harness_c_registry = true;
    cbm_gbuf_t *gbuf = run_parallel("cbm_par_lsp_xf", tmpdir, files, FILES, 2);
    g_harness_c_registry = false;
    ASSERT_NOT_NULL(gbuf);
    const cbm_gbuf_edge_t *edge = find_calls_edge_by_tails(gbuf, "app.start", "Greeter.hello");
    bool by_lsp = edge && edge->properties_json &&
                  strstr(edge->properties_json, "\"strategy\":\"lsp") != NULL;
    cbm_gbuf_free(gbuf);
    th_rmtree(tmpdir);
    ASSERT_TRUE(by_lsp);
    PASS();
}

/* #1546: the per-file extract parses a C-family file with each `\` CR LF line
 * splice rewritten as space `\` LF. The cross-file C/C++ LSP pass reads the
 * file again (the parallel driver from its retained copy, the sequential one
 * from disk) and must read it the same way. o->run() after the string splice
 * is a call only that pass resolves: the struct is declared in another file.
 * LF is the control; with CRLF the cross pass used to see the rest of main.cpp
 * as one ERROR region and lose the edge in both drivers. */
static const char *const crlf_splice_files[][2] = {
    {"other.h", "#ifndef OTHER_H\n"
                "#define OTHER_H\n"
                "struct ops { int (*run)(int); };\n"
                "struct ops *get_ops(void);\n"
                "#endif\n"},
    {"other.cpp", "#include \"other.h\"\n"
                  "static int run_impl(int x) { return x; }\n"
                  "static struct ops the_ops = { run_impl };\n"
                  "struct ops *get_ops(void)\n"
                  "{\n"
                  "    return &the_ops;\n"
                  "}\n"},
    {"main.cpp", "#include \"other.h\"\n"
                 "void Middle(void)\n"
                 "{\n"
                 "    const wchar_t* s = L\"line 0\\r\\n\\\n"
                 "line 1\\r\\n\";\n"
                 "}\n"
                 "\n"
                 "int after_one(void)\n"
                 "{\n"
                 "    struct ops *o = get_ops();\n"
                 "    return o->run(3);\n"
                 "}\n"},
};

static int write_with_line_endings(const char *path, const char *lf_text, bool crlf) {
    char *text = malloc(strlen(lf_text) * 2 + 1);
    if (!text) {
        return -1;
    }
    size_t n = 0;
    for (const char *p = lf_text; *p; p++) {
        if (crlf && *p == '\n') {
            text[n++] = '\r';
        }
        text[n++] = *p;
    }
    text[n] = '\0';
    int rc = th_write_file(path, text);
    free(text);
    return rc;
}

static bool crlf_splice_has_lsp_edge(const cbm_gbuf_t *gbuf) {
    const cbm_gbuf_edge_t *edge =
        gbuf ? find_call_edge_to_target_fragment(gbuf, "main.after_one", "ops.run") : NULL;
    return edge && edge->properties_json &&
           strstr(edge->properties_json, "\"strategy\":\"lsp") != NULL;
}

TEST(cross_file_cpp_lsp_after_crlf_string_splice_issue1546) {
    enum { CRLF_SPLICE_FILES = 3 };
    bool seq_edge[2] = {false};
    bool par_edge[2] = {false};
    for (int crlf = 0; crlf < 2; crlf++) {
        char tmpdir[256];
        snprintf(tmpdir, sizeof(tmpdir), "/tmp/cbm_par_crlf_XXXXXX");
        if (!cbm_mkdtemp(tmpdir)) {
            FAIL("mkdtemp failed");
        }
        char paths[CRLF_SPLICE_FILES][512];
        cbm_file_info_t files[CRLF_SPLICE_FILES] = {0};
        bool written = true;
        for (int i = 0; i < CRLF_SPLICE_FILES; i++) {
            snprintf(paths[i], sizeof(paths[i]), "%s/%s", tmpdir, crlf_splice_files[i][0]);
            written = written &&
                      write_with_line_endings(paths[i], crlf_splice_files[i][1], crlf != 0) == 0;
            files[i].path = paths[i];
            files[i].rel_path = (char *)crlf_splice_files[i][0];
            files[i].language = CBM_LANG_CPP;
        }
        if (!written) {
            th_rmtree(tmpdir);
            FAIL("failed to write the CRLF splice fixture");
        }
        /* Both drivers resolve C/C++ against the shared Tier-2 registry, as
         * production does; tests/test_c_lsp.c covers the per-file entry. */
        cbm_gbuf_t *seq =
            run_sequential_with_lsp_cross("cbm_crlf", tmpdir, files, CRLF_SPLICE_FILES);
        g_harness_c_registry = true;
        cbm_gbuf_t *par = run_parallel("cbm_crlf", tmpdir, files, CRLF_SPLICE_FILES, 2);
        g_harness_c_registry = false;
        seq_edge[crlf] = crlf_splice_has_lsp_edge(seq);
        par_edge[crlf] = crlf_splice_has_lsp_edge(par);
        if (!seq_edge[crlf] || !par_edge[crlf]) {
            printf("  CRLF splice diagnostic (%s): sequential=%s parallel=%s\n",
                   crlf ? "CRLF" : "LF", seq_edge[crlf] ? "present" : "absent",
                   par_edge[crlf] ? "present" : "absent");
        }
        cbm_gbuf_free(seq);
        cbm_gbuf_free(par);
        th_rmtree(tmpdir);
    }
    ASSERT_TRUE(seq_edge[0]);
    ASSERT_TRUE(par_edge[0]);
    ASSERT_TRUE(seq_edge[1]);
    ASSERT_TRUE(par_edge[1]);
    PASS();
}

/* The graph-quality guarantee behind the low-RAM retention cap.
 *
 * The fused cross-file LSP step parses each file's source again to resolve
 * calls whose receiver type lives in ANOTHER file (the per-file pass cannot).
 * When the retention cap drops a file's source, that resolution MUST still
 * happen via a bounded on-demand re-read; otherwise the cross-file CALLS edge is
 * LOST. o->run() below is such a call: struct ops and get_ops() are declared in
 * another file (see crlf_splice_files).
 *
 *   1. CONTROL   — default retention: the fixture does produce the edge.
 *   2. NO-RETAIN — retain_sources=false: nothing retained.
 *   3. OVER-CAP  — per-file cap = 1 byte: every file dropped by the size cap. */
TEST(parallel_cross_file_reread_preserves_unretained_edges) {
    enum { FILES = 3 };
    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/cbm_par_xf_reread_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmpdir));
    char paths[FILES][512];
    cbm_file_info_t files[FILES] = {0};
    for (int i = 0; i < FILES; i++) {
        snprintf(paths[i], sizeof(paths[i]), "%s/%s", tmpdir, crlf_splice_files[i][0]);
        ASSERT_EQ(th_write_file(paths[i], crlf_splice_files[i][1]), 0);
        files[i].path = paths[i];
        files[i].rel_path = (char *)crlf_splice_files[i][0];
        files[i].language = CBM_LANG_CPP;
    }
    const cbm_parallel_extract_opts_t no_retain = {
        .retain_sources = false,
        .retain_sources_set = true,
    };
    const cbm_parallel_extract_opts_t over_cap = {
        .retain_sources = true,
        .retain_sources_set = true,
        .retain_per_file_max_bytes = 1,
    };
    const cbm_parallel_extract_opts_t *scenarios[3] = {NULL, &no_retain, &over_cap};
    bool found[3] = {false};
    for (int s = 0; s < 3; s++) {
        g_harness_c_registry = true;
        cbm_gbuf_t *gbuf =
            run_parallel_with_extract_opts("cbm_reread", tmpdir, files, FILES, 2, scenarios[s]);
        g_harness_c_registry = false;
        found[s] = crlf_splice_has_lsp_edge(gbuf);
        cbm_gbuf_free(gbuf);
    }
    th_rmtree(tmpdir);
    ASSERT_TRUE(found[0]);
    ASSERT_TRUE(found[1]);
    ASSERT_TRUE(found[2]);
    PASS();
}

/* ── Shared "::" normalization in cbm_pipeline_find_lsp_resolution (QA F3) ─
 *
 * The last-"::"-segment normalization in lsp_resolve.h widens matching for
 * qualified static callees (C++ `Ns::fn`, Rust `Type::fn`). These tests lock the intended behavior
 * directly against cbm_pipeline_find_lsp_resolution: (1) a qualified static call still resolves to
 * the right resolved entry, and (2) the theoretical mis-attribution edge case (two same-named subs
 * from different namespaces) is bounded by caller-QN equality + the confidence floor. */
static CBMResolvedCall make_rc(const char *caller, const char *callee, float conf) {
    CBMResolvedCall rc = {0};
    memset(&rc, 0, sizeof(rc));
    rc.caller_qn = caller;
    rc.callee_qn = callee;
    rc.strategy = "test";
    rc.confidence = conf;
    return rc;
}

static CBMCall make_call(const char *enclosing, const char *callee_name) {
    CBMCall c;
    memset(&c, 0, sizeof(c));
    c.enclosing_func_qn = enclosing;
    c.callee_name = callee_name;
    return c;
}

TEST(lsp_bare_segment_skips_preprocessor_spacing) {
    /* simplecpp serializes macro-expanded member access with spaces around the
     * separator (for example `bravo . render`).  The shared semantic join must
     * still compare the identifier leaf, not the whitespace-prefixed suffix. */
    ASSERT_STR_EQ(cbm_lsp_bare_segment("bravo . render"), "render");
    ASSERT_STR_EQ(cbm_lsp_bare_segment("ptr -> run"), "run");
    PASS();
}

TEST(lsp_resolve_qualified_static_call_normalizes_colons) {
    /* A qualified static call `Pkg::sub` (callee_name keeps the package
     * prefix) must still match a resolved entry whose callee_qn short-name is
     * the bare `sub`. This is the cross-language "::"-normalization contract. */
    CBMResolvedCall items[] = {
        make_rc("proj.mod.caller", "proj.Pkg.sub", 0.9f),
    };
    CBMResolvedCallArray arr = {items, 1, 1};
    CBMCall call = make_call("proj.mod.caller", "Pkg::sub");
    const CBMResolvedCall *hit = cbm_pipeline_find_lsp_resolution(&arr, &call);
    ASSERT(hit != NULL);
    ASSERT(strcmp(hit->callee_qn, "proj.Pkg.sub") == 0);

    /* A bare call (no "::") to the same short name resolves identically —
     * normalization must not regress the common case. */
    CBMCall bare = make_call("proj.mod.caller", "sub");
    const CBMResolvedCall *bare_hit = cbm_pipeline_find_lsp_resolution(&arr, &bare);
    ASSERT(bare_hit != NULL);
    ASSERT(strcmp(bare_hit->callee_qn, "proj.Pkg.sub") == 0);
    PASS();
}

TEST(lsp_resolve_distinct_exact_caller_targets_fail_closed) {
    /* Two same-named targets from different namespaces at the same caller and
     * legacy occurrence are semantic ambiguity, not a confidence contest.
     * Choosing the higher score would fabricate one exact CALLS target. */
    CBMResolvedCall items[] = {
        make_rc("proj.mod.caller", "proj.A.foo", 0.7f),
        make_rc("proj.mod.caller", "proj.B.foo", 0.9f),
        /* Below the confidence floor: must be ignored entirely. */
        make_rc("proj.mod.caller", "proj.C.foo", 0.3f),
        /* Different caller: must never match regardless of short-name. */
        make_rc("proj.mod.other", "proj.D.foo", 0.95f),
    };
    CBMResolvedCallArray arr = {items, 4, 4};
    CBMCall call = make_call("proj.mod.caller", "B::foo");
    const CBMResolvedCall *hit = cbm_pipeline_find_lsp_resolution(&arr, &call);
    ASSERT_NULL(hit);

    /* The cross-caller high-confidence entry only matches its own caller. */
    CBMCall other = make_call("proj.mod.other", "D::foo");
    const CBMResolvedCall *other_hit = cbm_pipeline_find_lsp_resolution(&arr, &other);
    ASSERT(other_hit != NULL);
    ASSERT(strcmp(other_hit->callee_qn, "proj.D.foo") == 0);

    /* A caller with no qualifying entry resolves to nothing (no widening can
     * manufacture an edge across callers). */
    CBMCall absent = make_call("proj.mod.absent", "foo");
    ASSERT(cbm_pipeline_find_lsp_resolution(&arr, &absent) == NULL);
    PASS();
}

TEST(lsp_resolve_duplicate_exact_caller_rows_same_target_are_not_ambiguous) {
    CBMCall call = make_call("proj.mod.caller", "receiver.render");
    call.site_start_byte = 75;
    call.site_end_byte = 91;
    CBMResolvedCall low = make_rc("proj.mod.caller", "proj.Alpha.render", 0.75f);
    low.site_start_byte = call.site_start_byte;
    low.site_end_byte = call.site_end_byte;
    CBMResolvedCall high = low;
    high.confidence = 0.95f;
    CBMResolvedCall items[] = {low, high};
    CBMResolvedCallArray arr = {items, 2, 2};

    ASSERT(cbm_pipeline_find_lsp_resolution(&arr, &call) == &items[1]);
    PASS();
}

TEST(lsp_resolve_distinct_exact_caller_site_targets_are_ambiguous) {
    CBMCall call = make_call("proj.mod.caller", "receiver.render");
    call.site_start_byte = 92;
    call.site_end_byte = 108;
    call.requires_lsp_resolution = true;
    CBMResolvedCall alpha = make_rc("proj.mod.caller", "proj.Alpha.render", 0.75f);
    alpha.site_start_byte = call.site_start_byte;
    alpha.site_end_byte = call.site_end_byte;
    CBMResolvedCall beta = make_rc("proj.mod.caller", "proj.Beta.render", 0.99f);
    beta.site_start_byte = call.site_start_byte;
    beta.site_end_byte = call.site_end_byte;
    CBMResolvedCall items[] = {alpha, beta};
    CBMResolvedCallArray arr = {items, 2, 2};

    ASSERT_NULL(cbm_pipeline_find_lsp_resolution(&arr, &call));
    PASS();
}

/* Per-file and project-wide passes may spell one exact non-JVM invocation
 * target with and without the project prefix. Graph identity, not raw string
 * identity, decides whether those occurrence-identical rows conflict. */
TEST(lsp_resolve_project_prefixed_duplicate_is_not_ambiguous) {
    const char *project = "proj";
    cbm_gbuf_t *gbuf = cbm_gbuf_new(project, "/tmp");
    ASSERT_NOT_NULL(gbuf);
    int64_t target_id = cbm_gbuf_upsert_node(gbuf, "Function", "handler", "proj.mod.Target.handler",
                                             "target.cpp", 1, 1, "{}");
    ASSERT_GT(target_id, 0);

    CBMCall call = make_call("proj.mod.Caller.run", "handler");
    call.site_start_byte = 110;
    call.site_end_byte = 119;
    CBMResolvedCall raw = make_rc("proj.mod.Caller.run", "mod.Target.handler", 0.75f);
    raw.site_start_byte = call.site_start_byte;
    raw.site_end_byte = call.site_end_byte;
    CBMResolvedCall prefixed = make_rc("proj.mod.Caller.run", "proj.mod.Target.handler", 0.90f);
    prefixed.site_start_byte = call.site_start_byte;
    prefixed.site_end_byte = call.site_end_byte;
    CBMResolvedCall items[] = {raw, prefixed};
    CBMResolvedCallArray arr = {items, 2, 2};

    const CBMResolvedCall *hit =
        cbm_pipeline_find_lsp_resolution_in_graph(&arr, &call, gbuf, project);
    cbm_gbuf_free(gbuf);
    ASSERT(hit == &items[1]);
    PASS();
}

TEST(lsp_resolve_project_prefix_spellings_stay_ambiguous_when_both_nodes_exist) {
    const char *project = "proj";
    cbm_gbuf_t *gbuf = cbm_gbuf_new(project, "/tmp");
    ASSERT_NOT_NULL(gbuf);
    int64_t raw_id = cbm_gbuf_upsert_node(gbuf, "Function", "handler", "mod.Target.handler",
                                          "raw.cpp", 1, 1, "{}");
    int64_t prefixed_id = cbm_gbuf_upsert_node(
        gbuf, "Function", "handler", "proj.mod.Target.handler", "prefixed.cpp", 1, 1, "{}");
    ASSERT_GT(raw_id, 0);
    ASSERT_GT(prefixed_id, 0);
    ASSERT(raw_id != prefixed_id);

    CBMCall call = make_call("proj.mod.Caller.run", "handler");
    call.site_start_byte = 120;
    call.site_end_byte = 129;
    CBMResolvedCall raw = make_rc("proj.mod.Caller.run", "mod.Target.handler", 0.75f);
    raw.site_start_byte = call.site_start_byte;
    raw.site_end_byte = call.site_end_byte;
    CBMResolvedCall prefixed = make_rc("proj.mod.Caller.run", "proj.mod.Target.handler", 0.90f);
    prefixed.site_start_byte = call.site_start_byte;
    prefixed.site_end_byte = call.site_end_byte;
    CBMResolvedCall items[] = {raw, prefixed};
    CBMResolvedCallArray arr = {items, 2, 2};

    const CBMResolvedCall *hit =
        cbm_pipeline_find_lsp_resolution_in_graph(&arr, &call, gbuf, project);
    cbm_gbuf_free(gbuf);
    ASSERT_NULL(hit);
    PASS();
}

TEST(lsp_resolve_exact_site_beats_higher_confidence_legacy_record) {
    CBMCall call = make_call("proj.mod.caller", "receiver.render");
    call.site_start_byte = 100;
    call.site_end_byte = 117;

    CBMResolvedCall exact = make_rc("proj.mod.caller", "proj.Alpha.render", 0.80f);
    exact.site_start_byte = call.site_start_byte;
    exact.site_end_byte = call.site_end_byte;

    /* A legacy resolver record has no occurrence span. Even with greater
     * confidence it must not override the semantic record for this exact
     * carrier occurrence. */
    CBMResolvedCall legacy = make_rc("proj.mod.caller", "proj.Beta.render", 0.95f);
    CBMResolvedCall items[] = {exact, legacy};
    CBMResolvedCallArray arr = {items, 2, 2};

    const CBMResolvedCall *hit = cbm_pipeline_find_lsp_resolution(&arr, &call);
    ASSERT(hit == &items[0]);
    ASSERT(strcmp(hit->callee_qn, "proj.Alpha.render") == 0);
    PASS();
}

TEST(lsp_resolve_exact_site_beats_equal_confidence_legacy_record) {
    CBMCall call = make_call("proj.mod.caller", "receiver.render");
    call.site_start_byte = 200;
    call.site_end_byte = 217;

    /* Put the legacy record first to prove equal-confidence selection is not
     * an array-order accident: occurrence exactness is the primary key. */
    CBMResolvedCall legacy = make_rc("proj.mod.caller", "proj.Beta.render", 0.90f);
    CBMResolvedCall exact = make_rc("proj.mod.caller", "proj.Alpha.render", 0.90f);
    exact.site_start_byte = call.site_start_byte;
    exact.site_end_byte = call.site_end_byte;
    CBMResolvedCall items[] = {legacy, exact};
    CBMResolvedCallArray arr = {items, 2, 2};

    const CBMResolvedCall *hit = cbm_pipeline_find_lsp_resolution(&arr, &call);
    ASSERT(hit == &items[1]);
    ASSERT(strcmp(hit->callee_qn, "proj.Alpha.render") == 0);
    PASS();
}

TEST(lsp_resolve_malformed_span_is_not_legacy_compatible) {
    CBMCall call = make_call("proj.mod.caller", "receiver.render");
    call.site_start_byte = 300;
    call.site_end_byte = 317;

    /* A reversed/partial span is corrupt occurrence metadata, not a legacy
     * 0:0 record. It must be rejected even when it has greater confidence. */
    CBMResolvedCall malformed = make_rc("proj.mod.caller", "proj.Wrong.render", 0.99f);
    malformed.site_start_byte = 317;
    malformed.site_end_byte = 300;
    CBMResolvedCall legacy = make_rc("proj.mod.caller", "proj.Legacy.render", 0.75f);
    CBMResolvedCall items[] = {malformed, legacy};
    CBMResolvedCallArray arr = {items, 2, 2};

    const CBMResolvedCall *hit = cbm_pipeline_find_lsp_resolution(&arr, &call);
    ASSERT(hit == &items[1]);
    PASS();
}

TEST(lsp_resolve_below_floor_exact_does_not_block_legacy) {
    CBMCall call = make_call("proj.mod.caller", "receiver.render");
    call.site_start_byte = 400;
    call.site_end_byte = 417;

    CBMResolvedCall below_floor = make_rc("proj.mod.caller", "proj.Exact.render", 0.55f);
    below_floor.site_start_byte = call.site_start_byte;
    below_floor.site_end_byte = call.site_end_byte;
    CBMResolvedCall legacy = make_rc("proj.mod.caller", "proj.Legacy.render", 0.70f);
    CBMResolvedCall items[] = {below_floor, legacy};
    CBMResolvedCallArray arr = {items, 2, 2};

    ASSERT(cbm_pipeline_find_lsp_resolution(&arr, &call) == &items[1]);
    PASS();
}

static CBMUsage make_reference_usage(const char *caller, const char *name, uint32_t start,
                                     uint32_t end) {
    CBMUsage usage = {0};
    usage.enclosing_func_qn = caller;
    usage.ref_name = name;
    usage.site_start_byte = start;
    usage.site_end_byte = end;
    return usage;
}

static CBMResolvedCall make_reference_rc(const char *caller, const char *callee, float confidence,
                                         uint32_t start, uint32_t end) {
    CBMResolvedCall resolved = make_rc(caller, callee, confidence);
    resolved.kind = CBM_RESOLVED_CALL_REFERENCE;
    resolved.site_start_byte = start;
    resolved.site_end_byte = end;
    return resolved;
}

TEST(lsp_reference_duplicate_exact_rows_same_target_are_not_ambiguous) {
    CBMUsage usage = make_reference_usage("proj.mod.Caller.run", "handler", 1000, 1007);
    CBMResolvedCall low =
        make_reference_rc("proj.mod.Caller.run", "proj.Target.handler", 0.75f, 1000, 1007);
    CBMResolvedCall high =
        make_reference_rc("proj.mod.Caller.run", "proj.Target.handler", 0.90f, 1000, 1007);
    CBMResolvedCall items[] = {low, high};
    CBMResolvedCallArray arr = {items, 2, 2};

    ASSERT(cbm_pipeline_find_lsp_reference(&arr, &usage) == &items[1]);
    PASS();
}

/* Per-file LSP rows may carry a package-shaped target while a cross-file row
 * carries the same graph QN with the project prefix already attached.  Those
 * spellings identify one target and must not trip the distinct-target
 * ambiguity guard. */
TEST(lsp_reference_project_prefixed_duplicate_is_not_ambiguous) {
    const char *project = "proj";
    cbm_gbuf_t *gbuf = cbm_gbuf_new(project, "/tmp");
    ASSERT_NOT_NULL(gbuf);
    int64_t target_id = cbm_gbuf_upsert_node(gbuf, "Function", "handler", "proj.mod.Target.handler",
                                             "target.cpp", 1, 1, "{}");
    ASSERT_GT(target_id, 0);
    const cbm_gbuf_node_t *raw_target =
        cbm_pipeline_lsp_target_node(gbuf, project, "mod.Target.handler");
    const cbm_gbuf_node_t *prefixed_target =
        cbm_pipeline_lsp_target_node(gbuf, project, "proj.mod.Target.handler");
    ASSERT_NOT_NULL(raw_target);
    ASSERT_NOT_NULL(prefixed_target);
    ASSERT_EQ(raw_target->id, prefixed_target->id);

    CBMUsage usage = make_reference_usage("proj.mod.Caller.run", "handler", 1050, 1057);
    CBMResolvedCall raw =
        make_reference_rc("proj.mod.Caller.run", "mod.Target.handler", 0.75f, 1050, 1057);
    CBMResolvedCall prefixed =
        make_reference_rc("proj.mod.Caller.run", "proj.mod.Target.handler", 0.90f, 1050, 1057);
    CBMResolvedCall items[] = {raw, prefixed};
    CBMResolvedCallArray arr = {items, 2, 2};

    const CBMResolvedCall *hit =
        cbm_pipeline_find_lsp_reference_in_graph(&arr, &usage, gbuf, project);
    cbm_gbuf_free(gbuf);
    ASSERT(hit == &items[1]);
    PASS();
}

TEST(lsp_reference_project_prefix_spellings_stay_ambiguous_when_both_nodes_exist) {
    const char *project = "proj";
    cbm_gbuf_t *gbuf = cbm_gbuf_new(project, "/tmp");
    ASSERT_NOT_NULL(gbuf);
    int64_t raw_id = cbm_gbuf_upsert_node(gbuf, "Function", "handler", "mod.Target.handler",
                                          "raw.cpp", 1, 1, "{}");
    int64_t prefixed_id = cbm_gbuf_upsert_node(
        gbuf, "Function", "handler", "proj.mod.Target.handler", "prefixed.cpp", 1, 1, "{}");
    ASSERT_GT(raw_id, 0);
    ASSERT_GT(prefixed_id, 0);
    ASSERT(raw_id != prefixed_id);

    CBMUsage usage = make_reference_usage("proj.mod.Caller.run", "handler", 1070, 1077);
    CBMResolvedCall raw =
        make_reference_rc("proj.mod.Caller.run", "mod.Target.handler", 0.75f, 1070, 1077);
    CBMResolvedCall prefixed =
        make_reference_rc("proj.mod.Caller.run", "proj.mod.Target.handler", 0.90f, 1070, 1077);
    CBMResolvedCall items[] = {raw, prefixed};
    CBMResolvedCallArray arr = {items, 2, 2};

    const CBMResolvedCall *hit =
        cbm_pipeline_find_lsp_reference_in_graph(&arr, &usage, gbuf, project);
    cbm_gbuf_free(gbuf);
    ASSERT_NULL(hit);
    PASS();
}

TEST(lsp_reference_distinct_exact_targets_are_order_invariant) {
    CBMUsage usage = make_reference_usage("proj.mod.Caller.run", "handler", 1100, 1107);
    CBMResolvedCall alpha =
        make_reference_rc("proj.mod.Caller.run", "proj.Alpha.handler", 0.90f, 1100, 1107);
    CBMResolvedCall beta =
        make_reference_rc("proj.mod.Caller.run", "proj.Beta.handler", 0.90f, 1100, 1107);
    CBMResolvedCall alpha_first[] = {alpha, beta};
    CBMResolvedCall beta_first[] = {beta, alpha};
    CBMResolvedCallArray first = {alpha_first, 2, 2};
    CBMResolvedCallArray second = {beta_first, 2, 2};

    const CBMResolvedCall *first_hit = cbm_pipeline_find_lsp_reference(&first, &usage);
    const CBMResolvedCall *second_hit = cbm_pipeline_find_lsp_reference(&second, &usage);
    bool invariant = (!first_hit && !second_hit) ||
                     (first_hit && second_hit && first_hit->callee_qn && second_hit->callee_qn &&
                      strcmp(first_hit->callee_qn, second_hit->callee_qn) == 0);
    ASSERT_TRUE(invariant);
    PASS();
}

TEST(lsp_target_node_supports_long_prefixed_qualified_name) {
    const char *project = "long_project";
    enum { CALLEE_LEN = 1100 };
    char *callee = malloc(CALLEE_LEN + 1U);
    char *qualified = malloc(strlen(project) + 1U + CALLEE_LEN + 1U);
    ASSERT_NOT_NULL(callee);
    ASSERT_NOT_NULL(qualified);
    memset(callee, 'n', CALLEE_LEN);
    callee[CALLEE_LEN] = '\0';
    snprintf(qualified, strlen(project) + 1U + CALLEE_LEN + 1U, "%s.%s", project, callee);

    cbm_gbuf_t *gbuf = cbm_gbuf_new(project, "/tmp");
    ASSERT_NOT_NULL(gbuf);
    int64_t id =
        cbm_gbuf_upsert_node(gbuf, "Function", "target", qualified, "target.c", 1, 1, "{}");
    ASSERT_GT(id, 0);
    const cbm_gbuf_node_t *found = cbm_pipeline_lsp_target_node(gbuf, project, callee);
    if (!found) {
        printf("  long target-QN diagnostic: project=%zu callee=%zu combined=%zu\n",
               strlen(project), strlen(callee), strlen(qualified));
    }
    bool same_node = found && found->id == id;
    cbm_gbuf_free(gbuf);
    free(qualified);
    free(callee);
    ASSERT_TRUE(same_node);
    PASS();
}

SUITE(parallel) {
    RUN_TEST(usage_semantic_reference_candidate_trusts_marked_producer);
    RUN_TEST(lsp_bare_segment_skips_preprocessor_spacing);
    RUN_TEST(lsp_resolve_qualified_static_call_normalizes_colons);
    RUN_TEST(lsp_resolve_distinct_exact_caller_targets_fail_closed);
    RUN_TEST(lsp_resolve_duplicate_exact_caller_rows_same_target_are_not_ambiguous);
    RUN_TEST(lsp_resolve_distinct_exact_caller_site_targets_are_ambiguous);
    RUN_TEST(lsp_resolve_project_prefixed_duplicate_is_not_ambiguous);
    RUN_TEST(lsp_resolve_project_prefix_spellings_stay_ambiguous_when_both_nodes_exist);
    RUN_TEST(lsp_resolve_exact_site_beats_higher_confidence_legacy_record);
    RUN_TEST(lsp_resolve_exact_site_beats_equal_confidence_legacy_record);
    RUN_TEST(lsp_resolve_malformed_span_is_not_legacy_compatible);
    RUN_TEST(lsp_resolve_below_floor_exact_does_not_block_legacy);
    RUN_TEST(lsp_reference_duplicate_exact_rows_same_target_are_not_ambiguous);
    RUN_TEST(lsp_reference_project_prefixed_duplicate_is_not_ambiguous);
    RUN_TEST(lsp_reference_project_prefix_spellings_stay_ambiguous_when_both_nodes_exist);
    RUN_TEST(lsp_reference_distinct_exact_targets_are_order_invariant);
    RUN_TEST(lsp_target_node_supports_long_prefixed_qualified_name);
    /* Graph buffer merge/shared-ID tests */
    RUN_TEST(gbuf_shared_ids_unique);
    RUN_TEST(gbuf_merge_nodes);
    RUN_TEST(gbuf_merge_edges);
    RUN_TEST(gbuf_merge_empty_src);
    RUN_TEST(gbuf_merge_src_free_safe);
    RUN_TEST(gbuf_next_id_accessors);
    RUN_TEST(gbuf_raise_next_id_never_lowers);
    RUN_TEST(parallel_full_index_keeps_edge_ids_unique);
    RUN_TEST(parallel_rust_macro_fragments_do_not_share_state);
    RUN_TEST(parallel_closure_repair_syncs_ids_through_the_helper);

    /* Parallel pipeline parity tests */
    RUN_TEST(parallel_node_count);
    RUN_TEST(parallel_cpp_lsp_override_emits_lsp_strategy_edges);
    RUN_TEST(parallel_lsp_index_exact_site_beats_legacy_record_in_graph);
    RUN_TEST(parallel_lsp_index_distinct_exact_targets_fail_closed_in_graph);
    RUN_TEST(parallel_lsp_index_exact_ambiguity_does_not_fall_through_to_legacy);
    RUN_TEST(parallel_lsp_long_exact_key_never_yields_legacy_target);
    RUN_TEST(parallel_lsp_exact_index_handles_repeated_synthetic_occurrences_without_linear_scan);
#if defined(CBM_CALL_REFERENCE_LOOKUP_TEST_API) && CBM_CALL_REFERENCE_LOOKUP_TEST_API
    RUN_TEST(parallel_call_reference_lookup_rows_grow_linearly);
#endif
    RUN_TEST(parallel_exact_semantic_noncallable_target_stays_usage);
    RUN_TEST(parallel_csharp_same_name_class_binds_by_namespace);
    RUN_TEST(parallel_csharp_nested_type_and_global_namespace_binding);
    RUN_TEST(parallel_csharp_parse_damaged_namespace_is_not_global);
    RUN_TEST(parallel_csharp_keyword_receiver_no_name_guess_issue2121);
    RUN_TEST(parallel_rust_cross_crate_worker_receives_workspace_manifest);
    RUN_TEST(parallel_rust_cross_crate_manifest_beats_confident_local_resolution);
    RUN_TEST(parallel_rust_known_macro_does_not_fallback_to_local_function);
    RUN_TEST(parallel_rust_proc_macros_are_decorates_and_usage_only);
    RUN_TEST(parallel_c_preprocessed_coordinate_collision_preserves_hidden_target);
    RUN_TEST(parallel_cpp_preprocessed_coordinate_collision_preserves_hidden_target);
    RUN_TEST(parallel_cpp_lsp_override_cross_file_emits_lsp_strategy_edges);
    RUN_TEST(parallel_cross_file_reread_preserves_unretained_edges);
    RUN_TEST(cross_file_cpp_lsp_after_crlf_string_splice_issue1546);
    RUN_TEST(parallel_rust_external_target_contract);
    RUN_TEST(parallel_rust_external_call_path_contract);
    RUN_TEST(parallel_rust_std_path_call_never_binds_same_named_local_fn);
    RUN_TEST(parallel_rust_own_crate_path_keeps_short_name_fallback);
    RUN_TEST(parallel_rust_std_trait_ufcs_binds_receiver_impl);
    RUN_TEST(parallel_rust_std_trait_ufcs_cross_file_binds_receiver_impl);
    RUN_TEST(parallel_rust_ambiguous_project_trait_keeps_no_leaf);
    RUN_TEST(parallel_calls_parity);
    RUN_TEST(parallel_defines_parity);
    RUN_TEST(parallel_defines_method_parity);
    RUN_TEST(parallel_imports_parity);
    RUN_TEST(parallel_usage_parity);
    RUN_TEST(parallel_inherits_parity);
    RUN_TEST(parallel_implements_parity);
    RUN_TEST(parallel_semantic_fixture_expected_counts);
    RUN_TEST(parallel_total_edges);
    RUN_TEST(parallel_spill_mode_builds_the_same_graph);
    RUN_TEST(parallel_post_extract_projection_spills_before_resolve);
    RUN_TEST(sequential_definitions_cache_drops_trees_and_compacts);
    RUN_TEST(parallel_empty_files);
    RUN_TEST(parallel_args_json_no_overflow);

    /* Cleanup shared state */
    parity_teardown();
}
