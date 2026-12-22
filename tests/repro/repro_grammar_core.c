/*
 * repro_grammar_core.c -- Per-language INVARIANT battery: C, C++, Rust, C#.
 *
 * Each test runs the SAME battery against a tiny idiomatic fixture for its
 * language (a function/method that CALLS another function strictly inside its
 * body, a class/struct where the language has one, and an import/include).
 *
 * SINGLE-FILE (cbm_extract_file, via inv_rx + inv_count_* helpers):
 *   1. extract-clean   : a result without has_error
 *   2. labels-valid    : every def label is in the known label set
 *   3. fqn-wellformed  : no empty/".."/leading or trailing '.'/whitespace QNs
 *   4. ranges-valid    : start_line >= 1 and start_line <= end_line
 *   5. defs-present    : the function/class written in the fixture is extracted
 *   6. calls-extracted : the in-body call was captured
 *
 * FULL-PIPELINE (rh_index_files -> cbm_store_t*, via inv_count_* store helpers):
 *   7. callable-sourcing : every in-body call is sourced at a Function/Method
 *                          node, NEVER at a Module node
 *   8. no-dangling       : every CALLS edge resolves both endpoints
 */

#include "test_framework.h"
#include "repro_invariant_lib.h"
#include <store/store.h>

#include <stdio.h>
#include <string.h>

/* ── Shared single-file battery (dimensions 1-6) ────────────────────────────
 *
 * Runs the six single-file invariants against one fixture. Returns 0 when all
 * pass, 1 otherwise (printing a per-dimension FAIL line). lang_tag is for
 * diagnostics only. expect_label / expect_label2 are def labels the fixture is
 * guaranteed to produce (e.g. "Function" and "Class"/"Struct"); pass NULL for
 * expect_label2 when the language has no class/struct in the fixture. callee is
 * the in-body callee name that must appear in the extracted calls.
 */
static int single_file_battery(const char *lang_tag, const char *src,
                               CBMLanguage lang, const char *file,
                               const char *expect_label,
                               const char *expect_label2, const char *callee) {
    const char *RED = tf_red();
    const char *RST = tf_reset();
    int fails = 0;

    /* 1. extract-clean -- must hold before anything else is meaningful. */
    if (inv_extract_clean(src, lang, file) != 1) {
        printf("  %sFAIL%s  [%s] extract-clean: NULL result or has_error set\n",
               RED, RST, lang_tag);
        return 1; /* nothing else can be trusted */
    }

    CBMFileResult *r = inv_rx(src, lang, file);
    if (!r) {
        printf("  %sFAIL%s  [%s] inv_rx returned NULL after clean extract\n",
               RED, RST, lang_tag);
        return 1;
    }

    /* 2. labels-valid */
    int bad_labels = inv_count_bad_labels(r);
    if (bad_labels != 0) {
        printf("  %sFAIL%s  [%s] labels-valid: %d def(s) with invalid label\n",
               RED, RST, lang_tag, bad_labels);
        fails++;
    }

    /* 3. fqn-wellformed */
    int bad_fqns = inv_count_bad_fqns(r);
    if (bad_fqns != 0) {
        printf("  %sFAIL%s  [%s] fqn-wellformed: %d def(s) with malformed QN\n",
               RED, RST, lang_tag, bad_fqns);
        fails++;
    }

    /* 4. ranges-valid */
    int bad_ranges = inv_count_bad_ranges(r);
    if (bad_ranges != 0) {
        printf("  %sFAIL%s  [%s] ranges-valid: %d def(s) with invalid range\n",
               RED, RST, lang_tag, bad_ranges);
        fails++;
    }

    /* 5. defs-present -- the function/class the fixture wrote must be extracted. */
    if (expect_label && inv_count_label(r, expect_label) < 1) {
        printf("  %sFAIL%s  [%s] defs-present: no def labelled \"%s\"\n",
               RED, RST, lang_tag, expect_label);
        fails++;
    }
    if (expect_label2 && inv_count_label(r, expect_label2) < 1) {
        printf("  %sFAIL%s  [%s] defs-present: no def labelled \"%s\"\n",
               RED, RST, lang_tag, expect_label2);
        fails++;
    }

    /* 6. calls-extracted -- the in-body call must be captured. */
    if (inv_has_call(r, callee) != 1) {
        printf("  %sFAIL%s  [%s] calls-extracted: no call to \"%s\" found\n",
               RED, RST, lang_tag, callee);
        fails++;
    }

    cbm_free_result(r);
    return fails ? 1 : 0;
}

/* ── Shared full-pipeline battery (dimensions 7-8) ──────────────────────────
 *
 * Indexes the single-file fixture through the production pipeline and asserts
 * callable-sourcing (no Module-sourced in-body CALLS) and no dangling CALLS
 * edges. Returns 0 on PASS, 1 on FAIL.
 */
