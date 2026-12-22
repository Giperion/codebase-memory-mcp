/*
 * test_index_format.c — Guard for the persisted index-format boundary (#769).
 *
 * #1108 changed File-node QNs to keep the file extension, so an index written
 * before it holds collided File identities: badge.h/.cpp/.inl all stripped to
 * the same stem and only one File node survived per component. Refreshing such
 * an index incrementally would mint new-format QNs only for the files that
 * happened to change, leaving the old collided node behind — a mixed graph with
 * duplicate nodes and stale edges.
 *
 * A stale-format index must therefore be routed through the existing
 * full-reindex path exactly once, and the rebuilt index must not force a second
 * rebuild on the next unchanged run.
 */
#include "test_framework.h"
#include "repro_harness.h" /* RProj, rh_index_files, rh_count_label, rh_cleanup */
#include "foundation/log.h"
#include <sqlite3.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

/* ── Fixture: one component's siblings + an uncolliding control ─────── */

static const char k_badge_h[] = "class Badge {\n"
                                "public:\n"
                                "    bool isHighlighted() const;\n"
                                "};\n";

static const char k_badge_cpp[] = "#include \"badge.h\"\n"
                                  "bool Badge::isHighlighted() const { return true; }\n";

static const char k_badge_inl[] = "inline int badge_color() { return 1; }\n";

/* help.c shares no stem with anything: a control that isolates the collision as
 * the cause. */
static const char k_help_c[] = "int help(void) { return 0; }\n";

static const RFile k_files[] = {
    {"badge/badge.h", k_badge_h},
    {"badge/badge.cpp", k_badge_cpp},
    {"badge/badge.inl", k_badge_inl},
    {"standalone/help.c", k_help_c},
};
static const int k_nfiles = (int)(sizeof(k_files) / sizeof(k_files[0]));

/* ── Log capture: the routing decision is only visible in the log ───── */

enum { IF_LOG_BUF = 8192 };
static char g_log_buf[IF_LOG_BUF];
static size_t g_log_len;

static void capture_sink(const char *line) {
    size_t n = strlen(line);
    if (g_log_len + n + 2 < sizeof(g_log_buf)) {
        memcpy(g_log_buf + g_log_len, line, n);
        g_log_len += n;
        g_log_buf[g_log_len++] = '\n';
        g_log_buf[g_log_len] = '\0';
    }
}

static void capture_reset(void) {
    g_log_len = 0;
    g_log_buf[0] = '\0';
}

/* Run index_repository through the production MCP flow, capturing the log. */
static char *index_capture(RProj *lp) {
    char args[700];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\"}", lp->tmpdir);
    char *prior = getenv("CBM_CACHE_DIR");
    char *saved = prior ? strdup(prior) : NULL;
    cbm_setenv("CBM_CACHE_DIR", lp->cachedir, 1);
    capture_reset();
    cbm_log_set_sink_ex(capture_sink, CBM_LOG_SINK_TEE);
    char *resp = cbm_mcp_handle_tool(lp->srv, "index_repository", args);
    cbm_log_set_sink(NULL);
    if (saved) {
        cbm_setenv("CBM_CACHE_DIR", saved, 1);
        free(saved);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    return resp;
}
/* ── Test 1: one File node per file, and every file reaches search ──── */

TEST(index_format_siblings_distinct_and_searchable) {
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, k_files, k_nfiles);
    ASSERT_NOT_NULL(store);

    /* One File node per file on disk — not one per component stem. */
    ASSERT_EQ(rh_count_label(store, lp.project, "File"), k_nfiles);

    /* Every file is reachable by its exact path, with its own File node. */
    for (int i = 0; i < k_nfiles; i++) {
        cbm_node_t *nodes = NULL;
        int count = 0;
        int files = 0;
        ASSERT_EQ(cbm_store_find_nodes_by_file(store, lp.project, k_files[i].name, &nodes, &count),
                  CBM_STORE_OK);
        for (int j = 0; j < count; j++) {
            files += strcmp(nodes[j].label, "File") == 0;
        }
        cbm_store_free_nodes(nodes, count);
        ASSERT_EQ(files, 1);
    }

    rh_cleanup(&lp, store);
    PASS();
}

/* ── Test 2: a legacy index rebuilds once, repairs, and settles ─────── */

/* Rewrite the graph into the pre-#1108 shape: the three siblings collapsed onto
 * a single File node keyed by the extension-stripped QN, which is what such an
 * index actually holds on disk. */
static int make_legacy_file_graph(cbm_store_t *store, const char *project, const char *legacy_qn) {
    if (cbm_store_exec(store, "DELETE FROM nodes WHERE label = 'File';") != CBM_STORE_OK) {
        return -1;
    }
    cbm_node_t legacy = {
        .project = project,
        .label = "File",
        .name = "badge.h",
        .qualified_name = legacy_qn,
        .file_path = "badge/badge.h",
        .properties_json = "{\"extension\":\".h\"}",
    };
    return cbm_store_upsert_node(store, &legacy) > 0 ? 0 : -1;
}

