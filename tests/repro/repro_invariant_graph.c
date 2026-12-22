/*
 * repro_invariant_graph.c — Skipped directories stay out of the file list; no edge has a
 * missing endpoint.
 */

#include "test_framework.h"
#include "repro_harness.h"
#include <store/store.h>
#include <discover/discover.h>

#include <string.h>
#include <stdlib.h>
#include <stdio.h>

TEST(invariant_discovery_hygiene) {
    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "%s/cbm_inv_disc_XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(tmpdir));

    /* control file — must be present after discovery */
    ASSERT_EQ(0, th_write_file(TH_PATH(tmpdir, "main.cpp"),
                               "int main() { return 0; }\n"));

    /* A worktree copy of the sources. */
    ASSERT_EQ(0, th_write_file(
        TH_PATH(tmpdir, ".claude-worktrees/stale/x.cpp"),
        "void stale() {}\n"));

    /* Other directories that are never source. */
    ASSERT_EQ(0, th_write_file(TH_PATH(tmpdir, ".git/HEAD"),
                               "ref: refs/heads/main\n"));
    ASSERT_EQ(0, th_write_file(TH_PATH(tmpdir, "node_modules/dep/index.c"),
                               "int dep;\n"));
    ASSERT_EQ(0, th_write_file(TH_PATH(tmpdir, ".claude/hook.c"),
                               "int hook;\n"));

    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(tmpdir, NULL, &files, &count);
    ASSERT_EQ(0, rc);

    bool main_found = false;
    bool worktree_found = false;
    bool git_found = false;
    bool node_modules_found = false;
    bool claude_found = false;

    for (int i = 0; i < count; i++) {
        const char *rp = files[i].rel_path;
        if (strcmp(rp, "main.cpp") == 0) {
            main_found = true;
        }
        if (strncmp(rp, ".claude-worktrees/", 18) == 0) {
            worktree_found = true;
        }
        if (strncmp(rp, ".git/", 5) == 0) {
            git_found = true;
        }
        if (strncmp(rp, "node_modules/", 13) == 0) {
            node_modules_found = true;
        }
        if (strncmp(rp, ".claude/", 8) == 0) {
            claude_found = true;
        }
    }
    cbm_discover_free(files, count);
    th_rmtree(tmpdir);

    /* Control: main.cpp must always be discovered */
    ASSERT_TRUE(main_found);

    ASSERT_FALSE(git_found);
    ASSERT_FALSE(node_modules_found);
    ASSERT_FALSE(claude_found);

    ASSERT_FALSE(worktree_found);

    PASS();
}

/* Edges of the type with an endpoint that has no node; -1 on a query error. */
static int count_dangling_edges(cbm_store_t *store, const char *project,
                                const char *edge_type) {
    cbm_edge_t *edges = NULL;
    int edge_count = 0;
    int rc = cbm_store_find_edges_by_type(store, project, edge_type,
                                          &edges, &edge_count);
    if (rc != CBM_STORE_OK) {
        return -1;
    }

    int dangling = 0;
    for (int i = 0; i < edge_count; i++) {
        cbm_node_t src_node;
        cbm_node_t tgt_node;
        if (cbm_store_find_node_by_id(store, edges[i].source_id,
                                      &src_node) != CBM_STORE_OK) {
            dangling++;
        }
        if (cbm_store_find_node_by_id(store, edges[i].target_id,
                                      &tgt_node) != CBM_STORE_OK) {
            dangling++;
        }
    }
    cbm_store_free_edges(edges, edge_count);
    return dangling;
}

TEST(invariant_no_dangling_edges) {
    static const RFile files[] = {
        {"callee.h", "inline int greet(int n) { return n; }\n"},
        {"caller.cpp", "#include \"callee.h\"\nint run() { return greet(1); }\n"},
        {"Util.cs", "namespace App.Util { public class Tool { public static int F() { return 1; } } }\n"},
        {"Main.cs", "using App.Util;\nnamespace App { class M { int Run() { return Tool.F(); } } }\n"},
    };
    static const int nfiles = (int)(sizeof(files) / sizeof(files[0]));

    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, files, nfiles);
    ASSERT_NOT_NULL(store);

    int d_calls = count_dangling_edges(store, lp.project, "CALLS");
    int d_imports = count_dangling_edges(store, lp.project, "IMPORTS");
    int d_contains = count_dangling_edges(store, lp.project, "CONTAINS_FILE");

    /* All three must succeed (non-negative) */
    ASSERT_GTE(d_calls, 0);
    ASSERT_GTE(d_imports, 0);
    ASSERT_GTE(d_contains, 0);

    int calls = cbm_store_count_edges_by_type(store, lp.project, "CALLS");
    int imports = cbm_store_count_edges_by_type(store, lp.project, "IMPORTS");
    rh_cleanup(&lp, store);
    ASSERT_GTE(calls, 2);
    ASSERT_GTE(imports, 2);

    ASSERT_EQ(d_calls, 0);
    ASSERT_EQ(d_imports, 0);
    ASSERT_EQ(d_contains, 0);

    PASS();
}

/* ── Suite ──────────────────────────────────────────────────────────────── */

SUITE(repro_invariant_graph) {
    RUN_TEST(invariant_discovery_hygiene);
    RUN_TEST(invariant_no_dangling_edges);
}
