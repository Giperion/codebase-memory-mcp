/*
 * test_integration.c — End-to-end integration tests for the pure C pipeline.
 *
 * Creates a temporary project with real source files, indexes it through
 * the full pipeline, then queries the result through MCP tool handlers.
 *
 * This exercises the complete flow: discover → extract → registry → graph
 * buffer → SQLite dump → query. No mocking — real files, real parsing.
 */
#include "../src/foundation/compat.h"
#include "test_framework.h"
#include "test_helpers.h"
#include <mcp/mcp.h>
#include <store/store.h>
#include <pipeline/pipeline.h>
#include <foundation/log.h>
#include <foundation/platform.h>

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <sys/stat.h>

/* ── Test fixture: temp project with one file per language ─────────── */

static char g_tmpdir[256];
static char g_dbpath[512];
static cbm_mcp_server_t *g_srv = NULL;
static char *g_project = NULL;

/* Create source files in temp directory: one per language */
static int create_test_project(void) {
    static const struct {
        const char *name;
        const char *content;
    } files[] = {
        {"main.cpp", "#include <string>\n"
                     "\n"
                     "std::string greet(const std::string &name) {\n"
                     "    return \"Hello \" + name;\n"
                     "}\n"
                     "\n"
                     "std::string farewell(const std::string &name) {\n"
                     "    return \"Goodbye \" + name;\n"
                     "}\n"
                     "\n"
                     "int main() {\n"
                     "    std::string msg = greet(\"World\");\n"
                     "    std::string msg2 = farewell(\"World\");\n"
                     "    return msg == msg2;\n"
                     "}\n"},
        {"utils.c", "int Add(int a, int b) {\n"
                    "    return a + b;\n"
                    "}\n"
                    "\n"
                    "int Multiply(int a, int b) {\n"
                    "    int sum = Add(a, b);\n"
                    "    return sum * 2;\n"
                    "}\n"
                    "\n"
                    "int Compute(int x) {\n"
                    "    return Multiply(x, Add(x, 1));\n"
                    "}\n"},
        {"app.rs", "fn validate(input: &str) -> bool {\n"
                   "    !input.is_empty()\n"
                   "}\n"
                   "\n"
                   "pub fn process(data: &str) -> String {\n"
                   "    if validate(data) {\n"
                   "        return data.to_uppercase();\n"
                   "    }\n"
                   "    String::new()\n"
                   "}\n"},
        {"Shop.cs", "class Shop {\n"
                    "    int Price() { return 1; }\n"
                    "    int Total() { return Price() * 2; }\n"
                    "}\n"},
    };

    snprintf(g_tmpdir, sizeof(g_tmpdir), "/tmp/cbm_integ_XXXXXX");
    if (!cbm_mkdtemp(g_tmpdir))
        return -1;
    cbm_normalize_path_sep(g_tmpdir);

    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        if (th_write_file(TH_PATH(g_tmpdir, files[i].name), files[i].content) != 0)
            return -1;
    }
    return 0;
}

/* Set up: create project, index it through MCP (production flow) */
static int integration_setup(void) {
    if (create_test_project() != 0)
        return -1;

    /* Derive project name (same logic the pipeline uses) */
    g_project = cbm_project_name_from_path(g_tmpdir);
    if (!g_project)
        return -1;

    /* Build db path for direct store queries (pipeline writes here) */
    const char *cache_dir = cbm_resolve_cache_dir();
    int dbpath_length =
        cache_dir ? snprintf(g_dbpath, sizeof(g_dbpath), "%s/%s.db", cache_dir, g_project) : -1;
    if (dbpath_length <= 0 || (size_t)dbpath_length >= sizeof(g_dbpath) ||
        !cbm_mkdir_p(cache_dir, 0700)) {
        return -1;
    }

    /* Remove stale db from previous test runs */
    unlink(g_dbpath);

    /* Create MCP server, then index through it (production flow):
     *   1. Server starts with in-memory store
     *   2. index_repository closes in-memory store
     *   3. Pipeline runs → dumps to ~/.cache/.../<project>.db
     *   4. Server reopens from that db
     * This exercises the exact same path as real usage. */
    g_srv = cbm_mcp_server_new(NULL);
    if (!g_srv)
        return -1;

    /* Index our temp project via MCP tool handler */
    char args[512];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\"}", g_tmpdir);
    char *resp = cbm_mcp_handle_tool(g_srv, "index_repository", args);
    if (!resp)
        return -1;

    /* Verify indexing succeeded */
    bool ok = strstr(resp, "indexed") != NULL;
    free(resp);
    return ok ? 0 : -1;
}

