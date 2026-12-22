/*
 * repro_invariant_calls.c — When every call site is inside a function or method body,
 * every CALLS edge must be sourced at a Function or Method node, never at a Module.
 */

#include "test_framework.h"
#include "repro_harness.h"
#include <store/store.h>

#include <string.h>

/* ── Shared runner ──────────────────────────────────────────────────────── */

/*
 * assert_calls_callable_sourced
 *
 * Index `files[0..nfiles)` through the production pipeline, collect all CALLS
 * edges, and assert that each edge's source node has label "Function" or
 * "Method" (never "Module").
 *
 * Returns 0 (PASS) when the invariant holds.
 * Returns 1 (FAIL) when one or more Module-sourced CALLS edges are found.
 *
 * lang_tag is a human-readable string used in failure messages only.
 */
static int assert_calls_callable_sourced(const char *lang_tag,
                                         const RFile *files, int nfiles) {
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, files, nfiles);
    if (!store) {
        printf("  %sFAIL%s  [%s] rh_index_files returned NULL\n",
               "\033[31m", "\033[0m", lang_tag);
        return 1;
    }

    cbm_edge_t *edges   = NULL;
    int         nedges  = 0;
    int rc = cbm_store_find_edges_by_type(store, lp.project, "CALLS",
                                          &edges, &nedges);
    if (rc != CBM_STORE_OK) {
        printf("  %sFAIL%s  [%s] cbm_store_find_edges_by_type rc=%d\n",
               "\033[31m", "\033[0m", lang_tag, rc);
        rh_cleanup(&lp, store);
        return 1;
    }

    /*
     * We must find at least one CALLS edge — a fixture with zero calls would
     * trivially satisfy the invariant and give no signal. Treat zero edges as
     * a test-setup problem, not a pass.
     */
    if (nedges == 0) {
        printf("  %sFAIL%s  [%s] no CALLS edges found (fixture problem: "
               "expected >= 1)\n",
               "\033[31m", "\033[0m", lang_tag);
        cbm_store_free_edges(edges, nedges);
        rh_cleanup(&lp, store);
        return 1;
    }

    int module_sourced = 0;
    for (int i = 0; i < nedges; i++) {
        cbm_node_t src;
        if (cbm_store_find_node_by_id(store, edges[i].source_id, &src)
                != CBM_STORE_OK) {
            continue; /* dangling edge — ignore for this invariant */
        }
        const char *lbl = src.label ? src.label : "(null)";
        if (strcmp(lbl, "Function") != 0 && strcmp(lbl, "Method") != 0) {
            module_sourced++;
        }
    }

    cbm_store_free_edges(edges, nedges);
    rh_cleanup(&lp, store);

    if (module_sourced > 0) {
        printf("  %sFAIL%s  [%s] %d/%d CALLS edge(s) sourced at non-callable "
               "node (expected 0 module-sourced)\n",
               "\033[31m", "\033[0m", lang_tag, module_sourced, nedges);
        return 1;
    }
    return 0; /* all edges callable-sourced */
}

/* ── C ──────────────────────────────────────────────────────────────────── */

TEST(repro_invariant_calls_c) {
    static const char src[] =
        "static int add(int a, int b) { return a + b; }\n"
        "\n"
        "int compute(int x) {\n"
        "    return add(x, 1);\n"
        "}\n";

    static const RFile files[] = {
        { "main.c", src },
    };
    return assert_calls_callable_sourced("C",
        files, (int)(sizeof(files) / sizeof(files[0])));
}

/* ── C++ ────────────────────────────────────────────────────────────────── */

TEST(repro_invariant_calls_cpp) {
    static const char src[] =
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

    static const RFile files[] = {
        { "main.cpp", src },
    };
    return assert_calls_callable_sourced("C++",
        files, (int)(sizeof(files) / sizeof(files[0])));
}

/* ── C# ─────────────────────────────────────────────────────────────────── */

TEST(repro_invariant_calls_csharp) {
    static const char src[] =
        "public class Calculator {\n"
        "    private int Add(int a, int b) {\n"
        "        return a + b;\n"
        "    }\n"
        "\n"
        "    public int Compute(int x) {\n"
        "        return Add(x, 1);\n"
        "    }\n"
        "}\n";

    static const RFile files[] = {
        { "Calculator.cs", src },
    };
    return assert_calls_callable_sourced("C#",
        files, (int)(sizeof(files) / sizeof(files[0])));
}

/* ── Rust ───────────────────────────────────────────────────────────────── */

TEST(repro_invariant_calls_rust) {
    static const char src[] =
        "fn add(a: i32, b: i32) -> i32 {\n"
        "    a + b\n"
        "}\n"
        "\n"
        "fn compute(x: i32) -> i32 {\n"
        "    add(x, 1)\n"
        "}\n";

    static const RFile files[] = {
        { "main.rs", src },
    };
    return assert_calls_callable_sourced("Rust",
        files, (int)(sizeof(files) / sizeof(files[0])));
}

/* ── Suite ──────────────────────────────────────────────────────────────── */

SUITE(repro_invariant_calls) {
    RUN_TEST(repro_invariant_calls_c);
    RUN_TEST(repro_invariant_calls_cpp);
    RUN_TEST(repro_invariant_calls_csharp);
    RUN_TEST(repro_invariant_calls_rust);
}