static int pipeline_battery(const char *lang_tag, const char *filename,
                            const char *src) {
    const char *RED = tf_red();
    const char *RST = tf_reset();

    RFile files[1];
    files[0].name = filename;
    files[0].content = src;

    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, files, 1);
    if (!store) {
        printf("  %sFAIL%s  [%s] pipeline: rh_index_files returned NULL\n",
               RED, RST, lang_tag);
        return 1;
    }

    int fails = 0;

    /* 7. callable-sourcing -- mod must be 0; we also require >=1 callable-sourced
     * edge so a fixture that produced zero CALLS edges cannot vacuously pass. */
    int module_sourced = 0;
    int callable_sourced = 0;
    inv_count_calls_by_source(store, lp.project, &module_sourced,
                              &callable_sourced);
    if (module_sourced != 0) {
        printf("  %sFAIL%s  [%s] callable-sourcing: %d in-body CALLS sourced at "
               "Module (callable=%d)\n",
               RED, RST, lang_tag, module_sourced, callable_sourced);
        fails++;
    } else if (callable_sourced < 1) {
        printf("  %sFAIL%s  [%s] callable-sourcing: 0 CALLS edges (fixture "
               "produced no in-body call edge to attribute)\n",
               RED, RST, lang_tag);
        fails++;
    }

    /* 8. no-dangling -- every CALLS edge endpoint must resolve. */
    int dangling = inv_count_dangling_edges(store, lp.project, "CALLS");
    if (dangling != 0) {
        printf("  %sFAIL%s  [%s] no-dangling: %d dangling CALLS endpoint(s)\n",
               RED, RST, lang_tag, dangling);
        fails++;
    }

    rh_cleanup(&lp, store);
    return fails ? 1 : 0;
}

/* ── C ── */

TEST(repro_grammar_core_c) {
    static const char src[] =
        "#include <stdio.h>\n"
        "\n"
        "static int add(int a, int b) {\n"
        "    return a + b;\n"
        "}\n"
        "\n"
        "int compute(int x) {\n"
        "    return add(x, 1);\n"
        "}\n";
    if (single_file_battery("C", src, CBM_LANG_C, "main.c",
                            "Function", NULL, "add") != 0)
        return 1;
    return pipeline_battery("C", "main.c", src);
}

/* ── C++ ── */

TEST(repro_grammar_core_cpp) {
    static const char src[] =
        "#include <vector>\n"
        "\n"
        "static int helper(int x) {\n"
        "    return x * 2;\n"
        "}\n"
        "\n"
        "class Processor {\n"
        "public:\n"
        "    int run(int v) {\n"
        "        return helper(v);\n"
        "    }\n"
        "};\n";
    if (single_file_battery("C++", src, CBM_LANG_CPP, "main.cpp",
                            "Method", "Class", "helper") != 0)
        return 1;
    return pipeline_battery("C++", "main.cpp", src);
}

/* ── Rust ── */

TEST(repro_grammar_core_rust) {
    static const char src[] =
        "use std::fmt;\n"
        "\n"
        "fn add(a: i32, b: i32) -> i32 {\n"
        "    a + b\n"
        "}\n"
        "\n"
        "struct Calc {\n"
        "    base: i32,\n"
        "}\n"
        "\n"
        "impl Calc {\n"
        "    fn compute(&self, x: i32) -> i32 {\n"
        "        add(self.base, x)\n"
        "    }\n"
        "}\n";
    if (single_file_battery("Rust", src, CBM_LANG_RUST, "lib.rs",
                            "Function", "Struct", "add") != 0)
        return 1;
    return pipeline_battery("Rust", "lib.rs", src);
}

/* ── C# ── */

TEST(repro_grammar_core_csharp) {
    static const char src[] =
        "using System;\n"
        "\n"
        "public class Calculator {\n"
        "    private int Add(int a, int b) {\n"
        "        return a + b;\n"
        "    }\n"
        "\n"
        "    public int Compute(int x) {\n"
        "        return Add(x, 1);\n"
        "    }\n"
        "}\n";
    if (single_file_battery("C#", src, CBM_LANG_CSHARP, "Calculator.cs",
                            "Method", "Class", "Add") != 0)
        return 1;
    return pipeline_battery("C#", "Calculator.cs", src);
}

/* ── Suite ──────────────────────────────────────────────────────────────────── */

SUITE(repro_grammar_core) {
    RUN_TEST(repro_grammar_core_c);
    RUN_TEST(repro_grammar_core_cpp);
    RUN_TEST(repro_grammar_core_rust);
    RUN_TEST(repro_grammar_core_csharp);
}