TEST(index_format_legacy_index_rebuilds_and_repairs) {
    char legacy_qn[512];
    RProj lp;

    /* Phase 1: index, then discard the query handle. */
    cbm_store_t *q0 = rh_index_files(&lp, k_files, k_nfiles);
    ASSERT_NOT_NULL(q0);
    cbm_store_close(q0);

    /* Phase 2: fabricate a legacy graph through a writable handle. */
    cbm_store_t *w = cbm_store_open_path(lp.dbpath);
    ASSERT_NOT_NULL(w);
    snprintf(legacy_qn, sizeof(legacy_qn), "%s.badge.badge.__file__", lp.project);
    ASSERT_EQ(make_legacy_file_graph(w, lp.project, legacy_qn), 0);
    ASSERT_EQ(cbm_store_set_format_version(w, 0), CBM_STORE_OK);
    cbm_store_close(w);

    cbm_store_t *probe = cbm_store_open_path_query(lp.dbpath);
    if (probe)
        cbm_store_close(probe);

    /* Run 1: stale format forces the full-reindex path. */
    char *resp = index_capture(&lp);
    ASSERT_NOT_NULL(resp);
    if (!strstr(g_log_buf, "format_change_reindex")) {
        free(resp);
        FAIL("a stale-format index was not routed through the full-reindex path");
    }
    if (!strstr(resp, "\"format_migration\":true")) {
        free(resp);
        FAIL("index_repository response did not surface format_migration");
    }
    free(resp);

    /* Phase 3: verify the rebuild through a fresh read handle. */
    cbm_store_t *r1 = cbm_store_open_path(lp.dbpath);
    ASSERT_NOT_NULL(r1);
    cbm_node_t stale = {0};
    ASSERT_EQ(cbm_store_find_node_by_qn(r1, lp.project, legacy_qn, &stale), CBM_STORE_NOT_FOUND);
    cbm_node_free_fields(&stale);
    static const char *k_exts[] = {"h", "cpp", "inl"};
    for (int i = 0; i < 3; i++) {
        char qn[512];
        snprintf(qn, sizeof(qn), "%s.badge.badge.%s.__file__", lp.project, k_exts[i]);
        cbm_node_t n = {0};
        ASSERT_EQ(cbm_store_find_node_by_qn(r1, lp.project, qn, &n), CBM_STORE_OK);
        cbm_node_free_fields(&n);
    }
    ASSERT_EQ(rh_count_label(r1, lp.project, "File"), k_nfiles);
    int fmt = -1;
    ASSERT_EQ(cbm_store_get_format_version(r1, &fmt), CBM_STORE_OK);
    ASSERT_EQ(fmt, CBM_INDEX_FORMAT_VERSION);
    cbm_store_close(r1);

    /* Run 2: unchanged, current format — no second rebuild. */
    resp = index_capture(&lp);
    ASSERT_NOT_NULL(resp);
    if (strstr(g_log_buf, "format_change_reindex")) {
        free(resp);
        FAIL("a current-format index was rebuilt again");
    }
    if (strstr(resp, "format_migration")) {
        free(resp);
        FAIL("format_migration surfaced on an unchanged run");
    }
    free(resp);

    /* Phase 4: final check, then clean up (rh_cleanup closes r2). */
    cbm_store_t *r2 = cbm_store_open_path(lp.dbpath);
    ASSERT_NOT_NULL(r2);
    ASSERT_EQ(rh_count_label(r2, lp.project, "File"), k_nfiles);
    rh_cleanup(&lp, r2);
    PASS();
}

TEST(index_format_version_one_rebuilds) {
    RProj lp;
    cbm_store_t *initial = rh_index_files(&lp, k_files, k_nfiles);
    ASSERT_NOT_NULL(initial);
    cbm_store_close(initial);

    cbm_store_t *writer = cbm_store_open_path(lp.dbpath);
    ASSERT_NOT_NULL(writer);
    ASSERT_EQ(cbm_store_set_format_version(writer, 1), CBM_STORE_OK);
    cbm_store_close(writer);

    char *resp = index_capture(&lp);
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(g_log_buf, "format_change_reindex"));
    ASSERT_NOT_NULL(strstr(resp, "\"format_migration\":true"));
    free(resp);

    cbm_store_t *after_migration = cbm_store_open_path(lp.dbpath);
    ASSERT_NOT_NULL(after_migration);
    int format = -1;
    ASSERT_EQ(cbm_store_get_format_version(after_migration, &format), CBM_STORE_OK);
    ASSERT_EQ(format, CBM_INDEX_FORMAT_VERSION);
    ASSERT_EQ(rh_count_label(after_migration, lp.project, "File"), k_nfiles);
    cbm_store_close(after_migration);

    resp = index_capture(&lp);
    ASSERT_NOT_NULL(resp);
    ASSERT_NULL(strstr(g_log_buf, "format_change_reindex"));
    ASSERT_NULL(strstr(resp, "format_migration"));
    free(resp);
    cbm_store_t *settled = cbm_store_open_path(lp.dbpath);
    ASSERT_NOT_NULL(settled);
    ASSERT_EQ(rh_count_label(settled, lp.project, "File"), k_nfiles);
    rh_cleanup(&lp, settled);
    PASS();
}