static void integration_teardown(void) {
    if (g_srv) {
        cbm_mcp_server_free(g_srv);
        g_srv = NULL;
    }
    free(g_project);
    g_project = NULL;

    /* Clean up temp project */
    th_rmtree(g_tmpdir);

    /* Clean up cache db */
    unlink(g_dbpath);
    char wal[520], shm[520];
    snprintf(wal, sizeof(wal), "%s-wal", g_dbpath);
    snprintf(shm, sizeof(shm), "%s-shm", g_dbpath);
    unlink(wal);
    unlink(shm);
}

/* ══════════════════════════════════════════════════════════════════
 *  PIPELINE INTEGRATION TESTS
 * ══════════════════════════════════════════════════════════════════ */

/* Helper: call a tool and return response JSON. Caller must free(). */
static char *call_tool(const char *tool, const char *args) {
    if (!g_srv)
        return NULL;
    return cbm_mcp_handle_tool(g_srv, tool, args);
}

TEST(integ_index_has_nodes) {
    /* Open the indexed db directly and check node counts */
    cbm_store_t *store = cbm_store_open_path_existing(g_dbpath);
    ASSERT_NOT_NULL(store);

    int nodes = cbm_store_count_nodes(store, g_project);
    /* We expect: 4 File nodes + 2+ Function/Method nodes per file +
     * Folder/Package/Module nodes. Should be at least 8. */
    ASSERT_TRUE(nodes >= 8);

    cbm_store_close(store);
    PASS();
}

TEST(integ_index_has_edges) {
    cbm_store_t *store = cbm_store_open_path_existing(g_dbpath);
    ASSERT_NOT_NULL(store);

    int edges = cbm_store_count_edges(store, g_project);
    /* We expect CONTAINS_FILE edges + CALLS edges + others */
    ASSERT_TRUE(edges >= 3);

    cbm_store_close(store);
    PASS();
}

TEST(integ_index_has_functions) {
    cbm_store_t *store = cbm_store_open_path_existing(g_dbpath);
    ASSERT_NOT_NULL(store);

    cbm_node_t *funcs = NULL;
    int count = 0;
    int rc = cbm_store_find_nodes_by_label(store, g_project, "Function", &funcs, &count);
    ASSERT_EQ(rc, CBM_STORE_OK);
    /* C++: greet, farewell, main. C: Add, Multiply, Compute. Rust: validate, process */
    ASSERT_EQ(count, 8);

    /* Verify some function names exist */
    bool found_greet = false, found_add = false, found_validate = false;
    for (int i = 0; i < count; i++) {
        if (funcs[i].name && strcmp(funcs[i].name, "greet") == 0)
            found_greet = true;
        if (funcs[i].name && strcmp(funcs[i].name, "Add") == 0)
            found_add = true;
        if (funcs[i].name && strcmp(funcs[i].name, "validate") == 0)
            found_validate = true;
    }
    ASSERT_TRUE(found_greet);
    ASSERT_TRUE(found_add);
    ASSERT_TRUE(found_validate);

    cbm_store_free_nodes(funcs, count);
    cbm_store_close(store);
    PASS();
}

TEST(integ_index_has_files) {
    cbm_store_t *store = cbm_store_open_path_existing(g_dbpath);
    ASSERT_NOT_NULL(store);

    static const char *const want[] = {"main.cpp", "utils.c", "app.rs", "Shop.cs"};
    enum { FILES = 4 };
    cbm_node_t *files = NULL;
    int count = 0;
    int rc = cbm_store_find_nodes_by_label(store, g_project, "File", &files, &count);
    ASSERT_EQ(rc, CBM_STORE_OK);
    ASSERT_EQ(count, FILES);
    for (int w = 0; w < FILES; w++) {
        bool found = false;
        for (int i = 0; i < count; i++) {
            found = found || (files[i].file_path && strcmp(files[i].file_path, want[w]) == 0);
        }
        ASSERT_TRUE(found);
    }

    cbm_store_free_nodes(files, count);
    cbm_store_close(store);
    PASS();
}

