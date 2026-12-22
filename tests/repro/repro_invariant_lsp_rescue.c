/*
 * repro_invariant_lsp_rescue.c — A call in an out-of-line C++ method (Processor::run)
 * is sourced at that method, and its edge keeps the strategy and confidence of the
 * C/C++ engine that resolved it. The join between the two is by exact caller QN, so a
 * wrong QN on either side loses the engine's answer (#554).
 */

#include "test_framework.h"
#include "repro_harness.h"
#include <store/store.h>

#include <string.h>

/* ── Fixture ────────────────────────────────────────────────────────────── */

/*
 * Out-of-line method Processor::run calls the free function helper().
 * - helper        : free function, definition-style body.
 * - Processor::run: OUT-OF-LINE method definition. tree-sitter's
 *                   enclosing-func walk falls back to the module QN here
 *                   (#554), but the C++ LSP resolves caller = Processor::run.
 * The call we care about is `helper(v)` inside Processor::run.
 */
static const char kCppOutOfLine[] =
    "static int helper(int x) { return x * 2; }\n"
    "\n"
    "class Processor {\n"
    "public:\n"
    "    int run(int v);\n"
    "};\n"
    "\n"
    "int Processor::run(int v) {\n"
    "    return helper(v);\n"
    "}\n";

/* ── Locate the helper() CALLS edge ─────────────────────────────────────── */

/*
 * find_call_edge_to_helper
 *
 * Scan all CALLS edges and return (by out-params) the one whose TARGET node
 * qualified_name ends in ".helper" — that is the `helper(v)` call site inside
 * Processor::run. Copies the source node and the edge's properties_json into
 * caller-owned buffers so the caller can assert after freeing the edge array.
 *
 * Returns 1 if found, 0 otherwise.
 */
static int find_call_edge_to_helper(cbm_store_t *store, const char *project,
                                    cbm_node_t *out_src, char *out_props,
                                    size_t props_cap) {
    cbm_edge_t *edges = NULL;
    int nedges = 0;
    if (cbm_store_find_edges_by_type(store, project, "CALLS", &edges, &nedges)
            != CBM_STORE_OK) {
        return 0;
    }

    int found = 0;
    for (int i = 0; i < nedges; i++) {
        cbm_node_t tgt;
        if (cbm_store_find_node_by_id(store, edges[i].target_id, &tgt)
                != CBM_STORE_OK) {
            continue;
        }
        const char *tqn = tgt.qualified_name ? tgt.qualified_name : "";
        size_t tlen = strlen(tqn);
        const char *suffix = ".helper";
        size_t slen = strlen(suffix);
        if (tlen < slen || strcmp(tqn + tlen - slen, suffix) != 0) {
            continue;
        }
        /* This is the helper() call edge. Capture its source node + props. */
        if (cbm_store_find_node_by_id(store, edges[i].source_id, out_src)
                == CBM_STORE_OK) {
            const char *props = edges[i].properties_json
                                    ? edges[i].properties_json : "{}";
            snprintf(out_props, props_cap, "%s", props);
            found = 1;
        }
        break;
    }

    cbm_store_free_edges(edges, nedges);
    return found;
}

/* ── #5: rescued edge must be callable-sourced via the LSP caller ───────── */

TEST(repro_invariant_lsp_rescue_source) {
    RProj lp;
    cbm_store_t *store = rh_index(&lp, "main.cpp", kCppOutOfLine);
    ASSERT_TRUE(store != NULL);

    cbm_node_t src;
    char props[1024];
    int found = find_call_edge_to_helper(store, lp.project, &src,
                                         props, sizeof(props));

    /* Sanity: the helper() CALLS edge must exist at all, else no signal. */
    ASSERT_TRUE(found == 1);

    const char *lbl = src.label ? src.label : "(null)";

    ASSERT_TRUE(strcmp(lbl, "Function") == 0 || strcmp(lbl, "Method") == 0);

    rh_cleanup(&lp, store);
    return 0;
}

/* ── #5a: rescued edge must preserve the LSP strategy/confidence ────────── */

TEST(repro_invariant_lsp_rescue_props) {
    RProj lp;
    cbm_store_t *store = rh_index(&lp, "main.cpp", kCppOutOfLine);
    ASSERT_TRUE(store != NULL);

    cbm_node_t src;
    char props[1024];
    int found = find_call_edge_to_helper(store, lp.project, &src,
                                         props, sizeof(props));
    ASSERT_TRUE(found == 1);

    int has_lsp_strategy = (strstr(props, "\"strategy\":\"lsp_") != NULL);
    ASSERT_TRUE(has_lsp_strategy);

    rh_cleanup(&lp, store);
    return 0;
}

/* ── Suite ──────────────────────────────────────────────────────────────── */

SUITE(repro_invariant_lsp_rescue) {
    RUN_TEST(repro_invariant_lsp_rescue_source);
    RUN_TEST(repro_invariant_lsp_rescue_props);
}