/* Format 6 recorded no included files on its lsp_surface rows (#2993). An
 * incremental refresh re-extracts the includers of a changed header from that
 * record, so a format-6 index refreshed in place would keep an includer's
 * edges stale after an edit to its header alone. */
static const RFile k_include_files[] = {
    {"lib/m.h", "#ifndef M_H\n#define M_H\n#define DO_WORK(x) real_target(x)\n#endif\n"},
    {"lib/a.c",
     "#define A_LOCAL 1\n#include \"m.h\"\n\nvoid caller(int v) {\n    DO_WORK(v);\n}\n"},
    {"lib/t.c", "void real_target(int x) { (void)x; }\nvoid other_target(int x) { (void)x; }\n"},
};

/* CALLS edges from the function `caller` to the Function `target`. */
static int include_caller_calls(cbm_store_t *s, const char *target) {
    char sql[512];
    snprintf(sql, sizeof(sql),
             "SELECT COUNT(*) FROM edges e JOIN nodes s ON s.id=e.source_id JOIN nodes t ON "
             "t.id=e.target_id WHERE e.type='CALLS' AND s.name='caller' AND t.name='%s' AND "
             "t.label='Function'",
             target);
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(cbm_store_get_db(s), sql, -1, &st, NULL) != SQLITE_OK) {
        return -1;
    }
    int count = sqlite3_step(st) == SQLITE_ROW ? sqlite3_column_int(st, 0) : -1;
    sqlite3_finalize(st);
    return count;
}

static int include_rows_recorded(cbm_store_t *s) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(cbm_store_get_db(s),
                           "SELECT COUNT(*) FROM lsp_surface WHERE included_files <> ''", -1, &st,
                           NULL) != SQLITE_OK) {
        return -1;
    }
    int count = sqlite3_step(st) == SQLITE_ROW ? sqlite3_column_int(st, 0) : -1;
    sqlite3_finalize(st);
    return count;
}

TEST(index_format_v6_included_files_rebuild) {
    RProj lp;
    cbm_store_t *q0 = rh_index_files(&lp, k_include_files, 3);
    ASSERT_NOT_NULL(q0);
    ASSERT_EQ(include_caller_calls(q0, "real_target"), 1);
    ASSERT_EQ(include_rows_recorded(q0), 1);
    cbm_store_close(q0);

    /* The old shape: no row records the files its lookup read. */
    cbm_store_t *w = cbm_store_open_path(lp.dbpath);
    ASSERT_NOT_NULL(w);
    ASSERT_EQ(sqlite3_exec(cbm_store_get_db(w), "UPDATE lsp_surface SET included_files = ''", NULL,
                           NULL, NULL),
              SQLITE_OK);
    ASSERT_EQ(cbm_store_set_format_version(w, 6), CBM_STORE_OK);
    cbm_store_close(w);

    /* Only the header changes. */
    char path[700];
    snprintf(path, sizeof(path), "%s/lib/m.h", lp.tmpdir);
    FILE *fp = fopen(path, "wb");
    ASSERT_NOT_NULL(fp);
    fputs("#ifndef M_H\n#define M_H\n#define DO_WORK(x) other_target(x)\n#endif\n", fp);
    fclose(fp);

    char *resp = index_capture(&lp);
    ASSERT_NOT_NULL(resp);
    free(resp);
    cbm_store_t *r = cbm_store_open_path(lp.dbpath);
    ASSERT_NOT_NULL(r);
    ASSERT_EQ(include_caller_calls(r, "other_target"), 1);
    ASSERT_EQ(include_caller_calls(r, "real_target"), 0);
    if (!strstr(g_log_buf, "format_change_reindex")) {
        FAIL("a format-6 index was not routed through the full-reindex path");
    }
    ASSERT_EQ(include_rows_recorded(r), 1);
    int format = -1;
    ASSERT_EQ(cbm_store_get_format_version(r, &format), CBM_STORE_OK);
    ASSERT_EQ(format, CBM_INDEX_FORMAT_VERSION);
    rh_cleanup(&lp, r);
    PASS();
}

SUITE(index_format) {
    RUN_TEST(index_format_siblings_distinct_and_searchable);
    RUN_TEST(index_format_legacy_index_rebuilds_and_repairs);
    RUN_TEST(index_format_version_one_rebuilds);
    RUN_TEST(index_format_v6_included_files_rebuild);
}