TEST(integ_index_has_calls) {
    cbm_store_t *store = cbm_store_open_path_existing(g_dbpath);
    ASSERT_NOT_NULL(store);

    int call_count = cbm_store_count_edges_by_type(store, g_project, "CALLS");
    /* C++: main→greet, main→farewell
     * C: Multiply→Add, Compute→Multiply, Compute→Add
     * Rust: process→validate
     * C#: Total→Price */
    ASSERT_TRUE(call_count >= 7);

    cbm_store_close(store);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  MCP TOOL HANDLER INTEGRATION
 * ══════════════════════════════════════════════════════════════════ */

TEST(integ_mcp_list_projects) {
    char *resp = call_tool("list_projects", "{}");
    ASSERT_NOT_NULL(resp);
    /* Should contain the project name derived from temp path */
    ASSERT_NOT_NULL(strstr(resp, "project"));
    free(resp);
    PASS();
}

TEST(integ_mcp_search_graph_by_label) {
    char args[256];
    snprintf(args, sizeof(args), "{\"label\":\"Function\",\"project\":\"%s\",\"limit\":20}",
             g_project);

    char *resp = call_tool("search_graph", args);
    ASSERT_NOT_NULL(resp);
    /* Should return function nodes */
    ASSERT_NOT_NULL(strstr(resp, "Function"));
    /* Should contain our known functions */
    ASSERT_NOT_NULL(strstr(resp, "greet"));
    free(resp);
    PASS();
}

TEST(integ_mcp_search_graph_by_name) {
    char args[256];
    snprintf(args, sizeof(args), "{\"name_pattern\":\".*Add.*\",\"project\":\"%s\"}", g_project);

    char *resp = call_tool("search_graph", args);
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "Add"));
    free(resp);
    PASS();
}

TEST(integ_mcp_trace_path) {
    /* Trace outbound calls from Compute → should reach Add and Multiply */
    char args[256];
    snprintf(args, sizeof(args),
             "{\"function_name\":\"Compute\",\"project\":\"%s\","
             "\"direction\":\"outbound\",\"depth\":3}",
             g_project);

    char *resp = call_tool("trace_path", args);
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "Multiply"));
    ASSERT_NOT_NULL(strstr(resp, "Add"));
    free(resp);
    PASS();
}

TEST(integ_mcp_index_status) {
    char args[128];
    snprintf(args, sizeof(args), "{\"project\":\"%s\"}", g_project);

    char *resp = call_tool("index_status", args);
    ASSERT_NOT_NULL(resp);
    /* Should show indexed status with node/edge counts */
    ASSERT_NOT_NULL(strstr(resp, g_project));
    free(resp);
    PASS();
}

TEST(integ_mcp_delete_project) {
    /* Delete the project and verify it's gone */
    char args[256];
    snprintf(args, sizeof(args), "{\"project\":\"%s\"}", g_project);

    char *resp = call_tool("delete_project", args);
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "deleted"));
    free(resp);
    ASSERT_FALSE(cbm_file_exists(g_dbpath));
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  PIPELINE DIRECT API TESTS
 * ══════════════════════════════════════════════════════════════════ */

TEST(integ_pipeline_fqn_compute) {
    char *fqn = cbm_pipeline_fqn_compute("myproject", "src/utils.c", "Add");
    ASSERT_NOT_NULL(fqn);
    ASSERT_STR_EQ(fqn, "myproject.src.utils.Add");
    free(fqn);
    PASS();
}

TEST(integ_pipeline_fqn_module) {
    char *fqn = cbm_pipeline_fqn_module("myproject", "src/utils.c");
    ASSERT_NOT_NULL(fqn);
    ASSERT_STR_EQ(fqn, "myproject.src.utils");
    free(fqn);
    PASS();
}

TEST(integ_pipeline_project_name) {
    char *name = cbm_project_name_from_path("/home/user/my-project");
    ASSERT_NOT_NULL(name);
    /* Should contain "my-project" or a sanitized version */
    ASSERT_NOT_NULL(strstr(name, "my-project"));
    free(name);
    PASS();
}

TEST(integ_pipeline_cancel) {
    /* Create and immediately cancel a pipeline */
    cbm_pipeline_t *p = cbm_pipeline_new(g_tmpdir, NULL, CBM_MODE_FULL);
    ASSERT_NOT_NULL(p);

    cbm_pipeline_cancel(p);
    int rc = cbm_pipeline_run(p);
    /* Should return -1 (cancelled) or complete with partial results */
    /* Either way, it shouldn't crash */
    (void)rc;

    cbm_pipeline_free(p);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  STORE QUERY INTEGRATION
 * ══════════════════════════════════════════════════════════════════ */

TEST(integ_store_search_by_degree) {
    cbm_store_t *store = cbm_store_open_path_existing(g_dbpath);
    ASSERT_NOT_NULL(store);

    /* Find functions with at least 1 outbound call */
    cbm_search_params_t params = {0};
    params.project = g_project;
    params.label = "Function";
    params.min_degree = 1;
    params.max_degree = -1;
    params.limit = 10;

    cbm_search_output_t out = {0};
    int rc = cbm_store_search(store, &params, &out);
    ASSERT_EQ(rc, CBM_STORE_OK);
    /* main, Multiply, Compute, process should all have outbound calls */
    ASSERT_TRUE(out.count >= 1);

    cbm_store_search_free(&out);
    cbm_store_close(store);
    PASS();
}

TEST(integ_store_find_by_file) {
    cbm_store_t *store = cbm_store_open_path_existing(g_dbpath);
    ASSERT_NOT_NULL(store);

    cbm_node_t *nodes = NULL;
    int count = 0;
    int rc = cbm_store_find_nodes_by_file(store, g_project, "main.cpp", &nodes, &count);
    ASSERT_EQ(rc, CBM_STORE_OK);
    /* main.cpp should have: greet, farewell, main functions + Module node */
    ASSERT_TRUE(count >= 3);

    cbm_store_free_nodes(nodes, count);
    cbm_store_close(store);
    PASS();
}

TEST(integ_store_bfs_traversal) {
    cbm_store_t *store = cbm_store_open_path_existing(g_dbpath);
    ASSERT_NOT_NULL(store);

    /* Find a function node to start BFS from */
    cbm_node_t *results = NULL;
    int count = 0;
    cbm_store_find_nodes_by_name(store, g_project, "Multiply", &results, &count);

    ASSERT_EQ(count, 1);
    /* BFS outbound from Multiply */
    cbm_traverse_result_t trav = {0};
    int rc =
        cbm_store_bfs(store, results[0].id, "outbound", (const char *[]){"CALLS"}, 1, 3, 20, &trav);
    ASSERT_EQ(rc, CBM_STORE_OK);
    /* Should visit at least Add */
    ASSERT_TRUE(trav.visited_count >= 1);
    cbm_store_traverse_free(&trav);

    cbm_store_free_nodes(results, count);
    cbm_store_close(store);
    PASS();
}

/* bfs_collect_edges built its visited-ID set into a fixed 4KB string: past
 * ~340-1100 visited nodes (id-width dependent) the id list was SILENTLY cut,
 * so trace edges (and data_flow args) vanished — and a partially-written id
 * could even match an UNRELATED node, admitting wrong edges. GUARD: a star of
 * 1200 callers (id string ≈ 4.6KB) must surface every edge. RED on the fixed
 * buffer, GREEN with the temp-table join. */
TEST(store_bfs_edges_survive_large_visited_set) {
    cbm_store_t *s = cbm_store_open_memory();
    ASSERT_NOT_NULL(s);
    ASSERT_EQ(cbm_store_upsert_project(s, "star", "/tmp/star"), CBM_STORE_OK);

    cbm_node_t hub = {0};
    hub.project = "star";
    hub.label = "Function";
    hub.name = "hub";
    hub.qualified_name = "star.hub";
    hub.file_path = "hub.c";
    int64_t hub_id = cbm_store_upsert_node(s, &hub);
    ASSERT_GT(hub_id, 0);

    enum { SPOKES = 1200 };
    for (int i = 0; i < SPOKES; i++) {
        char nm[32];
        char qn[64];
        snprintf(nm, sizeof(nm), "caller_%04d", i);
        snprintf(qn, sizeof(qn), "star.caller_%04d", i);
        cbm_node_t sp = {0};
        sp.project = "star";
        sp.label = "Function";
        sp.name = nm;
        sp.qualified_name = qn;
        sp.file_path = "spokes.c";
        int64_t sid = cbm_store_upsert_node(s, &sp);
        ASSERT_GT(sid, 0);
        cbm_edge_t e = {0};
        e.project = "star";
        e.source_id = sid;
        e.target_id = hub_id;
        e.type = "CALLS";
        ASSERT_GT(cbm_store_insert_edge(s, &e), 0); /* returns the edge id */
    }

    cbm_traverse_result_t tr = {0};
    ASSERT_EQ(cbm_store_bfs(s, hub_id, "inbound", NULL, 0, 1, SPOKES + 10, &tr), CBM_STORE_OK);
    ASSERT_EQ(tr.visited_count, SPOKES);
    /* Every caller->hub edge must be collected — none silently dropped. */
    ASSERT_EQ(tr.edge_count, SPOKES);

    cbm_store_traverse_free(&tr);
    cbm_store_close(s);
    PASS();
}

/* #411: index_repository silently drops entire subtrees with no record.
 * Moderate/fast mode applies FAST_SKIP_DIRS (tools/scripts/bin/docs/...) and ALL
 * modes apply ALWAYS_SKIP_DIRS (node_modules/...), so files are excluded from the
 * graph — but the response only reports nodes/edges/status, giving the user no
 * way to know which subtrees were dropped (the reporter lost a 47-file tools/).
 * Desired (maintainer): a COMPACT per-directory summary of excluded files (dir +
 * count, not a verbose per-file list) surfaced in the index result for any mode.
 */
TEST(index_reports_excluded_subtrees_issue411) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_excl_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));

    char path[512];
    /* one real source file ... */
    snprintf(path, sizeof(path), "%s/app.c", tmp);
    FILE *f = fopen(path, "wb");
    ASSERT_NOT_NULL(f);
    fputs("int app(void) { return 1; }\n", f);
    fclose(f);
    /* ... and a node_modules subtree that is excluded in EVERY mode. */
    snprintf(path, sizeof(path), "%s/node_modules", tmp);
    cbm_mkdir_p(path, 0755);
    snprintf(path, sizeof(path), "%s/node_modules/dep.c", tmp);
    f = fopen(path, "wb");
    ASSERT_NOT_NULL(f);
    fputs("int dep(void) { return 2; }\n", f);
    fclose(f);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    char args[600];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\"}", tmp);
    char *resp = cbm_mcp_handle_tool(srv, "index_repository", args);
    ASSERT_NOT_NULL(resp);

    /* The dropped node_modules/dep.c must be reported somewhere compact in the
     * response so the user knows it wasn't indexed. */
    bool reports_excluded = strstr(resp, "excluded") != NULL || strstr(resp, "skipped") != NULL;
    free(resp);
    cbm_mcp_server_free(srv);
    th_rmtree(tmp);
    ASSERT_TRUE(reports_excluded);
    PASS();
}

SUITE(integration) {
    RUN_TEST(index_reports_excluded_subtrees_issue411);
    /* Set up: create temp project and index it */
    if (integration_setup() != 0) {
        /* A suite that cannot establish its preconditions has FAILED, not
         * "skipped" — surface it as a single red failure (no-skips policy). */
        printf("  %sFAIL%s %s:%d: %s\n", tf_red(), tf_reset(), __FILE__, __LINE__,
               "integration_setup failed");
        tf_fail_count++;
        integration_teardown();
        return;
    }

    /* Pipeline result validation */
    RUN_TEST(integ_index_has_nodes);
    RUN_TEST(integ_index_has_edges);
    RUN_TEST(integ_index_has_functions);
    RUN_TEST(integ_index_has_files);
    RUN_TEST(integ_index_has_calls);

    /* MCP tool handler validation */
    RUN_TEST(integ_mcp_list_projects);
    RUN_TEST(integ_mcp_search_graph_by_label);
    RUN_TEST(integ_mcp_search_graph_by_name);
    RUN_TEST(integ_mcp_trace_path);
    RUN_TEST(integ_mcp_index_status);

    /* Store query validation */
    RUN_TEST(integ_store_search_by_degree);
    RUN_TEST(integ_store_find_by_file);
    RUN_TEST(integ_store_bfs_traversal);
    RUN_TEST(store_bfs_edges_survive_large_visited_set);

    /* Pipeline API tests (no db needed) */
    RUN_TEST(integ_pipeline_fqn_compute);
    RUN_TEST(integ_pipeline_fqn_module);
    RUN_TEST(integ_pipeline_project_name);
    RUN_TEST(integ_pipeline_cancel);

    /* Destructive tests (run last!) */
    RUN_TEST(integ_mcp_delete_project);

    /* Teardown */
    integration_teardown();
}
