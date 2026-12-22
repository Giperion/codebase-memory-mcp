/*
 * test_extraction.c — cbm_extract_file() on C, C++, C# and Rust snippets:
 * definitions, calls, usages, imports, docs, metrics, result compaction and
 * spill, wide and deep inputs.
 */
#include "test_framework.h"
#include "foundation/arena.h" /* before cbm.h, whose arena.h declares a subset */
#include "cbm.h"
#include "foundation/compat.h" /* cbm_clock_gettime (wide-flat scaling guard) */
#include "foundation/compat_fs.h"
#include "foundation/compat_thread.h" /* cbm_thread_create */
#include "foundation/constants.h"     /* CBM_SZ_* */
#include "foundation/platform.h"
#include "pipeline/pass_lsp_cross.h"
#include "pipeline/worker_pool.h" /* CBM_WORKER_STACK_SIZE */
#include "preprocessor.h"         /* cbm_export_macro_candidates (#1989) */
#include "result_spill.h"
#include <stdint.h>
#include <time.h>

/* ── Helpers ───────────────────────────────────────────────────── */

/* Check if any definition with the given label has the given name. */
static int has_def(CBMFileResult *r, const char *label, const char *name) {
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].label, label) == 0 && strcmp(r->defs.items[i].name, name) == 0)
            return 1;
    }
    return 0;
}

/* Check if any definition has the given name (any label). */
static int has_def_any(CBMFileResult *r, const char *name) {
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].name, name) == 0)
            return 1;
    }
    return 0;
}

/* Check if any call to the given callee exists. */
static int has_call(CBMFileResult *r, const char *callee) {
    for (int i = 0; i < r->calls.count; i++) {
        if (strstr(r->calls.items[i].callee_name, callee) != NULL)
            return 1;
    }
    return 0;
}

/* Check if any import with the given module path exists. */
static int has_import(CBMFileResult *r, const char *path_substr) {
    for (int i = 0; i < r->imports.count; i++) {
        if (r->imports.items[i].module_path &&
            strstr(r->imports.items[i].module_path, path_substr) != NULL)
            return 1;
    }
    return 0;
}

/* Check for a definition with the given qualified name. Distinct from
 * find_def_by_name, which returns the first match by NAME and so cannot tell two
 * same-named definitions in different scopes apart — exactly the case that
 * attrpath qualification exists to separate. */
static int has_def_qn(CBMFileResult *r, const char *qn) {
    for (int i = 0; i < r->defs.count; i++) {
        if (r->defs.items[i].qualified_name && strcmp(r->defs.items[i].qualified_name, qn) == 0)
            return 1;
    }
    return 0;
}

/* Find a definition by its qualified name relative to the file's module QN
 * (e.g. "Box.init" resolves to "<module_qn>.Box.init"). */
static const CBMDefinition *find_def_in_module(CBMFileResult *r, const char *rel_qn) {
    char qn[512];
    snprintf(qn, sizeof(qn), "%s.%s", r->module_qn, rel_qn);
    for (int i = 0; i < r->defs.count; i++) {
        if (r->defs.items[i].qualified_name && strcmp(r->defs.items[i].qualified_name, qn) == 0)
            return &r->defs.items[i];
    }
    return NULL;
}

static int count_defs_with_label(CBMFileResult *r, const char *label) {
    int count = 0;
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].label, label) == 0)
            count++;
    }
    return count;
}

static int count_defs_named(CBMFileResult *r, const char *label, const char *name) {
    int count = 0;
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].label, label) == 0 &&
            strcmp(r->defs.items[i].name, name) == 0) {
            count++;
        }
    }
    return count;
}

/* Count calls to `callee` whose enclosing scope is exactly `scope_qn`. A call the
 * scope walk failed to place carries the FILE or module QN here, so a bare count
 * of the callee passes just as happily with every call homed on the file. */
static int count_calls_from(CBMFileResult *r, const char *callee, const char *scope_qn) {
    int count = 0;
    for (int i = 0; i < r->calls.count; i++) {
        if (r->calls.items[i].callee_name && r->calls.items[i].enclosing_func_qn &&
            strcmp(r->calls.items[i].callee_name, callee) == 0 &&
            strcmp(r->calls.items[i].enclosing_func_qn, scope_qn) == 0) {
            count++;
        }
    }
    return count;
}

/* Count usages of `ref` attributed to exactly `scope_qn`, and to any scope. A
 * def head is a BINDING, not a usage, so the pair separates two different
 * mistakes: too few rows means a read was swallowed by the binding, too many
 * means a binding site was counted as a read. */
static int count_usages_from(CBMFileResult *r, const char *ref, const char *scope_qn) {
    int count = 0;
    for (int i = 0; i < r->usages.count; i++) {
        if (r->usages.items[i].ref_name && r->usages.items[i].enclosing_func_qn &&
            strcmp(r->usages.items[i].ref_name, ref) == 0 &&
            strcmp(r->usages.items[i].enclosing_func_qn, scope_qn) == 0) {
            count++;
        }
    }
    return count;
}

static int count_usages_named(CBMFileResult *r, const char *ref) {
    int count = 0;
    for (int i = 0; i < r->usages.count; i++) {
        if (r->usages.items[i].ref_name && strcmp(r->usages.items[i].ref_name, ref) == 0) {
            count++;
        }
    }
    return count;
}

static int count_calls_named(CBMFileResult *r, const char *callee) {
    int count = 0;
    for (int i = 0; i < r->calls.count; i++) {
        if (r->calls.items[i].callee_name && strcmp(r->calls.items[i].callee_name, callee) == 0) {
            count++;
        }
    }
    return count;
}

/* Convenience: extract, assert no error, return result. Caller frees. */
static CBMFileResult *extract(const char *src, CBMLanguage lang, const char *proj,
                              const char *path) {
    CBMFileResult *r = cbm_extract_file(src, (int)strlen(src), lang, proj, path, 0, NULL, NULL);
    return r;
}

static CBMFileResult *extract_lines(const char *const *lines, CBMLanguage lang, const char *path) {
    static char src[4096];
    size_t used = 0;
    src[0] = '\0';
    for (const char *const *line = lines; *line && used < sizeof(src); line++) {
        used += (size_t)snprintf(src + used, sizeof(src) - used, "%s\n", *line);
    }
    return extract(src, lang, "t", path);
}

/* Not a scratch test. The C and C++ preprocessed second pass builds its own
 * extraction context (pp_ctx in cbm_extract_file_ex), and that context carries
 * ctx->scratch so every context in the file is uniform, but nothing reads it
 * there: pp_ctx reaches only cbm_extract_unified and cbm_run_c_lsp, and neither
 * extract_unified.c nor anything under internal/cbm/lsp/ includes
 * extract_node_stack.h, so no traversal stack is built on that path today.
 * This guards the macro-expansion path itself, which had no assertion on a call
 * that exists only after expansion. */
TEST(extract_c_macro_hidden_call_survives_preprocessed_pass_issue2010) {
    CBMFileResult *r = extract("void target(void) {}\n"
                               "#define INVOKE() target()\n"
                               "void caller(void) { INVOKE(); }\n",
                               CBM_LANG_C, "t", "macro_call.c");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(has_call(r, "target"));
    cbm_free_result(r);
    PASS();
}

/* --- C/C++ preprocessor macros become Macro nodes (#375) --- */
TEST(extract_c_macros_issue375) {
    CBMFileResult *r = extract("#define SIMPLE_MACRO 1\n"
                               "#define FN_MACRO(x) (2 * (x))\n"
                               "#define EMPTY_MACRO\n"
                               "int main(void) { return FN_MACRO(SIMPLE_MACRO); }\n",
                               CBM_LANG_C, "p", "macros.c");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Macro", "SIMPLE_MACRO"));
    ASSERT(has_def(r, "Macro", "FN_MACRO"));
    ASSERT(has_def(r, "Macro", "EMPTY_MACRO"));
    ASSERT(has_def(r, "Function", "main")); /* macros don't displace function defs */
    cbm_free_result(r);
    PASS();
}

TEST(extract_cpp_inc_linkage_and_callback) {
    CBMFileResult *r =
        extract("#define SAMPLE_CALLBACK(type) type\n"
                "extern \"C\" __declspec(dllexport) int sample_export() { return 0; }\n"
                "static SAMPLE_CALLBACK(int) sample_callback() { return sample_export(); }\n",
                CBM_LANG_CPP, "sample", "runtime/sample.inc");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(has_def(r, "Function", "sample_export"));
    ASSERT_TRUE(has_def(r, "Function", "sample_callback"));
    ASSERT_FALSE(has_def_any(r, "extern"));
    cbm_free_result(r);

    /* A statement include has no enclosing function in the file. Keep any
     * syntax coverage diagnostic rather than inventing a callable owner. */
    r = extract("#ifdef ENABLE_SAMPLE\nif (sample_check()) return 1;\n#endif\n", CBM_LANG_CPP,
                "sample", "runtime/guard.inc");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(has_def_any(r, "extern"));
    ASSERT_FALSE(has_def(r, "Function", "if"));
    cbm_free_result(r);
    PASS();
}

TEST(extract_cpp_namespace_alias_call_is_named_by_its_target) {
    CBMFileResult *r = extract("namespace outer { namespace inner { int deep(int x); } }\n"
                               "namespace al = outer::inner;\n"
                               "namespace chained = al;\n"
                               "int aliased() { return al::deep(1); }\n"
                               "int through_chain() { return chained::deep(2); }\n"
                               "int scoped() { namespace local = outer; return local::inner::deep(3); }\n"
                               "int after_scope() { return local::inner::deep(4); }\n"
                               "int other() { return elsewhere::deep(5); }\n",
                               CBM_LANG_CPP, "proj", "src/alias.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_EQ(count_calls_named(r, "outer::inner::deep"), 3);
    ASSERT_EQ(count_calls_named(r, "local::inner::deep"), 1);
    ASSERT_EQ(count_calls_named(r, "elsewhere::deep"), 1);
    cbm_free_result(r);
    PASS();
}

TEST(extract_cpp_macros_issue375) {
    CBMFileResult *r = extract("#define MAX(a, b) ((a) > (b) ? (a) : (b))\n"
                               "#define PI 3.14159\n"
                               "namespace n {\n"
                               "int f() { return MAX(1, 2); }\n"
                               "}\n",
                               CBM_LANG_CPP, "p", "macros.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Macro", "MAX"));
    ASSERT(has_def(r, "Macro", "PI"));
    cbm_free_result(r);
    PASS();
}

/* #1071: a function-like macro invocation whose argument is a TYPE token
 * (SYNTH_ALLOC_ARRAY(char, n)) makes tree-sitter's C++ grammar emit an ERROR
 * node — it parses `char` in expression position — which cbm_collect_error_regions
 * records as a `parse_partial` coverage gap, even though the file is a valid,
 * in-file macro use with nothing actually missing from the graph. */
TEST(extract_cpp_functionlike_macro_type_arg_no_false_parse_partial_issue1071) {
    CBMFileResult *r = extract("#include <cstddef>\n"
                               "#include <cstdlib>\n"
                               "\n"
                               "#define SYNTH_ALLOC_ARRAY(Type, Count) \\\n"
                               "  ((Type*)std::malloc(sizeof(Type) * (Count)))\n"
                               "\n"
                               "struct Buffer {\n"
                               "  char* data;\n"
                               "  std::size_t size;\n"
                               "};\n"
                               "\n"
                               "Buffer make_buffer(std::size_t n) {\n"
                               "  Buffer b;\n"
                               "  b.data = SYNTH_ALLOC_ARRAY(char, n);\n"
                               "  b.size = n;\n"
                               "  return b;\n"
                               "}\n",
                               CBM_LANG_CPP, "t", "alloc.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->parse_incomplete); /* benign in-body macro call — not a coverage gap */
    ASSERT(has_def(r, "Function", "make_buffer"));
    ASSERT(has_def(r, "Macro", "SYNTH_ALLOC_ARRAY"));
    cbm_free_result(r);
    PASS();
}

/* #1071 guard: the suppression must be tight. A REAL parse error inside a
 * function (not a macro call) must STILL be flagged, and a top-level macro
 * invocation is covered by extract_cpp_preproc_macro_generated_callable_skipped_issue949. */
TEST(extract_cpp_real_in_body_error_still_flagged_issue1071) {
    /* `int x = ;` is a genuine syntax error inside foo()'s body — no macro
     * involved, so the coverage gap must not be suppressed. */
    CBMFileResult *r = extract("int foo() {\n"
                               "  int x = ;\n"
                               "  return x;\n"
                               "}\n",
                               CBM_LANG_CPP, "t", "broken.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete); /* real gap stays reported */
    cbm_free_result(r);
    PASS();
}

/* #1546: the grammars built on tree-sitter-c read a backslash line splice
 * inside a string literal as `\` plus one character. With CRLF line endings
 * that character was the CR, the LF then ended the literal, and every
 * function after it was lost to one ERROR region. */
static const CBMDefinition *splice_def(CBMFileResult *r, const char *name) {
    for (int i = 0; i < r->defs.count; i++) {
        if (r->defs.items[i].name && strcmp(r->defs.items[i].name, name) == 0) {
            return &r->defs.items[i];
        }
    }
    return NULL;
}

/* The reporter's file, byte for byte. */
TEST(extract_cpp_crlf_string_splice_keeps_later_functions_issue1546) {
    CBMFileResult *r = extract("void Head()\r\n"
                               "{\r\n"
                               "    int h = 0;\r\n"
                               "}\r\n"
                               "\r\n"
                               "void Middle()\r\n"
                               "{\r\n"
                               "    const wchar_t* s = L\"line 0\\r\\n\\\r\n"
                               "line 1\\r\\n\";\r\n"
                               "}\r\n"
                               "\r\n"
                               "void TrailerOne()\r\n"
                               "{\r\n"
                               "    int a = 1;\r\n"
                               "}\r\n"
                               "\r\n"
                               "void TrailerTwo()\r\n"
                               "{\r\n"
                               "    int b = 2;\r\n"
                               "}\r\n",
                               CBM_LANG_CPP, "t", "repro.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_FALSE(r->parse_incomplete);
    const CBMDefinition *middle = splice_def(r, "Middle");
    const CBMDefinition *one = splice_def(r, "TrailerOne");
    const CBMDefinition *two = splice_def(r, "TrailerTwo");
    ASSERT_NOT_NULL(middle);
    ASSERT_NOT_NULL(one);
    ASSERT_NOT_NULL(two);
    ASSERT_EQ((int)middle->start_line, 6);
    ASSERT_EQ((int)middle->end_line, 10);
    ASSERT_EQ((int)one->start_line, 12);
    ASSERT_EQ((int)two->start_line, 17);
    cbm_free_result(r);
    PASS();
}

/* The C and the C++ grammar have the same escape rule. */
TEST(extract_c_family_crlf_string_splice_parses_clean_issue1546) {
    static const CBMLanguage langs[] = {CBM_LANG_C, CBM_LANG_CPP};
    const char *src = "void Head()\r\n"
                      "{\r\n"
                      "    int h = 0;\r\n"
                      "}\r\n"
                      "\r\n"
                      "void Middle()\r\n"
                      "{\r\n"
                      "    const char *s = \"line 0\\\r\n"
                      "line 1\";\r\n"
                      "}\r\n"
                      "\r\n"
                      "void TrailerOne()\r\n"
                      "{\r\n"
                      "    int a = 1;\r\n"
                      "}\r\n";
    for (size_t i = 0; i < sizeof(langs) / sizeof(langs[0]); i++) {
        CBMFileResult *r = extract(src, langs[i], "t", "splice.c");
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->parse_incomplete);
        const CBMDefinition *middle = splice_def(r, "Middle");
        const CBMDefinition *tail = splice_def(r, "TrailerOne");
        ASSERT_NOT_NULL(middle);
        ASSERT_NOT_NULL(tail);
        ASSERT_EQ((int)middle->end_line, 10);
        ASSERT_EQ((int)tail->start_line, 12);
        cbm_free_result(r);
    }
    PASS();
}

/* Splices in a macro and a line comment, which the grammar already read with
 * CRLF, still do; the preprocessed second pass sees the rewritten bytes too. */
TEST(extract_c_crlf_splices_in_macro_comment_and_string_issue1546) {
    CBMFileResult *r = extract("#define LOG2(a, b) \\\r\n"
                               "    do { log_it(a); \\\r\n"
                               "         log_it(b); } while (0)\r\n"
                               "\r\n"
                               "// a comment that ends with a splice \\\r\n"
                               "   and goes on here\r\n"
                               "\r\n"
                               "static const char *usage = \"usage: tool\\n\\\r\n"
                               "  -h  help\\n\";\r\n"
                               "\r\n"
                               "int helper(int x)\r\n"
                               "{\r\n"
                               "    return x + 1;\r\n"
                               "}\r\n"
                               "\r\n"
                               "int main(void)\r\n"
                               "{\r\n"
                               "    LOG2(\"a\", \"b\");\r\n"
                               "    return helper(2);\r\n"
                               "}\r\n",
                               CBM_LANG_C, "t", "mix.c");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->parse_incomplete);
    ASSERT(has_def(r, "Macro", "LOG2"));
    const CBMDefinition *usage = splice_def(r, "usage");
    const CBMDefinition *helper = splice_def(r, "helper");
    ASSERT_NOT_NULL(usage);
    ASSERT_NOT_NULL(helper);
    ASSERT_EQ((int)usage->end_line, 9);
    ASSERT_EQ((int)helper->start_line, 11);
    ASSERT_EQ((int)helper->end_line, 14);
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *c = &r->calls.items[i];
        if (c->callee_name && strcmp(c->callee_name, "helper") == 0) {
            ASSERT_NOT_NULL(c->enclosing_func_qn);
            ASSERT_NOT_NULL(strstr(c->enclosing_func_qn, "main"));
        }
    }
    ASSERT(has_call(r, "log_it"));
    cbm_free_result(r);
    PASS();
}

/* #1735: the #1071 check's cost. cbm_subtract_macro_invocation_regions asked
 * "is this region a macro call?" before "is it inside a function?", and the
 * first question walked the source from byte 0 for every region: regions x
 * file bytes on any file with many error regions, whatever its language.
 * Counted (test seam), never timed. */
enum { MACRO_SCAN_SRC_CAP = 8192 };

TEST(macro_check_reads_no_source_for_regions_outside_functions_issue1735) {
    /* 40 functions, each followed by a top-level junk line: 40 regions, none
     * of them inside a function. */
    char src[MACRO_SCAN_SRC_CAP];
    int len = snprintf(src, sizeof(src), "#define ALLOC(T, n) ((T *)malloc(sizeof(T) * (n)))\n");
    for (int i = 0; i < 40; i++) {
        len += snprintf(src + len, sizeof(src) - (size_t)len,
                        "int ok%d(void) {\n    return %d;\n}\n} ] junk ( {\n", i, i);
    }
    ASSERT_LT(len, MACRO_SCAN_SRC_CAP);
    uint64_t before = cbm_test_macro_line_scan_bytes();
    CBMFileResult *r = extract(src, CBM_LANG_C, "t", "junk.c");
    uint64_t scanned = cbm_test_macro_line_scan_bytes() - before;
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);     /* top-level junk stays reported... */
    ASSERT_EQ(r->error_region_count, 40); /* ...one range per junk line, as before */
    ASSERT_EQ(scanned, 0u);
    cbm_free_result(r);
    PASS();
}

TEST(macro_check_locates_lines_with_one_table_issue1735) {
    /* 60 functions whose bodies hold a real syntax error: every region sits
     * inside a function, so the check has to look at each one's lines. */
    char src[MACRO_SCAN_SRC_CAP];
    int len = snprintf(src, sizeof(src), "#define ALLOC(T, n) ((T *)malloc(sizeof(T) * (n)))\n");
    for (int i = 0; i < 60; i++) {
        len += snprintf(src + len, sizeof(src) - (size_t)len,
                        "int f%d(void) {\n    int x = ;\n    return x;\n}\n", i);
    }
    ASSERT_LT(len, MACRO_SCAN_SRC_CAP);
    uint64_t before = cbm_test_macro_line_scan_bytes();
    CBMFileResult *r = extract(src, CBM_LANG_C, "t", "inbody.c");
    uint64_t scanned = cbm_test_macro_line_scan_bytes() - before;
    ASSERT_NOT_NULL(r);
    /* #1071 unchanged: a real in-body error is not a macro call and stays
     * reported, one range per function. */
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_EQ(r->error_region_count, 60);
    /* One line table for the file, not one walk per region. */
    ASSERT_LTE(scanned, (uint64_t)len);
    cbm_free_result(r);
    PASS();
}

/* A class field is one Field. The C# grammar lists the field declaration as a
 * variable kind too, and the class-body variable pass minted a second node: a
 * Variable with the module's qualified name. */
TEST(class_field_is_one_field_not_also_a_variable) {
    CBMFileResult *r = extract("namespace Demo {\n  public class Q {\n    private int count;\n"
                               "    private const string Prop = \"v\";\n  }\n}\n",
                               CBM_LANG_CSHARP, "t", "Q.cs");
    ASSERT_NOT_NULL(r);
    ASSERT_EQ(count_defs_named(r, "Field", "count"), 1);
    ASSERT_EQ(count_defs_named(r, "Variable", "count"), 0);
    /* an initialized field is named by its declarator's name, not its text */
    ASSERT_EQ(count_defs_named(r, "Field", "Prop"), 1);
    ASSERT_EQ(count_defs_named(r, "Variable", "Prop"), 0);
    cbm_free_result(r);
    r = extract("class Q {\n    int count;\n    static int total;\n};\n", CBM_LANG_CPP, "t",
                "q.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_EQ(count_defs_named(r, "Field", "count"), 1);
    ASSERT_EQ(count_defs_named(r, "Variable", "count"), 0);
    ASSERT_EQ(count_defs_named(r, "Field", "total"), 1);
    ASSERT_EQ(count_defs_named(r, "Variable", "total"), 0);
    cbm_free_result(r);
    PASS();
}

/* A result never holds memory of the walk: a one-line file must not carry the
 * walkers' traversal stacks (#2010). */
TEST(traversal_stack_not_in_result_arena_issue2010) {
    static const struct {
        const char *src;
        CBMLanguage lang;
        const char *path;
    } cases[] = {
        {"int x = 1;\n", CBM_LANG_C, "a.c"},
        {"const X: i32 = 1;\n", CBM_LANG_RUST, "a.rs"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CBMFileResult *r = extract(cases[i].src, cases[i].lang, "t", cases[i].path);
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->has_error);
        ASSERT_GTE(r->defs.count, 2);
        ASSERT_LT(cbm_arena_total(&r->arena), (size_t)CBM_SZ_128 * CBM_SZ_1K);
        cbm_free_result(r);
    }
    PASS();
}

/* --- C# --- */
TEST(csharp_class) {
    CBMFileResult *r = extract("namespace App { public class Service { public void Run() {} public "
                               "int Compute(int x) => x * 2; } }",
                               CBM_LANG_CSHARP, "t", "Service.cs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Class", "Service"));
    ASSERT(has_def(r, "Method", "Run"));
    cbm_free_result(r);
    PASS();
}

TEST(csharp_interface) {
    CBMFileResult *r = extract("public interface IService { void Execute(); string GetStatus(); }",
                               CBM_LANG_CSHARP, "t", "IService.cs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def_any(r, "IService"));
    cbm_free_result(r);
    PASS();
}

/* Issue #2071: a C# 14 extension block parses as a constructor_declaration
 * named `extension` whose body holds the members, and has_error stays 0, so the
 * members were dropped without any signal. They belong to the enclosing type. */
TEST(csharp_extension_block_members) {
    CBMFileResult *r = extract("namespace App;\n"
                               "public static class NumberExtensions\n"
                               "{\n"
                               "    extension(IEnumerable<int> numbers)\n"
                               "    {\n"
                               "        public int SumPositive() => 0;\n"
                               "        public static int Zero() => 0;\n"
                               "    }\n"
                               "}\n",
                               CBM_LANG_CSHARP, "t", "NumberExtensions.cs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Class", "NumberExtensions"));
    ASSERT(has_def(r, "Method", "SumPositive"));
    ASSERT(has_def(r, "Method", "Zero"));
    ASSERT_FALSE(has_def_any(r, "extension"));
    cbm_free_result(r);
    PASS();
}

/* The same shape is a genuine constructor inside a type actually called
 * `extension`, and must still be emitted (#2071). */
TEST(csharp_constructor_of_type_named_extension) {
    CBMFileResult *r =
        extract("namespace App { public class extension { public extension() { } } }",
                CBM_LANG_CSHARP, "t", "extension.cs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Method", "extension"));
    cbm_free_result(r);
    PASS();
}

/* Escaping a type identifier does not change its constructor's identity. */
TEST(csharp_constructor_of_escaped_type_named_extension) {
    const char *src = "namespace App { public class @extension { "
                      "public extension() { int ConstructorLocal() => 1; } } }";
    CBMFileResult *r = extract(src, CBM_LANG_CSHARP, "t", "extension.cs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Method", "extension"));
    ASSERT_FALSE(has_def(r, "Method", "ConstructorLocal"));
    cbm_free_result(r);
    PASS();
}

/* All conditional branches expose extension members, but method-local
 * functions must never be promoted to members of the enclosing type. */
TEST(csharp_extension_block_conditional_members) {
    const char *src = "public static class TextExtensions\n"
                      "{\n"
                      "    extension(string text)\n"
                      "    {\n"
                      "#if FIRST\n"
                      "        public int First() { int Nested() => 1; return Nested(); }\n"
                      "#elif SECOND\n"
                      "        public int Second() => 2;\n"
                      "#else\n"
                      "#if NESTED\n"
                      "        public int Third() => 3;\n"
                      "#else\n"
                      "        public int Fourth() => 4;\n"
                      "#endif\n"
                      "#endif\n"
                      "    }\n"
                      "}\n";
    CBMFileResult *r = extract(src, CBM_LANG_CSHARP, "t", "TextExtensions.cs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Method", "First"));
    ASSERT(has_def(r, "Method", "Second"));
    ASSERT(has_def(r, "Method", "Third"));
    ASSERT(has_def(r, "Method", "Fourth"));
    ASSERT_FALSE(has_def_any(r, "extension"));
    ASSERT_FALSE(has_def(r, "Method", "Nested"));
    cbm_free_result(r);
    PASS();
}

/* --- Rust --- */
TEST(rust_function) {
    CBMFileResult *r =
        extract("fn main() { println!(\"Hello\"); }\npub fn add(a: i32, b: i32) -> i32 { a + b }\n",
                CBM_LANG_RUST, "t", "main.rs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "main"));
    ASSERT(has_def(r, "Function", "add"));
    cbm_free_result(r);
    PASS();
}

TEST(rust_struct) {
    CBMFileResult *r = extract("pub struct Point { pub x: f64, pub y: f64 }\nimpl Point { pub fn "
                               "new(x: f64, y: f64) -> Self { Point { x, y } } }\n",
                               CBM_LANG_RUST, "t", "point.rs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Struct", "Point"));
    ASSERT(has_def(r, "Method", "new"));
    cbm_free_result(r);
    PASS();
}

/* --- C --- */
TEST(c_function) {
    CBMFileResult *r =
        extract("int add(int a, int b) { return a + b; }\nvoid greet() { printf(\"Hello\"); }\n",
                CBM_LANG_C, "t", "math.c");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "add"));
    ASSERT(has_def(r, "Function", "greet"));
    cbm_free_result(r);
    PASS();
}

TEST(c_struct) {
    CBMFileResult *r =
        extract("struct Point { int x; int y; };\nvoid init_point(struct Point *p) { p->x = 0; }\n",
                CBM_LANG_C, "t", "point.c");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "init_point"));
    cbm_free_result(r);
    PASS();
}

/* `typedef struct { … } Name;` is the dominant C spelling of a type: the
 * aggregate itself is anonymous and the typedef's declarator names it. Without
 * that name the struct had no Class node and none of its members a Field node
 * (37 of the 38 structs in internal/cbm/cbm.h), so a member access could only
 * bind some OTHER struct's same-named field. */
TEST(extract_c_anonymous_typedef_aggregate_is_named_by_its_typedef) {
    CBMFileResult *r = extract("typedef struct {\n"
                               "    int count;\n"
                               "    const char *label;\n"
                               "} Tally;\n"
                               "\n"
                               "typedef union {\n"
                               "    int as_int;\n"
                               "    float as_float;\n"
                               "} Slot;\n"
                               "\n"
                               "typedef enum { SHADE_RED, SHADE_GREEN } Shade;\n"
                               "\n"
                               "typedef struct Named {\n"
                               "    int id;\n"
                               "} Named;\n"
                               "\n"
                               "typedef struct {\n"
                               "    int raw;\n"
                               "} *TallyRef;\n",
                               CBM_LANG_C, "t", "tally.h");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    /* RED before the fix: none of the three anonymous aggregates has a def. */
    ASSERT_TRUE(has_def(r, "Class", "Tally"));
    ASSERT_TRUE(has_def_qn(r, "t.tally.Tally.count"));
    ASSERT_TRUE(has_def_qn(r, "t.tally.Tally.label"));
    ASSERT_TRUE(has_def(r, "Class", "Slot"));
    ASSERT_TRUE(has_def_qn(r, "t.tally.Slot.as_int"));
    ASSERT_TRUE(has_def_qn(r, "t.tally.Slot.as_float"));
    ASSERT_TRUE(has_def_any(r, "Shade"));
    /* A struct that names itself keeps exactly one def, under its own name. */
    ASSERT_EQ(count_defs_named(r, "Class", "Named"), 1);
    ASSERT_TRUE(has_def_qn(r, "t.tally.Named.id"));
    /* A pointer typedef names a pointer type, not the aggregate: no Class. */
    ASSERT_FALSE(has_def(r, "Class", "TallyRef"));
    ASSERT_FALSE(has_def(r, "Field", "raw"));
    cbm_free_result(r);
    PASS();
}

/* The anonymous aggregate of a typedef is ONE definition. extract_c_typedef names
 * it from the type_definition; a second naming from the anonymous specifier gave
 * Tally two Class defs under one QN, every member twice, and a variants list. */
TEST(extract_c_anonymous_typedef_aggregate_is_one_def) {
    CBMFileResult *r = extract("typedef struct {\n"
                               "    int count;\n"
                               "} Tally;\n"
                               "typedef enum { SHADE_RED, SHADE_GREEN } Shade;\n",
                               CBM_LANG_C, "t", "tally.h");
    ASSERT_NOT_NULL(r);
    ASSERT_EQ(count_defs_named(r, "Class", "Tally"), 1);
    ASSERT_EQ(count_defs_named(r, "Field", "count"), 1);
    ASSERT_EQ(count_defs_named(r, "Enum", "Shade"), 1);
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->name && strcmp(d->name, "Tally") == 0) {
            ASSERT_NULL(d->variants);
        }
    }
    cbm_free_result(r);
    PASS();
}

/* A pointer-to-function member (`void (*open)(int);`, the shape of every
 * kernel ops table) is a field of its struct. It shares the
 * field_declaration + function_declarator shape with a C++ member FUNCTION
 * declaration, which the field extractor rightly skips; the two differ in
 * where the name sits: `(*open)` is a parenthesized pointer declarator. */
TEST(extract_c_function_pointer_member_is_a_field) {
    CBMFileResult *r = extract("struct Ops {\n"
                               "    int flags;\n"
                               "    void (*open)(int fd);\n"
                               "    int (*cmp)(const void *, const void *);\n"
                               "    char *(*name_of)(int id);\n"
                               "    void (*handlers[4])(void);\n"
                               "};\n",
                               CBM_LANG_C, "t", "ops.h");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_TRUE(has_def_qn(r, "t.ops.Ops.flags"));
    /* RED before the fix: none of the four pointer-to-function members. */
    ASSERT_TRUE(has_def_qn(r, "t.ops.Ops.open"));
    ASSERT_TRUE(has_def_qn(r, "t.ops.Ops.cmp"));
    ASSERT_TRUE(has_def_qn(r, "t.ops.Ops.name_of"));
    ASSERT_TRUE(has_def_qn(r, "t.ops.Ops.handlers"));
    ASSERT_EQ(count_defs_with_label(r, "Field"), 5);
    /* Each carries a type text, which the cross-file registry needs to list
     * it among its struct's fields. */
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->label && strcmp(d->label, "Field") == 0) {
            ASSERT_NOT_NULL(d->return_type);
            ASSERT_TRUE(d->return_type[0] != '\0');
        }
    }
    cbm_free_result(r);

    /* A C++ member function DECLARATION stays out of the fields; a
     * pointer-to-function member beside it is one. */
    r = extract("class Widget {\n"
                "public:\n"
                "    void resize(int w);\n"
                "    int (*hook)(int);\n"
                "    int width;\n"
                "};\n",
                CBM_LANG_CPP, "t", "widget.hpp");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(has_def(r, "Field", "hook"));
    ASSERT_TRUE(has_def(r, "Field", "width"));
    ASSERT_FALSE(has_def(r, "Field", "resize"));
    cbm_free_result(r);
    PASS();
}

/* return_type of the first definition named `name`; NULL when there is no such
 * definition or it carries no return type. */
static const char *def_return_type(CBMFileResult *r, const char *name) {
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].name, name) == 0) {
            return r->defs.items[i].return_type;
        }
    }
    return NULL;
}

/* tree-sitter-c-sharp names a method's return type `returns`, not `type`. */
TEST(csharp_method_return_type) {
    CBMFileResult *r = extract("using System.Threading.Tasks;\n"
                               "namespace App { public class Basket {\n"
                               "  public async Task<Basket> AddItem(int id) { return this; }\n"
                               "  public decimal Total() { return 0m; }\n"
                               "  public void Clear() {}\n"
                               "  public string[] Names() => new string[0];\n"
                               "  public Basket() {}\n"
                               "} }",
                               CBM_LANG_CSHARP, "t", "Basket.cs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_STR_EQ(def_return_type(r, "AddItem"), "Task<Basket>");
    ASSERT_STR_EQ(def_return_type(r, "Total"), "decimal");
    ASSERT_STR_EQ(def_return_type(r, "Clear"), "void");
    ASSERT_STR_EQ(def_return_type(r, "Names"), "string[]");
    cbm_free_result(r);
    PASS();
}

/* "name=0|1" for each label/name pair, "name=?" when there is no such def, so
 * one comparison shows every is_exported at once. */
static const char *exported_flags(CBMFileResult *r, const char *const *pairs, char *buf,
                                  size_t cap) {
    size_t used = 0;
    buf[0] = '\0';
    for (int p = 0; pairs[p]; p += 2) {
        const char *flag = "?";
        for (int i = 0; i < r->defs.count; i++) {
            const CBMDefinition *d = &r->defs.items[i];
            if (d->label && d->name && strcmp(d->label, pairs[p]) == 0 &&
                strcmp(d->name, pairs[p + 1]) == 0) {
                flag = d->is_exported ? "1" : "0";
                break;
            }
        }
        used += (size_t)snprintf(buf + used, cap - used, "%s%s=%s", used ? " " : "",
                                 pairs[p + 1], flag);
        if (used >= cap) {
            break;
        }
    }
    return buf;
}

/* C# visibility is a keyword, not the case of the first letter: public and
 * protected members are visible outside the assembly; private and internal ones
 * are not. Interface members and explicit interface implementations are public
 * without one. */
TEST(csharp_is_exported_from_access_keywords) {
    char buf[CBM_SZ_1K];
    CBMFileResult *r = extract("namespace App {\n"
                "public class Basket : System.IDisposable {\n"
                "  public int Count;\n"
                "  private int _total;\n"
                "  internal int Version;\n"
                "  protected int Owner;\n"
                "  int Hidden;\n"
                "  public string Name { get; set; }\n"
                "  private string Secret { get; set; }\n"
                "  public void AddItem() {}\n"
                "  private void Recalculate() {}\n"
                "  internal void Sync() {}\n"
                "  protected internal void Notify() {}\n"
                "  private protected void Trace() {}\n"
                "  void Implicit() {}\n"
                "  void System.IDisposable.Dispose() {}\n"
                "}\n"
                "interface IStore { void Save(); }\n"
                "internal class Cache {}\n"
                "}\n",
                CBM_LANG_CSHARP, "t", "Basket.cs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    static const char *const cs_pairs[] = {
        "Class",  "Basket",  "Field",  "Count",       "Field",  "_total",   "Field",
        "Version", "Field",  "Owner",  "Field",       "Hidden", "Field",    "Name",
        "Field",  "Secret",  "Method", "AddItem",     "Method", "Recalculate",
        "Method", "Sync",    "Method", "Notify",      "Method", "Trace",    "Method",
        "Implicit", "Method", "Dispose", "Interface", "IStore", "Method",   "Save",
        "Class",  "Cache",   NULL};
    ASSERT_STR_EQ(exported_flags(r, cs_pairs, buf, sizeof(buf)),
                  "Basket=1 Count=1 _total=0 Version=0 Owner=1 Hidden=0 Name=1 Secret=0 "
                  "AddItem=1 Recalculate=0 Sync=0 Notify=1 Trace=0 Implicit=0 Dispose=1 "
                  "IStore=0 Save=1 Cache=0");
    cbm_free_result(r);
    PASS();
}

/* Methods in an `impl` block publish their declared return type like a free
 * `fn` does; a method without `->` has none. */
TEST(rust_impl_method_return_type) {
    CBMFileResult *r = extract("struct Matcher;\n"
                               "pub fn free() -> u8 { 0 }\n"
                               "impl Matcher {\n"
                               "    pub fn build(&self, p: &str) -> Result<Matcher, Error> { todo!() }\n"
                               "    fn name(&self) -> &'static str { \"m\" }\n"
                               "    fn reset(&mut self) {}\n"
                               "}\n"
                               "impl Clone for Matcher {\n"
                               "    fn clone(&self) -> Self { Matcher }\n"
                               "}\n",
                               CBM_LANG_RUST, "t", "matcher.rs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_STR_EQ(def_return_type(r, "free"), "u8");
    ASSERT_STR_EQ(def_return_type(r, "build"), "Result<Matcher, Error>");
    ASSERT_STR_EQ(def_return_type(r, "name"), "&'static str");
    ASSERT_STR_EQ(def_return_type(r, "clone"), "Self");
    ASSERT_NULL(def_return_type(r, "reset"));
    cbm_free_result(r);
    PASS();
}

/* A member's name is the identifier at the bottom of its declarator, and its
 * type is everything around that identifier, in the canonical spelling of the
 * function return types below. Taking the first declarator's first child as
 * the name published members called `*argv` and `seen[8]`, which no member
 * access can ever match; taking only the `type` node typed `struct Node *next`
 * as a struct, so `list->next[i]` had no element type; and of
 * `struct Node *next, *prev;` only `next` existed. */
TEST(extract_c_member_declarators_name_and_type) {
    CBMFileResult *r = extract("struct Shapes {\n"
                               "    char **argv;\n"
                               "    int seen[8];\n"
                               "    struct Node *next, *prev;\n"
                               "    int a, b;\n"
                               "    const char *label;\n"
                               "    unsigned flags : 3;\n"
                               "    char *const fixed;\n"
                               "    char *names[4];\n"
                               "    int plain;\n"
                               "};\n",
                               CBM_LANG_C, "t", "shapes.h");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    /* RED before the fix: `*argv`, `seen[8]`, `*next`, `*label`, `*names[4]`
     * as names, and no `prev` / `b` at all. */
    ASSERT_EQ(count_defs_with_label(r, "Field"), 11);
    ASSERT_STR_EQ(def_return_type(r, "argv"), "char **");
    ASSERT_STR_EQ(def_return_type(r, "seen"), "int [8]");
    ASSERT_STR_EQ(def_return_type(r, "next"), "struct Node *");
    ASSERT_STR_EQ(def_return_type(r, "prev"), "struct Node *");
    ASSERT_STR_EQ(def_return_type(r, "a"), "int");
    ASSERT_STR_EQ(def_return_type(r, "b"), "int");
    ASSERT_STR_EQ(def_return_type(r, "label"), "const char *");
    ASSERT_STR_EQ(def_return_type(r, "flags"), "unsigned");
    ASSERT_STR_EQ(def_return_type(r, "fixed"), "char *const");
    ASSERT_STR_EQ(def_return_type(r, "names"), "char *[4]");
    ASSERT_STR_EQ(def_return_type(r, "plain"), "int");
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->label && strcmp(d->label, "Field") == 0) {
            ASSERT_NULL(strpbrk(d->name, "*[]() "));
        }
    }
    cbm_free_result(r);

    /* Pointer-to-function members spell their type the way C does. */
    r = extract("struct Ops {\n"
                "    void (*open)(int fd);\n"
                "    char *(*name_of)(int id);\n"
                "    void (*handlers[4])(void);\n"
                "    int (*cmp)(const void *,\n"
                "               const void *);\n"
                "};\n",
                CBM_LANG_C, "t", "ops.h");
    ASSERT_NOT_NULL(r);
    ASSERT_STR_EQ(def_return_type(r, "open"), "void (*)(int fd)");
    ASSERT_STR_EQ(def_return_type(r, "name_of"), "char *(*)(int id)");
    ASSERT_STR_EQ(def_return_type(r, "handlers"), "void (*[4])(void)");
    ASSERT_STR_EQ(def_return_type(r, "cmp"), "int (*)(const void *, const void *)");
    cbm_free_result(r);

    /* C++: a reference member, and member functions stay out. */
    r = extract("class Widget {\n"
                "public:\n"
                "    Widget *parent, *child;\n"
                "    const Text &title;\n"
                "    int *ids() const;\n"
                "    void (resize)(int w);\n"
                "};\n",
                CBM_LANG_CPP, "t", "widget.hpp");
    ASSERT_NOT_NULL(r);
    ASSERT_EQ(count_defs_with_label(r, "Field"), 3);
    ASSERT_STR_EQ(def_return_type(r, "parent"), "Widget *");
    ASSERT_STR_EQ(def_return_type(r, "child"), "Widget *");
    ASSERT_STR_EQ(def_return_type(r, "title"), "const Text &");
    cbm_free_result(r);

    /* A member whose type is a macro invocation (jemalloc's
     * `ql_head(tcache_slow_t) tcache_ql;`): the member is `tcache_ql`, never
     * the macro's argument. Both grammars: a header is parsed as C++. */
    static const CBMLanguage macro_langs[] = {CBM_LANG_C, CBM_LANG_CPP};
    for (size_t li = 0; li < sizeof(macro_langs) / sizeof(macro_langs[0]); li++) {
        r = extract("struct arena_s {\n"
                    "    ql_head(tcache_slow_t) tcache_ql;\n"
                    "    malloc_mutex_t mtx;\n"
                    "};\n",
                    macro_langs[li], "t", "arena.h");
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(has_def(r, "Field", "tcache_slow_t"));
        ASSERT_FALSE(has_def(r, "Field", "(tcache_slow_t)"));
        ASSERT_TRUE(has_def(r, "Field", "tcache_ql"));
        ASSERT_STR_EQ(def_return_type(r, "tcache_ql"), "ql_head(tcache_slow_t)");
        ASSERT_TRUE(has_def(r, "Field", "mtx"));
        cbm_free_result(r);
    }
    PASS();
}

/* PR #1245: the C grammar splits a declared return type across the `type` node,
 * sibling type_qualifier nodes and the pointer_declarator chain wrapping the
 * function declarator. Taking only the `type` node published `const char *` as
 * "char". Canonical spelling: qualifiers, base type, one space, then the
 * declarator markers unspaced (`const char *`, `char **`). */
TEST(c_function_return_type_preserves_pointer_and_qualifier) {
    CBMFileResult *r = extract("static const char *text_end(const char *text) { return text; }\n"
                               "char **table(void) { return 0; }\n"
                               "char const *east_const(void) { return 0; }\n"
                               "const struct Point *find_point(void) { return 0; }\n"
                               "volatile unsigned long *reg(void) { return 0; }\n"
                               "char *const *frozen(void) { return 0; }\n",
                               CBM_LANG_C, "t", "returns.c");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_STR_EQ(def_return_type(r, "text_end"), "const char *");
    ASSERT_STR_EQ(def_return_type(r, "table"), "char **");
    ASSERT_STR_EQ(def_return_type(r, "east_const"), "const char *");
    ASSERT_STR_EQ(def_return_type(r, "find_point"), "const struct Point *");
    ASSERT_STR_EQ(def_return_type(r, "reg"), "volatile unsigned long *");
    ASSERT_STR_EQ(def_return_type(r, "frozen"), "char *const *");
    cbm_free_result(r);
    PASS();
}

/* Guard for the fix above: a return type with no qualifier and no declarator
 * marker is already correct and must come out byte-identical. */
TEST(c_function_return_type_plain_unchanged) {
    CBMFileResult *r = extract("int scalar(void) { return 0; }\n"
                               "void nothing(void) {}\n"
                               "unsigned long wide(void) { return 0; }\n"
                               "struct Point make_point(void) { struct Point p; return p; }\n"
                               "static inline size_t count(void) { return 0; }\n"
                               "_Noreturn void die(void) { for (;;) {} }\n",
                               CBM_LANG_C, "t", "plain.c");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_STR_EQ(def_return_type(r, "scalar"), "int");
    ASSERT_STR_EQ(def_return_type(r, "nothing"), "void");
    ASSERT_STR_EQ(def_return_type(r, "wide"), "unsigned long");
    ASSERT_STR_EQ(def_return_type(r, "make_point"), "struct Point");
    ASSERT_STR_EQ(def_return_type(r, "count"), "size_t");
    /* _Noreturn parses as a type_qualifier but is not part of the type. */
    ASSERT_STR_EQ(def_return_type(r, "die"), "void");
    cbm_free_result(r);
    PASS();
}

/* --- C++ --- */
TEST(cpp_class) {
    CBMFileResult *r = extract(
        "class Widget {\npublic:\n    void draw() {}\n    int width() const { return 0; }\n};\n",
        CBM_LANG_CPP, "t", "widget.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Class", "Widget"));
    ASSERT(has_def(r, "Method", "draw"));
    cbm_free_result(r);
    PASS();
}

/* PR #1245, C++ side: in-class methods go through a separate extraction path
 * from free functions, and C++ adds reference markers (`&`, `&&`) whose
 * reference_declarator carries no `declarator` field. */
TEST(cpp_method_return_type_preserves_pointer_and_qualifier) {
    CBMFileResult *r = extract("class Text {\n"
                               "public:\n"
                               "    const char *end() { return nullptr; }\n"
                               "    char **table() { return nullptr; }\n"
                               "    Text &self() { return *this; }\n"
                               "    const Text &cself() const { return *this; }\n"
                               "    Text *&slot() { return next_; }\n"
                               "    Text *next_;\n"
                               "    int width() const { return 0; }\n"
                               "    constexpr int square(int x) const { return x * x; }\n"
                               "};\n"
                               "const Text &shared() { static Text t; return t; }\n"
                               "Text &&moved(Text &t) { return static_cast<Text &&>(t); }\n"
                               "const char *Text::c_str() const { return nullptr; }\n",
                               CBM_LANG_CPP, "t", "text.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_STR_EQ(def_return_type(r, "end"), "const char *");
    ASSERT_STR_EQ(def_return_type(r, "table"), "char **");
    ASSERT_STR_EQ(def_return_type(r, "self"), "Text &");
    ASSERT_STR_EQ(def_return_type(r, "cself"), "const Text &");
    ASSERT_STR_EQ(def_return_type(r, "slot"), "Text *&");
    ASSERT_STR_EQ(def_return_type(r, "width"), "int");
    /* constexpr parses as a type_qualifier but is not part of the type. */
    ASSERT_STR_EQ(def_return_type(r, "square"), "int");
    ASSERT_STR_EQ(def_return_type(r, "shared"), "const Text &");
    ASSERT_STR_EQ(def_return_type(r, "moved"), "Text &&");
    ASSERT_STR_EQ(def_return_type(r, "c_str"), "const char *");
    cbm_free_result(r);
    PASS();
}

static bool mi_has_def_on(const CBMFileResult *r, const char *label, const char *parent_qn,
                          const char *name, const char *qn, uint32_t want_start_line) {
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        bool parent_ok = parent_qn ? (d->parent_class && strcmp(d->parent_class, parent_qn) == 0)
                                   : (d->parent_class == NULL);
        if (strcmp(d->label, label) == 0 && parent_ok && strcmp(d->name, name) == 0 &&
            strcmp(d->qualified_name, qn) == 0 &&
            (want_start_line == 0 || d->start_line == want_start_line)) {
            return true;
        }
    }
    return false;
}

static int mi_count_on(const CBMFileResult *r, const char *label, const char *parent_qn) {
    int n = 0;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        bool parent_ok = parent_qn ? (d->parent_class && strcmp(d->parent_class, parent_qn) == 0)
                                   : (d->parent_class == NULL);
        if (strcmp(d->label, label) == 0 && parent_ok) {
            n++;
        }
    }
    return n;
}

/* Build a C++ struct containing a flat `#if`/`#elif` chain of `branches`
 * conditional arms (which tree-sitter-cpp nests right-recursively, one level
 * per `#elif`), an optional `#else` arm (either populated or empty), a
 * trailing member after `#endif`, a same-named decoy struct, and a free
 * function sharing the final branch's name. */
static bool mi_check_cpp_elif_chain(int branches, bool with_else, bool empty_else,
                                    const char *nl_even, const char *nl_odd) {
    if (branches <= 0) {
        return false;
    }
    size_t cap = (size_t)(branches + 16) * 80;
    char *buf = malloc(cap);
    if (!buf) {
        return false;
    }
    size_t pos = 0;
    int w = snprintf(buf + pos, cap - pos, "struct Dispatch {%s", nl_even);
    bool ok = (w > 0 && pos + (size_t)w < cap);
    if (ok) {
        pos += (size_t)w;
    }
    for (int i = 0; i < branches && ok; i++) {
        const char *nl = (i % 2 == 0) ? nl_even : nl_odd;
        const char *kw = (i == 0) ? "#if" : "#elif";
        w = snprintf(buf + pos, cap - pos, "%s A_%d%s  int f_%d;%s  void m_%d() {}%s", kw, i, nl, i,
                     nl, i, nl);
        ok = (w > 0 && pos + (size_t)w < cap);
        if (ok) {
            pos += (size_t)w;
        }
    }
    if (with_else && ok) {
        if (empty_else) {
            w = snprintf(buf + pos, cap - pos, "#else%s", nl_even);
        } else {
            w = snprintf(buf + pos, cap - pos, "#else%s  int f_else;%s  void m_else() {}%s",
                         nl_even, nl_odd, nl_even);
        }
        ok = (w > 0 && pos + (size_t)w < cap);
        if (ok) {
            pos += (size_t)w;
        }
    }
    if (ok) {
        w = snprintf(buf + pos, cap - pos,
                     "#endif%s  int f_tail;%s  void m_tail() {}%s};%s"
                     "struct Decoy {%s  int f_else;%s  void m_else() {}%s};%s"
                     "void m_else() {}%s",
                     nl_odd, nl_even, nl_odd, nl_even, nl_odd, nl_even, nl_odd, nl_even, nl_even);
        ok = (w > 0 && pos + (size_t)w < cap);
    }
    if (!ok) {
        free(buf);
        return false;
    }
    CBMFileResult *r = extract(buf, CBM_LANG_CPP, "t", "Dispatch.cpp");
    free(buf);
    if (!r || r->has_error) {
        fprintf(stderr, "cpp elif parse error (r=%p)\n", (void *)r);
        if (r) {
            cbm_free_result(r);
        }
        return false;
    }
    int want = branches + ((with_else && !empty_else) ? 1 : 0) + 1;
    int got_m = mi_count_on(r, "Method", "t.Dispatch.Dispatch");
    int got_f = mi_count_on(r, "Field", "t.Dispatch.Dispatch");
    int decoy_m = mi_count_on(r, "Method", "t.Dispatch.Decoy");
    int decoy_f = mi_count_on(r, "Field", "t.Dispatch.Decoy");
    int free_fn = mi_count_on(r, "Function", NULL);
    ok = (got_m == want && got_f == want && decoy_m == 1 && decoy_f == 1 && free_fn == 1);
    if (!ok) {
        fprintf(stderr,
                "cpp elif branches=%d else=%d empty=%d: methods=%d fields=%d (want %d), "
                "decoy=(%d,%d), free_fn=%d\n",
                branches, with_else ? 1 : 0, empty_else ? 1 : 0, got_m, got_f, want, decoy_m,
                decoy_f, free_fn);
    }
    for (int i = 0; i < branches && ok; i++) {
        char mname[32];
        char mqn[96];
        char fname[32];
        char fqn[96];
        uint32_t fline = (uint32_t)(3 + 3 * i);
        uint32_t mline = (uint32_t)(4 + 3 * i);
        int mw = snprintf(mname, sizeof(mname), "m_%d", i);
        int mqw = snprintf(mqn, sizeof(mqn), "t.Dispatch.Dispatch.m_%d", i);
        int fw = snprintf(fname, sizeof(fname), "f_%d", i);
        int fqw = snprintf(fqn, sizeof(fqn), "t.Dispatch.Dispatch.f_%d", i);
        if (mw <= 0 || (size_t)mw >= sizeof(mname) || mqw <= 0 || (size_t)mqw >= sizeof(mqn) ||
            fw <= 0 || (size_t)fw >= sizeof(fname) || fqw <= 0 || (size_t)fqw >= sizeof(fqn) ||
            !mi_has_def_on(r, "Method", "t.Dispatch.Dispatch", mname, mqn, mline) ||
            !mi_has_def_on(r, "Field", "t.Dispatch.Dispatch", fname, fqn, fline)) {
            fprintf(stderr, "missing cpp elif member index %d\n", i);
            ok = false;
        }
    }
    uint32_t tail_fline = (uint32_t)(3 + 3 * branches + (with_else ? (empty_else ? 1 : 3) : 0));
    uint32_t tail_mline = tail_fline + 1;
    if (ok && with_else && !empty_else) {
        uint32_t else_fline = (uint32_t)(3 + 3 * branches);
        uint32_t else_mline = else_fline + 1;
        ok = mi_has_def_on(r, "Method", "t.Dispatch.Dispatch", "m_else",
                           "t.Dispatch.Dispatch.m_else", else_mline) &&
             mi_has_def_on(r, "Field", "t.Dispatch.Dispatch", "f_else",
                           "t.Dispatch.Dispatch.f_else", else_fline);
    }
    if (ok) {
        ok =
            mi_has_def_on(r, "Method", "t.Dispatch.Dispatch", "m_tail",
                          "t.Dispatch.Dispatch.m_tail", tail_mline) &&
            mi_has_def_on(r, "Field", "t.Dispatch.Dispatch", "f_tail", "t.Dispatch.Dispatch.f_tail",
                          tail_fline) &&
            mi_has_def_on(r, "Method", "t.Dispatch.Decoy", "m_else", "t.Dispatch.Decoy.m_else",
                          0) &&
            mi_has_def_on(r, "Field", "t.Dispatch.Decoy", "f_else", "t.Dispatch.Decoy.f_else", 0) &&
            mi_has_def_on(r, "Function", NULL, "m_else", "t.Dispatch.m_else", 0);
    }
    cbm_free_result(r);
    return ok;
}

static bool mi_check_c_nested_ifdef_fields(int depth) {
    if (depth <= 0) {
        return false;
    }
    size_t cap = (size_t)(depth + 16) * 40;
    char *buf = malloc(cap);
    if (!buf) {
        return false;
    }
    size_t pos = 0;
    int w = snprintf(buf + pos, cap - pos, "struct Record {\n");
    bool ok = (w > 0 && pos + (size_t)w < cap);
    if (ok) {
        pos += (size_t)w;
    }
    for (int i = 0; i < depth && ok; i++) {
        w = snprintf(buf + pos, cap - pos, "#ifdef F_%d\n", i);
        ok = (w > 0 && pos + (size_t)w < cap);
        if (ok) {
            pos += (size_t)w;
        }
    }
    if (ok) {
        w = snprintf(buf + pos, cap - pos, "  int deep_val;\n#else\n  int alt_val;\n");
        ok = (w > 0 && pos + (size_t)w < cap);
        if (ok) {
            pos += (size_t)w;
        }
    }
    for (int i = 0; i < depth && ok; i++) {
        w = snprintf(buf + pos, cap - pos, "#endif\n");
        ok = (w > 0 && pos + (size_t)w < cap);
        if (ok) {
            pos += (size_t)w;
        }
    }
    if (ok) {
        w = snprintf(buf + pos, cap - pos,
                     "  int after_val;\n};\nstruct Decoy {\n  int deep_val;\n};\n");
        ok = (w > 0 && pos + (size_t)w < cap);
    }
    if (!ok) {
        free(buf);
        return false;
    }
    CBMFileResult *r = extract(buf, CBM_LANG_C, "t", "record.c");
    free(buf);
    if (!r || r->has_error) {
        fprintf(stderr, "c nested ifdef parse error (r=%p)\n", (void *)r);
        if (r) {
            cbm_free_result(r);
        }
        return false;
    }
    int rec_f = mi_count_on(r, "Field", "t.record.Record");
    int decoy_f = mi_count_on(r, "Field", "t.record.Decoy");
    ok = (rec_f == 3 && decoy_f == 1 &&
          mi_has_def_on(r, "Field", "t.record.Record", "deep_val", "t.record.Record.deep_val",
                        (uint32_t)(depth + 2)) &&
          mi_has_def_on(r, "Field", "t.record.Record", "alt_val", "t.record.Record.alt_val",
                        (uint32_t)(depth + 4)) &&
          mi_has_def_on(r, "Field", "t.record.Record", "after_val", "t.record.Record.after_val",
                        (uint32_t)(2 * depth + 5)) &&
          mi_has_def_on(r, "Field", "t.record.Decoy", "deep_val", "t.record.Decoy.deep_val", 0));
    if (!ok) {
        fprintf(stderr, "c nested ifdef depth=%d: rec_f=%d (want 3), decoy_f=%d (want 1)\n", depth,
                rec_f, decoy_f);
    }
    cbm_free_result(r);
    return ok;
}

static bool mi_check_empty_nested_ifdef(int depth, bool with_tail) {
    size_t cap = (size_t)(depth + 16) * 32;
    char *buf = malloc(cap);
    if (!buf) {
        return false;
    }
    size_t pos = 0;
    int w = snprintf(buf + pos, cap - pos, "struct EmptyDeep {\n");
    bool ok = (w > 0 && pos + (size_t)w < cap);
    if (ok) {
        pos += (size_t)w;
    }
    for (int i = 0; i < depth && ok; i++) {
        w = snprintf(buf + pos, cap - pos, "#ifdef E_%d\n", i);
        ok = (w > 0 && pos + (size_t)w < cap);
        if (ok) {
            pos += (size_t)w;
        }
    }
    for (int i = 0; i < depth && ok; i++) {
        w = snprintf(buf + pos, cap - pos, "#endif\n");
        ok = (w > 0 && pos + (size_t)w < cap);
        if (ok) {
            pos += (size_t)w;
        }
    }
    if (ok) {
        w = snprintf(buf + pos, cap - pos, "%s};\n",
                     with_tail ? "  int tail_f;\n  void tail_m() {}\n" : "");
        ok = (w > 0 && pos + (size_t)w < cap);
    }
    if (!ok) {
        free(buf);
        return false;
    }
    CBMFileResult *r = extract(buf, CBM_LANG_CPP, "t", "EmptyDeep.cpp");
    free(buf);
    if (!r || r->has_error) {
        if (r) {
            cbm_free_result(r);
        }
        return false;
    }
    int want = with_tail ? 1 : 0;
    int got_m = mi_count_on(r, "Method", "t.EmptyDeep.EmptyDeep");
    int got_f = mi_count_on(r, "Field", "t.EmptyDeep.EmptyDeep");
    ok = (got_m == want && got_f == want);
    if (ok && with_tail) {
        ok = mi_has_def_on(r, "Method", "t.EmptyDeep.EmptyDeep", "tail_m",
                           "t.EmptyDeep.EmptyDeep.tail_m", (uint32_t)(2 * depth + 3)) &&
             mi_has_def_on(r, "Field", "t.EmptyDeep.EmptyDeep", "tail_f",
                           "t.EmptyDeep.EmptyDeep.tail_f", (uint32_t)(2 * depth + 2));
    }
    cbm_free_result(r);
    return ok;
}

static bool mi_check_csharp_deep_if(int depth) {
    if (depth <= 0) {
        return false;
    }
    size_t cap = (size_t)(depth + 16) * 80 + 512;
    char *buf = malloc(cap);
    if (!buf) {
        return false;
    }
    size_t pos = 0;
    int w = snprintf(buf + pos, cap - pos, "public static class CsDeep {\n");
    bool ok = (w > 0 && pos + (size_t)w < cap);
    if (ok) {
        pos += (size_t)w;
    }
    for (int i = 0; i < depth && ok; i++) {
        w = snprintf(buf + pos, cap - pos, "#if F_%d\n", i);
        ok = (w > 0 && pos + (size_t)w < cap);
        if (ok) {
            pos += (size_t)w;
        }
    }
    if (ok) {
        w = snprintf(
            buf + pos, cap - pos,
            "  public static int DeepField;\n"
            "  public static int DeepMethod() { int LocalOnly() => 1; return LocalOnly(); }\n");
        ok = (w > 0 && pos + (size_t)w < cap);
        if (ok) {
            pos += (size_t)w;
        }
    }
    for (int i = 0; i < depth && ok; i++) {
        w = snprintf(buf + pos, cap - pos, "#endif\n");
        ok = (w > 0 && pos + (size_t)w < cap);
        if (ok) {
            pos += (size_t)w;
        }
    }
    if (ok) {
        w = snprintf(buf + pos, cap - pos, "  extension(string text) {\n");
        ok = (w > 0 && pos + (size_t)w < cap);
        if (ok) {
            pos += (size_t)w;
        }
    }
    for (int i = 0; i < depth && ok; i++) {
        w = snprintf(buf + pos, cap - pos, "#if E_%d\n", i);
        ok = (w > 0 && pos + (size_t)w < cap);
        if (ok) {
            pos += (size_t)w;
        }
    }
    if (ok) {
        w = snprintf(buf + pos, cap - pos,
                     "    public int DeepExt() { int ExtLocal() => 2; return ExtLocal(); }\n");
        ok = (w > 0 && pos + (size_t)w < cap);
        if (ok) {
            pos += (size_t)w;
        }
    }
    for (int i = 0; i < depth && ok; i++) {
        w = snprintf(buf + pos, cap - pos, "#endif\n");
        ok = (w > 0 && pos + (size_t)w < cap);
        if (ok) {
            pos += (size_t)w;
        }
    }
    if (ok) {
        w = snprintf(buf + pos, cap - pos,
                     "  }\n}\npublic static class Decoy {\n"
                     "  public static int DeepField;\n"
                     "  public static int DeepMethod() => 0;\n"
                     "  public static int DeepExt() => 0;\n}\n");
        ok = (w > 0 && pos + (size_t)w < cap);
    }
    if (!ok) {
        free(buf);
        return false;
    }
    CBMFileResult *r = extract(buf, CBM_LANG_CSHARP, "t", "CsDeep.cs");
    free(buf);
    if (!r || r->has_error) {
        fprintf(stderr, "csharp deep #if parse error (r=%p)\n", (void *)r);
        if (r) {
            cbm_free_result(r);
        }
        return false;
    }
    int deep_m = mi_count_on(r, "Method", "t.CsDeep.CsDeep");
    int deep_f = mi_count_on(r, "Field", "t.CsDeep.CsDeep");
    int deep_v = mi_count_on(r, "Variable", "t.CsDeep.CsDeep");
    int decoy_m = mi_count_on(r, "Method", "t.CsDeep.Decoy");
    int decoy_f = mi_count_on(r, "Field", "t.CsDeep.Decoy");
    int decoy_v = mi_count_on(r, "Variable", "t.CsDeep.Decoy");
    int bare_v = mi_count_on(r, "Variable", NULL);
    ok = (deep_m == 2 && deep_f == 1 && deep_v == 0 && decoy_m == 2 && decoy_f == 1 &&
          decoy_v == 0 && bare_v == 0 &&
          mi_has_def_on(r, "Field", "t.CsDeep.CsDeep", "DeepField", "t.CsDeep.CsDeep.DeepField",
                        (uint32_t)(depth + 2)) &&
          mi_has_def_on(r, "Method", "t.CsDeep.CsDeep", "DeepMethod", "t.CsDeep.CsDeep.DeepMethod",
                        (uint32_t)(depth + 3)) &&
          mi_has_def_on(r, "Method", "t.CsDeep.CsDeep", "DeepExt", "t.CsDeep.CsDeep.DeepExt",
                        (uint32_t)(3 * depth + 5)) &&
          mi_has_def_on(r, "Field", "t.CsDeep.Decoy", "DeepField", "t.CsDeep.Decoy.DeepField", 0) &&
          !has_def_any(r, "extension") && !has_def_any(r, "LocalOnly") &&
          !has_def_any(r, "ExtLocal"));
    if (!ok) {
        fprintf(stderr, "csharp deep #if depth=%d: deep=(%d,%d,%d) decoy=(%d,%d,%d) bare_v=%d\n",
                depth, deep_m, deep_f, deep_v, decoy_m, decoy_f, decoy_v, bare_v);
    }
    cbm_free_result(r);
    return ok;
}

static bool mi_check_csharp_elif_chain(int branches) {
    if (branches <= 0) {
        return false;
    }
    size_t cap = (size_t)(branches + 16) * 96 + 256;
    char *buf = malloc(cap);
    if (!buf) {
        return false;
    }
    size_t pos = 0;
    int w = snprintf(buf + pos, cap - pos, "public class CsDispatch {\n");
    bool ok = (w > 0 && pos + (size_t)w < cap);
    if (ok) {
        pos += (size_t)w;
    }
    for (int i = 0; i < branches && ok; i++) {
        const char *kw = (i == 0) ? "#if" : "#elif";
        w = snprintf(buf + pos, cap - pos,
                     "%s A_%d\n  public int F_%d;\n  public int M_%d() => %d;\n", kw, i, i, i, i);
        ok = (w > 0 && pos + (size_t)w < cap);
        if (ok) {
            pos += (size_t)w;
        }
    }
    if (ok) {
        w = snprintf(
            buf + pos, cap - pos,
            "#else\n  public int F_else;\n  public int M_else() => -1;\n#endif\n"
            "  public int F_tail;\n  public int M_tail() => -2;\n}\n"
            "public class Decoy {\n  public int F_else;\n  public int M_else() => 0;\n}\n");
        ok = (w > 0 && pos + (size_t)w < cap);
    }
    if (!ok) {
        free(buf);
        return false;
    }
    CBMFileResult *r = extract(buf, CBM_LANG_CSHARP, "t", "CsDispatch.cs");
    free(buf);
    if (!r || r->has_error) {
        fprintf(stderr, "csharp elif parse error (r=%p)\n", (void *)r);
        if (r) {
            cbm_free_result(r);
        }
        return false;
    }
    int want = branches + 2;
    int got_m = mi_count_on(r, "Method", "t.CsDispatch.CsDispatch");
    int got_f = mi_count_on(r, "Field", "t.CsDispatch.CsDispatch");
    int got_v = mi_count_on(r, "Variable", "t.CsDispatch.CsDispatch");
    int decoy_m = mi_count_on(r, "Method", "t.CsDispatch.Decoy");
    int decoy_f = mi_count_on(r, "Field", "t.CsDispatch.Decoy");
    ok = (got_m == want && got_f == want && got_v == 0 && decoy_m == 1 && decoy_f == 1);
    if (!ok) {
        fprintf(stderr,
                "csharp elif branches=%d: methods=%d fields=%d (want %d) vars=%d decoy=(%d,%d)\n",
                branches, got_m, got_f, want, got_v, decoy_m, decoy_f);
    }
    for (int i = 0; i < branches && ok; i++) {
        char mname[32];
        char mqn[96];
        char fname[32];
        char fqn[96];
        int mw = snprintf(mname, sizeof(mname), "M_%d", i);
        int mqw = snprintf(mqn, sizeof(mqn), "t.CsDispatch.CsDispatch.M_%d", i);
        int fw = snprintf(fname, sizeof(fname), "F_%d", i);
        int fqw = snprintf(fqn, sizeof(fqn), "t.CsDispatch.CsDispatch.F_%d", i);
        if (mw <= 0 || (size_t)mw >= sizeof(mname) || mqw <= 0 || (size_t)mqw >= sizeof(mqn) ||
            fw <= 0 || (size_t)fw >= sizeof(fname) || fqw <= 0 || (size_t)fqw >= sizeof(fqn) ||
            !mi_has_def_on(r, "Method", "t.CsDispatch.CsDispatch", mname, mqn,
                           (uint32_t)(4 + 3 * i)) ||
            !mi_has_def_on(r, "Field", "t.CsDispatch.CsDispatch", fname, fqn,
                           (uint32_t)(3 + 3 * i))) {
            ok = false;
        }
    }
    if (ok) {
        ok = mi_has_def_on(r, "Method", "t.CsDispatch.CsDispatch", "M_else",
                           "t.CsDispatch.CsDispatch.M_else", (uint32_t)(4 + 3 * branches)) &&
             mi_has_def_on(r, "Field", "t.CsDispatch.CsDispatch", "F_else",
                           "t.CsDispatch.CsDispatch.F_else", (uint32_t)(3 + 3 * branches)) &&
             mi_has_def_on(r, "Method", "t.CsDispatch.CsDispatch", "M_tail",
                           "t.CsDispatch.CsDispatch.M_tail", (uint32_t)(7 + 3 * branches)) &&
             mi_has_def_on(r, "Field", "t.CsDispatch.CsDispatch", "F_tail",
                           "t.CsDispatch.CsDispatch.F_tail", (uint32_t)(6 + 3 * branches)) &&
             mi_has_def_on(r, "Method", "t.CsDispatch.Decoy", "M_else", "t.CsDispatch.Decoy.M_else",
                           0) &&
             mi_has_def_on(r, "Field", "t.CsDispatch.Decoy", "F_else", "t.CsDispatch.Decoy.F_else",
                           0);
    }
    cbm_free_result(r);
    return ok;
}

TEST(member_iter_conditional_depth_past_16) {
    /* Exact boundary: 16 arms fit the old depth-16 cap; 16+#else (depth 17),
     * 24+#else, 64+#else, and mixed CRLF/LF must keep every method and field. */
    ASSERT_TRUE(mi_check_cpp_elif_chain(16, false, false, "\n", "\n"));
    ASSERT_TRUE(mi_check_cpp_elif_chain(16, true, false, "\n", "\n"));
    ASSERT_TRUE(mi_check_cpp_elif_chain(24, true, false, "\n", "\n"));
    ASSERT_TRUE(mi_check_cpp_elif_chain(24, true, false, "\r\n", "\n"));
    ASSERT_TRUE(mi_check_cpp_elif_chain(64, true, false, "\n", "\n"));
    /* Empty #else past depth 16 unwinds cleanly to trailing members. */
    ASSERT_TRUE(mi_check_cpp_elif_chain(20, true, true, "\n", "\n"));
    /* C struct fields nested 20 #ifdef levels deep plus an #else branch. */
    ASSERT_TRUE(mi_check_c_nested_ifdef_fields(20));
    /* C# class members, extension block members, and #if/#elif/#else chain past 16. */
    ASSERT_TRUE(mi_check_csharp_deep_if(20));
    ASSERT_TRUE(mi_check_csharp_elif_chain(20));
    /* Negative controls: 20 nested empty #ifdefs produce zero ghost members
     * and unwind cleanly back to siblings after #endif. */
    ASSERT_TRUE(mi_check_empty_nested_ifdef(20, false));
    ASSERT_TRUE(mi_check_empty_nested_ifdef(20, true));
    PASS();
}

/* --- Rust enum --- */
TEST(rust_enum) {
    CBMFileResult *r =
        extract("pub enum Direction { North, South, East, West }\n", CBM_LANG_RUST, "t", "dir.rs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(r->defs.count, 1);
    cbm_free_result(r);
    PASS();
}

/* --- C++ function (standalone) --- */
TEST(cpp_function) {
    CBMFileResult *r = extract("#include <string>\nstd::string greet(const std::string& name) { "
                               "return \"Hello \" + name; }\nint main() { return 0; }\n",
                               CBM_LANG_CPP, "t", "main.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(r->defs.count, 1);
    cbm_free_result(r);
    PASS();
}

/* #1266: GoogleTest TEST() macros with the same name collapse into a single
 * node when multiple tests share a file. Each must mint a distinct Function
 * node whose name encodes the suite and case arguments. */
TEST(cpp_gtest_same_name_collision_issue1266) {
    CBMFileResult *r = extract("namespace demo { int assembleWidget(int s) { return s * 2; } }\n"
                               "TEST(WidgetSuite, DoublesSmallSize) { demo::assembleWidget(1); }\n"
                               "TEST(WidgetSuite, DoublesZero) { demo::assembleWidget(0); }\n"
                               "TEST(WidgetSuite, DoublesLargeSize) {\n"
                               "  demo::assembleWidget(1000);\n"
                               "}\n",
                               CBM_LANG_CPP, "t", "direct_test.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT(has_def(r, "Function", "TEST_WidgetSuite_DoublesSmallSize"));
    ASSERT(has_def(r, "Function", "TEST_WidgetSuite_DoublesZero"));
    ASSERT(has_def(r, "Function", "TEST_WidgetSuite_DoublesLargeSize"));
    ASSERT(!has_def(r, "Function", "TEST"));
    cbm_free_result(r);
    PASS();
}

/* #1266: TEST_F fixture macro also produces unique names. */
TEST(cpp_gtest_f_unique_name_issue1266) {
    CBMFileResult *r = extract("TEST_F(MyFixture, FirstTest) { doStuff(); }\n"
                               "TEST_F(MyFixture, SecondTest) { doOtherStuff(); }\n",
                               CBM_LANG_CPP, "t", "fixture_test.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT(has_def(r, "Function", "TEST_F_MyFixture_FirstTest"));
    ASSERT(has_def(r, "Function", "TEST_F_MyFixture_SecondTest"));
    ASSERT(!has_def(r, "Function", "TEST_F"));
    cbm_free_result(r);
    PASS();
}

/* A call written in a GoogleTest body belongs to the test's own node. The def
 * walk names TEST(Suite, Case) TEST_Suite_Case (#1266), so the three places
 * that name the caller of a call must name it the same way: the call-scope
 * walk (CBMCall.enclosing_func_qn), the enclosing-function helper behind the
 * reference extractors (CBMUsage.enclosing_func_qn) and the C/C++ engine
 * (CBMResolvedCall.caller_qn). Under the bare macro name no node exists, and
 * the pipeline sources every such call at the file. One row per macro form
 * the def walk renames, plus one inside a namespace. */
static const char gtest_caller_src[] =
    "int helper_sum(int a, int b) { return a + b; }\n"
    "int kLimit = 3;\n"
    "TEST(WidgetSuite, Adds) { helper_sum(1, kLimit); }\n"
    "TEST_F(WidgetFixture, Runs) { helper_sum(2, kLimit); }\n"
    "TEST_P(WidgetParam, Each) { helper_sum(3, kLimit); }\n"
    "TYPED_TEST(WidgetTyped, Holds) { helper_sum(4, kLimit); }\n"
    "TYPED_TEST_P(WidgetTypedP, Keeps) { helper_sum(5, kLimit); }\n"
    "namespace demo {\n"
    "TEST(NsSuite, Inside) { helper_sum(6, kLimit); }\n"
    "}\n";

static const char *const gtest_caller_names[] = {
    "TEST_WidgetSuite_Adds",        "TEST_F_WidgetFixture_Runs",       "TEST_P_WidgetParam_Each",
    "TYPED_TEST_WidgetTyped_Holds", "TYPED_TEST_P_WidgetTypedP_Keeps", "demo.TEST_NsSuite_Inside"};

static int count_resolved_from(const CBMFileResult *r, const char *caller_qn,
                               const char *callee_suffix) {
    int count = 0;
    size_t sl = strlen(callee_suffix);
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *rc = &r->resolved_calls.items[i];
        size_t cl = rc->callee_qn ? strlen(rc->callee_qn) : 0;
        if (rc->caller_qn && strcmp(rc->caller_qn, caller_qn) == 0 && cl >= sl &&
            strcmp(rc->callee_qn + cl - sl, callee_suffix) == 0) {
            count++;
        }
    }
    return count;
}

TEST(cpp_gtest_body_caller_is_test_node) {
    CBMFileResult *r = extract(gtest_caller_src, CBM_LANG_CPP, "t", "widget_test.cc");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    /* Inputs reached: every body's call and reference was extracted. */
    ASSERT_EQ(count_calls_named(r, "helper_sum"), 6);
    ASSERT_EQ(count_usages_named(r, "kLimit"), 6);
    for (size_t i = 0; i < sizeof(gtest_caller_names) / sizeof(gtest_caller_names[0]); i++) {
        const CBMDefinition *def = find_def_in_module(r, gtest_caller_names[i]);
        if (!def) {
            printf("  no definition %s\n", gtest_caller_names[i]);
        }
        ASSERT_NOT_NULL(def);
        int calls = count_calls_from(r, "helper_sum", def->qualified_name);
        int refs = count_usages_from(r, "kLimit", def->qualified_name);
        int lsp = count_resolved_from(r, def->qualified_name, ".helper_sum");
        if (calls != 1 || refs != 1 || lsp != 1) {
            printf("  %s: calls %d, references %d, engine %d\n", def->qualified_name, calls, refs,
                   lsp);
        }
        ASSERT_EQ(calls, 1); /* RED on 08a7a586: the call-scope walk says <module>.TEST */
        ASSERT_EQ(refs, 1);  /* RED on 08a7a586: cbm_enclosing_func_qn says <module>.TEST */
        ASSERT_EQ(lsp, 1);   /* RED on 08a7a586: the engine's caller is <module>.TEST */
    }
    /* Nothing is left on the bare macro names (the positive rows above are the
     * partner: the same calls, under the test names). */
    static const char *const bare[] = {"TEST",       "TEST_F",       "TEST_P",
                                       "TYPED_TEST", "TYPED_TEST_P", "demo.TEST"};
    for (size_t i = 0; i < sizeof(bare) / sizeof(bare[0]); i++) {
        char qn[256];
        snprintf(qn, sizeof(qn), "%s.%s", r->module_qn, bare[i]);
        ASSERT_EQ(count_calls_from(r, "helper_sum", qn), 0);
        ASSERT_EQ(count_usages_from(r, "kLimit", qn), 0);
        ASSERT_EQ(count_resolved_from(r, qn, ".helper_sum"), 0);
    }
    cbm_free_result(r);
    PASS();
}

/* Every C++ file is also read a second time after the built-in preprocessor,
 * and that view can spell a test's head differently: a project macro among the
 * arguments is expanded, comments are gone, and a project's own TEST macro is
 * replaced by its expansion. The second view must still name the body as the
 * raw view's definition, or the same call is drawn from the test node and, a
 * second time, from the File. The definition's name drops comments from the
 * head's arguments. Rows of each view are counted per origin, so the second
 * view is shown to have run (the positive partner of "no other caller"). */
static int pp_rows(const CBMFileResult *r, const char *callee, const char *ref,
                   const char *caller_qn, CBMSourceOrigin origin, int *calls, int *engine,
                   int *refs) {
    *calls = *engine = *refs = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *c = &r->calls.items[i];
        *calls += c->callee_name && strcmp(c->callee_name, callee) == 0 &&
                  c->source_origin == origin && c->enclosing_func_qn &&
                  (!caller_qn || strcmp(c->enclosing_func_qn, caller_qn) == 0);
    }
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *rc = &r->resolved_calls.items[i];
        size_t cl = rc->callee_qn ? strlen(rc->callee_qn) : 0;
        size_t nl = strlen(callee);
        *engine += rc->kind == CBM_RESOLVED_INVOCATION && rc->source_origin == origin && cl > nl &&
                   rc->callee_qn[cl - nl - 1] == '.' &&
                   strcmp(rc->callee_qn + cl - nl, callee) == 0 && rc->caller_qn &&
                   (!caller_qn || strcmp(rc->caller_qn, caller_qn) == 0);
    }
    for (int i = 0; i < r->usages.count; i++) {
        const CBMUsage *u = &r->usages.items[i];
        *refs += u->ref_name && strcmp(u->ref_name, ref) == 0 && u->source_origin == origin &&
                 u->enclosing_func_qn &&
                 (!caller_qn || strcmp(u->enclosing_func_qn, caller_qn) == 0);
    }
    return *calls + *engine + *refs;
}

/* `callee` and `ref` occur in this test's body only. */
static int assert_pp_view_names_raw_test(const CBMFileResult *r, const char *def_name,
                                         const char *callee, const char *ref) {
    const CBMDefinition *def = NULL;
    for (int i = 0; i < r->defs.count; i++) {
        if (r->defs.items[i].name && strcmp(r->defs.items[i].name, def_name) == 0) {
            def = &r->defs.items[i];
        }
    }
    if (!def) {
        printf("  no definition named %s\n", def_name);
    }
    ASSERT_NOT_NULL(def);
    int any[3];
    int own[3];
    for (int origin = 0; origin < 2; origin++) {
        CBMSourceOrigin o = origin ? CBM_SOURCE_ORIGIN_PREPROCESSED : CBM_SOURCE_ORIGIN_RAW;
        (void)pp_rows(r, callee, ref, NULL, o, &any[0], &any[1], &any[2]);
        (void)pp_rows(r, callee, ref, def->qualified_name, o, &own[0], &own[1], &own[2]);
        if (any[0] != own[0] || any[1] != own[1] || any[2] != own[2]) {
            printf(
                "  %s, %s view: calls %d of %d, engine %d of %d, references %d of %d at the test\n",
                def_name, origin ? "preprocessed" : "raw", own[0], any[0], own[1], any[1], own[2],
                any[2]);
        }
        /* Both views saw the call, its resolution and the reference. */
        ASSERT_GTE(any[0], 1);
        ASSERT_GTE(any[1], 1);
        ASSERT_GTE(any[2], 1);
        /* RED on cbm-ctest-caller-c2a10ffd: the preprocessed view names the
         * test from its own head text, a name no definition carries. */
        ASSERT_EQ(own[0], any[0]);
        ASSERT_EQ(own[1], any[1]);
        ASSERT_EQ(own[2], any[2]);
    }
    return 0;
}

TEST(cpp_gtest_preprocessed_view_names_the_raw_test) {
    static const char suites[] = "int kVia = 1;\n"
                                 "int kBlock = 2;\n"
                                 "int kLine = 3;\n"
                                 "int via_target(int v) { return v; }\n"
                                 "int block_target(int v) { return v; }\n"
                                 "int line_target(int v) { return v; }\n"
                                 "#define MY_SUITE RealSuite\n"
                                 "TEST(MY_SUITE, ViaMacro) { via_target(kVia); }\n"
                                 "TEST(CommentSuite /* c */, Commented) { block_target(kBlock); }\n"
                                 "TEST(LineCommentSuite,  // why\n"
                                 "     LineCommented) {\n"
                                 "  line_target(kLine);\n"
                                 "}\n";
    CBMFileResult *r = extract(suites, CBM_LANG_CPP, "t", "misc_test.cc");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    /* The definitions keep the raw head's names, without its comments
     * (RED on cbm-ctest-caller-c2a10ffd: TEST_CommentSuite_/\* c *\/). */
    ASSERT_EQ(assert_pp_view_names_raw_test(r, "TEST_MY_SUITE_ViaMacro", "via_target", "kVia"), 0);
    ASSERT_EQ(
        assert_pp_view_names_raw_test(r, "TEST_CommentSuite_Commented", "block_target", "kBlock"),
        0);
    ASSERT_EQ(assert_pp_view_names_raw_test(r, "TEST_LineCommentSuite_LineCommented", "line_target",
                                            "kLine"),
              0);
    cbm_free_result(r);

    /* A project's own one-argument TEST macro: the def walk names its use
     * TEST_alpha, the second view sees `void test_alpha()`. */
    static const char own[] = "int kShared = 1;\n"
                              "int helper_b(int v) { return v; }\n"
                              "#define TEST(name) void test_##name()\n"
                              "TEST(alpha) { helper_b(kShared); }\n";
    r = extract(own, CBM_LANG_CPP, "t", "own_test_macro.cc");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_EQ(assert_pp_view_names_raw_test(r, "TEST_alpha", "helper_b", "kShared"), 0);
    cbm_free_result(r);
    PASS();
}

/* Two tests on one line share their raw line span, so the second view cannot
 * tell them apart by lines: each keeps the name its own head gives, which is
 * the raw view's name when the two heads read the same. */
TEST(cpp_gtest_preprocessed_view_one_line_pair) {
    static const char src[] = "int kShared = 1;\n"
                              "int helper_c(int v) { return v; }\n"
                              "#define UNUSED_MACRO 1\n"
                              "TEST(PairSuite, First) { helper_c(kShared); } "
                              "TEST(PairSuite, Second) { helper_c(kShared); }\n";
    CBMFileResult *r = extract(src, CBM_LANG_CPP, "t", "pair_test.cc");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *first = find_def_in_module(r, "TEST_PairSuite_First");
    const CBMDefinition *second = find_def_in_module(r, "TEST_PairSuite_Second");
    ASSERT_NOT_NULL(first);
    ASSERT_NOT_NULL(second);
    int any[3];
    int a[3];
    int b[3];
    (void)pp_rows(r, "helper_c", "kShared", NULL, CBM_SOURCE_ORIGIN_PREPROCESSED, &any[0], &any[1],
                  &any[2]);
    (void)pp_rows(r, "helper_c", "kShared", first->qualified_name, CBM_SOURCE_ORIGIN_PREPROCESSED,
                  &a[0], &a[1], &a[2]);
    (void)pp_rows(r, "helper_c", "kShared", second->qualified_name, CBM_SOURCE_ORIGIN_PREPROCESSED,
                  &b[0], &b[1], &b[2]);
    ASSERT_EQ(any[0], 2); /* the second view ran and saw both calls */
    ASSERT_EQ(a[0], 1);
    ASSERT_EQ(b[0], 1);
    ASSERT_EQ(a[1] + b[1], any[1]);
    cbm_free_result(r);
    PASS();
}

/* The preprocessed view finds the raw test of a body by a binary search over
 * the file's test spans, sorted once per file, and over the view's indexed
 * top-level definitions: counted work (spans indexed, nodes walked, search
 * steps) grows like n log n with the number of tests, never n^2. So it pins
 * "not worse than main's growth": main's own calls pass on such a file grows
 * faster than n log n (not counted here), and this change adds no growth of
 * its own beyond n log n. */
static uint64_t pp_test_span_work(int tests, int *at_tests) {
    size_t cap = (size_t)tests * 64 + 256;
    char *src = malloc(cap);
    if (!src) {
        return UINT64_MAX;
    }
    int off = snprintf(src, cap, "int span_target() { return 0; }\n#define SPAN_UNUSED 1\n");
    for (int i = 0; i < tests; i++) {
        off += snprintf(src + off, cap - (size_t)off,
                        "TEST(SpanSuite, Case%d) { span_target(); }\n", i);
    }
    cbm_test_span_test_reset();
    CBMFileResult *r = cbm_extract_file(src, off, CBM_LANG_CPP, "t", "span_test.cc", 0, NULL, NULL);
    free(src);
    uint64_t work = r ? cbm_test_span_test_work() : UINT64_MAX;
    *at_tests = 0;
    for (int i = 0; r && i < r->calls.count; i++) {
        const CBMCall *c = &r->calls.items[i];
        *at_tests += c->source_origin == CBM_SOURCE_ORIGIN_PREPROCESSED && c->callee_name &&
                     strcmp(c->callee_name, "span_target") == 0 && c->enclosing_func_qn &&
                     strstr(c->enclosing_func_qn, ".TEST_SpanSuite_Case") != NULL;
    }
    cbm_free_result(r);
    return work;
}

TEST(cpp_gtest_preprocessed_view_lookup_growth) {
    enum { SMALL = 100, BIG = 1000, WORK_RATIO_MAX = 20 };
    int small_at = 0;
    int big_at = 0;
    uint64_t small = pp_test_span_work(SMALL, &small_at);
    uint64_t big = pp_test_span_work(BIG, &big_at);
    fprintf(stderr, "  [pp-test-spans] work(%d)=%llu work(%d)=%llu\n", SMALL,
            (unsigned long long)small, BIG, (unsigned long long)big);
    ASSERT_TRUE(small != UINT64_MAX && big != UINT64_MAX);
    ASSERT_EQ(small_at, SMALL); /* the second view ran and placed every body */
    ASSERT_EQ(big_at, BIG);
    ASSERT_GTE(small, (uint64_t)SMALL);
    ASSERT(big <= small * WORK_RATIO_MAX); /* 10x input: n log n is about 15x, n^2 100x */
    PASS();
}

/* --- C++ out-of-line method definitions (#428) ---
 * A .cpp defining methods of a class declared elsewhere (not in this TU).
 * Pre-fix these were recorded as free Functions (label "Function", no
 * parent_class); they must be Methods linked to their enclosing class via
 * parent_class. (The helper also descends nested scopes `ns::Class::method` to
 * the immediate class, but tree-sitter-cpp parses a synthetic doubly-qualified
 * out-of-line def in isolation as an ERROR node, so that path is exercised by
 * real codebases rather than this isolated unit fixture.) */
TEST(cpp_out_of_line_method_issue428) {
    CBMFileResult *r = extract("void Foo::bar() {}\n"
                               "int Foo::baz() { return 0; }\n",
                               CBM_LANG_CPP, "t", "foo.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT(has_def(r, "Method", "bar"));
    ASSERT(has_def(r, "Method", "baz"));
    ASSERT(!has_def(r, "Function", "bar")); /* not a free function */
    /* parent_class links to the enclosing class QN */
    int checked = 0;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (strcmp(d->name, "bar") == 0 && strcmp(d->label, "Method") == 0) {
            ASSERT_NOT_NULL(d->parent_class);
            ASSERT(strstr(d->parent_class, "Foo") != NULL);
            checked = 1;
        }
    }
    ASSERT(checked);
    cbm_free_result(r);
    PASS();
}

/* Issue #438: a C function_definition has no `name` field — the name lives in the
 * declarator chain. Calls inside a C function must be attributed to the enclosing
 * function, not the module. Pre-fix, enclosing_func_qn fell back to the module QN. */
TEST(c_caller_attribution) {
    CBMFileResult *r = extract("int helper(int x) { return x; }\n"
                               "int caller(void) { return helper(1); }\n",
                               CBM_LANG_C, "t", "main.c");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GT(r->calls.count, 0);
    int saw_helper = 0;
    for (int i = 0; i < r->calls.count; i++) {
        if (strcmp(r->calls.items[i].callee_name, "helper") == 0) {
            saw_helper = 1;
            /* enclosing_func_qn must be the function, NOT empty and NOT the module QN. */
            ASSERT_NOT_NULL(r->calls.items[i].enclosing_func_qn);
            ASSERT_FALSE(strcmp(r->calls.items[i].enclosing_func_qn, "") == 0);
            ASSERT_FALSE(strcmp(r->calls.items[i].enclosing_func_qn, "t.main") == 0);
        }
    }
    ASSERT(saw_helper);
    cbm_free_result(r);
    PASS();
}

/* adc8304 (the dedup refactor bundled into #463) re-pointed the C/C++ enclosing-
 * function resolver at the canonical declarator walker: qualified names (Foo::bar)
 * now resolve via resolve_qualified_name(), and `type_identifier` was dropped from
 * the terminal-name set. These guard that out-of-line C++ method / ctor / dtor
 * definitions still attribute their inner calls to the enclosing function, not the
 * module — i.e. that the dedup did not reintroduce the #438 regression on the
 * qualified-declarator path. Module QN for "m.cpp" under prefix "t" is "t.m". */
TEST(cpp_out_of_line_method_caller_attribution) {
    CBMFileResult *r = extract("struct Foo { void bar(); };\n"
                               "int helper(int x) { return x; }\n"
                               "void Foo::bar() { helper(1); }\n",
                               CBM_LANG_CPP, "t", "m.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GT(r->calls.count, 0);
    int saw_helper = 0;
    for (int i = 0; i < r->calls.count; i++) {
        if (strcmp(r->calls.items[i].callee_name, "helper") == 0) {
            saw_helper = 1;
            /* enclosing must be the out-of-line method, NOT empty and NOT the module. */
            ASSERT_NOT_NULL(r->calls.items[i].enclosing_func_qn);
            ASSERT_FALSE(strcmp(r->calls.items[i].enclosing_func_qn, "") == 0);
            ASSERT_FALSE(strcmp(r->calls.items[i].enclosing_func_qn, "t.m") == 0);
        }
    }
    ASSERT(saw_helper);
    cbm_free_result(r);
    PASS();
}

/* Out-of-line constructor (Foo::Foo) and destructor (Foo::~Foo) exercise the
 * identifier and destructor_name branches of resolve_qualified_name(). A call
 * inside either must attribute to that special member, not the module. */
TEST(cpp_out_of_line_ctor_dtor_caller_attribution) {
    CBMFileResult *r = extract("struct Foo { Foo(); ~Foo(); };\n"
                               "int helper(int x) { return x; }\n"
                               "Foo::Foo() { helper(1); }\n"
                               "Foo::~Foo() { helper(2); }\n",
                               CBM_LANG_CPP, "t", "m.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GT(r->calls.count, 0);
    int helper_calls = 0;
    for (int i = 0; i < r->calls.count; i++) {
        if (strcmp(r->calls.items[i].callee_name, "helper") == 0) {
            helper_calls++;
            ASSERT_NOT_NULL(r->calls.items[i].enclosing_func_qn);
            ASSERT_FALSE(strcmp(r->calls.items[i].enclosing_func_qn, "") == 0);
            ASSERT_FALSE(strcmp(r->calls.items[i].enclosing_func_qn, "t.m") == 0);
        }
    }
    ASSERT(helper_calls >= 1);
    cbm_free_result(r);
    PASS();
}

TEST(cpp_template_out_of_line_method_is_a_method_of_its_class) {
    CBMFileResult *r = extract("int helper(int x) { return x; }\n"
                               "template <typename T> int Pool::Evict(T x) { return helper(1); }\n"
                               "template <> inline void Pool::Begin(int x) { helper(2); }\n"
                               "template <typename T> void Vec<T>::push(T x) { helper(3); }\n"
                               "template <> void Vec<int>::clear() { helper(4); }\n",
                               CBM_LANG_CPP, "t", "m.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Method", "Evict"));
    ASSERT(has_def(r, "Method", "Begin"));
    ASSERT(!has_def(r, "Function", "Evict"));
    ASSERT(!has_def(r, "Function", "Begin"));
    int attributed = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const char *owner = r->calls.items[i].enclosing_func_qn;
        if (strcmp(r->calls.items[i].callee_name, "helper") != 0 || !owner) {
            continue;
        }
        for (int d = 0; d < r->defs.count; d++) {
            const CBMDefinition *def = &r->defs.items[d];
            if (strcmp(def->label, "Method") == 0 && def->parent_class &&
                strcmp(def->qualified_name, owner) == 0) {
                attributed++;
            }
        }
    }
    ASSERT_EQ(attributed, 4);
    const struct {
        const char *name;
        const char *parent;
    } parents[] = {{"push", "t.m.Vec"}, {"clear", "t.m.Vec<int>"}};
    for (size_t p = 0; p < sizeof(parents) / sizeof(parents[0]); p++) {
        int found = 0;
        for (int d = 0; d < r->defs.count; d++) {
            const CBMDefinition *def = &r->defs.items[d];
            if (strcmp(def->name, parents[p].name) == 0 && def->parent_class &&
                strcmp(def->parent_class, parents[p].parent) == 0) {
                found++;
            }
        }
        ASSERT_EQ(found, 1);
    }
    cbm_free_result(r);
    PASS();
}

TEST(cpp_partial_specialization_out_of_line_method_belongs_to_its_specialization) {
    CBMFileResult *r = extract("template <typename T> struct Box { void put(T x); };\n"
                               "template <typename T> struct Box<T *> { void put(T *x); };\n"
                               "template <typename T> void Box<T *>::put(T *x) {}\n"
                               "template <typename T> void Box<T>::put(T x) {}\n"
                               "template <typename T> template <typename U> "
                               "void Box<T>::take(U u) {}\n",
                               CBM_LANG_CPP, "t", "m.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMDefinition *classes[2] = {NULL, NULL};
    int class_count = 0;
    for (int d = 0; d < r->defs.count; d++) {
        if (strcmp(r->defs.items[d].label, "Class") == 0 && class_count < 2) {
            classes[class_count++] = &r->defs.items[d];
        }
    }
    ASSERT_EQ(class_count, 2);
    const CBMDefinition *primary =
        classes[0]->start_line < classes[1]->start_line ? classes[0] : classes[1];
    const CBMDefinition *partial = primary == classes[0] ? classes[1] : classes[0];
    const CBMDefinition *bodies[2] = {NULL, NULL};
    int body_count = 0;
    for (int d = 0; d < r->defs.count; d++) {
        const CBMDefinition *def = &r->defs.items[d];
        if (strcmp(def->label, "Method") == 0 && strcmp(def->name, "put") == 0 &&
            def->start_line > partial->start_line && body_count < 2) {
            bodies[body_count++] = def;
        }
    }
    ASSERT_EQ(body_count, 2);
    const CBMDefinition *first =
        bodies[0]->start_line < bodies[1]->start_line ? bodies[0] : bodies[1];
    const CBMDefinition *second = first == bodies[0] ? bodies[1] : bodies[0];
    ASSERT_NOT_NULL(first->parent_class);
    ASSERT_NOT_NULL(second->parent_class);
    ASSERT_STR_EQ(first->parent_class, partial->qualified_name);
    ASSERT_STR_EQ(second->parent_class, primary->qualified_name);
    int take_in_primary = 0;
    for (int d = 0; d < r->defs.count; d++) {
        const CBMDefinition *def = &r->defs.items[d];
        take_in_primary += strcmp(def->label, "Method") == 0 && strcmp(def->name, "take") == 0 &&
                           def->parent_class &&
                           strcmp(def->parent_class, primary->qualified_name) == 0;
    }
    ASSERT_EQ(take_in_primary, 1);
    cbm_free_result(r);
    PASS();
}

TEST(cpp_variadic_and_template_template_class_methods_belong_to_the_class) {
    CBMFileResult *r = extract("template <typename... Ts> struct Tup { void f(); };\n"
                               "template <typename... Ts> void Tup<Ts...>::f() {}\n"
                               "template <template <class> class C> struct Hold { void g(); };\n"
                               "template <template <class> class C> void Hold<C>::g() {}\n"
                               "template <int N> struct Arr { void h(); };\n"
                               "template <int N> void Arr<N>::h() {}\n"
                               "template <typename K, typename V> struct Map { void k(); };\n"
                               "template <typename K, typename V> void Map<K, V>::k() {}\n",
                               CBM_LANG_CPP, "t", "m.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const struct {
        const char *method;
        const char *owner;
    } cases[] = {{"f", "Tup"}, {"g", "Hold"}, {"h", "Arr"}, {"k", "Map"}};
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        const char *owner_qn = NULL;
        const char *parent = NULL;
        for (int d = 0; d < r->defs.count; d++) {
            const CBMDefinition *def = &r->defs.items[d];
            if (strcmp(def->label, "Class") == 0 && strcmp(def->name, cases[c].owner) == 0) {
                owner_qn = def->qualified_name;
            }
            if (strcmp(def->label, "Method") == 0 && strcmp(def->name, cases[c].method) == 0 &&
                def->parent_class) {
                parent = def->parent_class;
            }
        }
        ASSERT_NOT_NULL(owner_qn);
        ASSERT_NOT_NULL(parent);
        ASSERT_STR_EQ(parent, owner_qn);
    }
    cbm_free_result(r);
    PASS();
}

TEST(cpp_namespace_qualified_definition_stays_a_function) {
    CBMFileResult *r = extract("int helper(int x) { return x; }\n"
                               "namespace ns {\n"
                               "template <class T> void f(T x);\n"
                               "void g();\n"
                               "}\n"
                               "namespace a::b { void h(); }\n"
                               "template <class T> void ns::f(T x) { helper(1); }\n"
                               "void ns::g() { helper(2); }\n"
                               "void a::b::h() { helper(3); }\n",
                               CBM_LANG_CPP, "t", "m.hpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const char *names[] = {"f", "g", "h"};
    for (size_t n = 0; n < sizeof(names) / sizeof(names[0]); n++) {
        ASSERT(has_def(r, "Function", names[n]));
        ASSERT(!has_def(r, "Method", names[n]));
    }
    int attributed = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const char *owner = r->calls.items[i].enclosing_func_qn;
        if (strcmp(r->calls.items[i].callee_name, "helper") != 0 || !owner) {
            continue;
        }
        for (int d = 0; d < r->defs.count; d++) {
            const CBMDefinition *def = &r->defs.items[d];
            attributed += strcmp(def->label, "Function") == 0 && strcmp(def->name, "helper") != 0 &&
                          strcmp(def->qualified_name, owner) == 0;
        }
    }
    ASSERT_EQ(attributed, 3);
    cbm_free_result(r);
    PASS();
}

TEST(cpp_macro_before_a_scoped_return_type_keeps_a_function) {
    static const char *const lines[] = {
        "int width(const char *id) { return id != 0; }", "namespace lib {", "namespace text {",
        "LIB_API_ std::string words(const char *id) { width(id); return id; }", "}", "}", NULL};
    CBMFileResult *r = extract_lines(lines, CBM_LANG_CPP, "m.cc");
    ASSERT_NOT_NULL(r);
    ASSERT(has_def(r, "Function", "words"));
    ASSERT(!has_def(r, "Method", "words"));
    const CBMDefinition *words = find_def_in_module(r, "lib.text.words");
    ASSERT_NOT_NULL(words);
    ASSERT_EQ(count_calls_from(r, "width", words->qualified_name), 1);
    ASSERT_EQ(count_resolved_from(r, words->qualified_name, ".width"), 1);
    cbm_free_result(r);
    r = extract("namespace text {\n"
                "template <typename Char> int sep(int x);\n"
                "}\n"
                "template <typename Char>\n"
                "LIB_FUNC std::string text::sep(int x) { return \"\"; }\n",
                CBM_LANG_CPP, "t", "m.cc");
    ASSERT_NOT_NULL(r);
    ASSERT(has_def(r, "Function", "sep"));
    ASSERT(!has_def(r, "Method", "sep"));
    cbm_free_result(r);
    PASS();
}

TEST(cpp_nested_and_namespaced_out_of_line_methods_belong_to_their_class) {
    CBMFileResult *r = extract("int helper(int x) { return x; }\n"
                               "namespace ns2 { template <class T> struct Box { void put(T x); }; }\n"
                               "struct Outer { struct Inner { void q(); }; };\n"
                               "template <class T> void ns2::Box<T>::put(T x) { helper(1); }\n"
                               "void Outer::Inner::q() { helper(2); }\n"
                               "namespace ns { struct S { void m(); }; void S::m() { helper(3); } }\n",
                               CBM_LANG_CPP, "t", "m.hpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const struct {
        const char *method;
        const char *owner;
    } cases[] = {{"put", "Box"}, {"q", "Inner"}, {"m", "S"}};
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        const char *owner_qn = NULL;
        const char *parent = NULL;
        for (int d = 0; d < r->defs.count; d++) {
            const CBMDefinition *def = &r->defs.items[d];
            if (strcmp(def->label, "Class") == 0 && strcmp(def->name, cases[c].owner) == 0) {
                owner_qn = def->qualified_name;
            }
            if (strcmp(def->label, "Method") == 0 && strcmp(def->name, cases[c].method) == 0) {
                parent = def->parent_class;
            }
        }
        ASSERT_NOT_NULL(owner_qn);
        ASSERT_NOT_NULL(parent);
        ASSERT_STR_EQ(parent, owner_qn);
    }
    int attributed = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const char *owner = r->calls.items[i].enclosing_func_qn;
        if (strcmp(r->calls.items[i].callee_name, "helper") != 0 || !owner) {
            continue;
        }
        for (int d = 0; d < r->defs.count; d++) {
            const CBMDefinition *def = &r->defs.items[d];
            attributed +=
                strcmp(def->label, "Method") == 0 && strcmp(def->qualified_name, owner) == 0;
        }
    }
    ASSERT_EQ(attributed, 3);
    cbm_free_result(r);
    PASS();
}

TEST(cpp_namespace_opened_after_many_sibling_blocks_stays_a_function) {
    char src[CBM_SZ_16K];
    size_t used = 0;
    const int blocks = 300;
    for (int k = 0; k < blocks; k++) {
        used += (size_t)snprintf(src + used, sizeof(src) - used, "namespace n%d {}\n", k);
    }
    snprintf(src + used, sizeof(src) - used, "void n%d::g() {}\n", blocks - 1);
    CBMFileResult *r = extract(src, CBM_LANG_CPP, "t", "m.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT(has_def(r, "Function", "g"));
    ASSERT(!has_def(r, "Method", "g"));
    cbm_free_result(r);
    PASS();
}

/* The definition push is the one place every extractor goes through: a name
 * never spans lines, and the qualified name is cut the same way. */
TEST(defs_push_cuts_multiline_names) {
    CBMArena a;
    cbm_arena_init(&a);
    CBMDefArray defs = {0};

    CBMDefinition macro = {0};
    macro.name = "DECLARE  \r\n  (x)";
    macro.qualified_name = "proj.src.a.DECLARE  \r\n  (x)";
    macro.label = "Function";
    macro.file_path = "src/a.c";
    cbm_defs_push(&defs, &a, macro);
    ASSERT_EQ(defs.count, 1);
    ASSERT_STR_EQ(defs.items[0].name, "DECLARE");
    ASSERT_STR_EQ(defs.items[0].qualified_name, "proj.src.a.DECLARE");

    /* Operators are names: untouched. */
    CBMDefinition op = {0};
    op.name = "operator<=>";
    op.qualified_name = "proj.src.a.S.operator<=>";
    op.label = "Method";
    op.file_path = "src/a.cpp";
    cbm_defs_push(&defs, &a, op);
    ASSERT_EQ(defs.count, 2);
    ASSERT_STR_EQ(defs.items[1].name, "operator<=>");
    ASSERT_STR_EQ(defs.items[1].qualified_name, "proj.src.a.S.operator<=>");

    cbm_arena_destroy(&a);
    PASS();
}

/* --- Rust imports --- */
static const CBMImport *rust_find_import(const CBMFileResult *r, const char *local) {
    for (int i = 0; i < r->imports.count; i++) {
        if (r->imports.items[i].local_name && strcmp(r->imports.items[i].local_name, local) == 0) {
            return &r->imports.items[i];
        }
    }
    return NULL;
}

static int assert_rust_import(const CBMFileResult *r, const char *local,
                              const char *module_path) {
    const CBMImport *imp = rust_find_import(r, local);
    ASSERT_NOT_NULL(imp);
    ASSERT_NOT_NULL(imp->module_path);
    ASSERT_STR_EQ(imp->module_path, module_path);
    return 0;
}

TEST(rust_imports) {
    CBMFileResult *r = extract(
        "use std::collections::HashMap;\n"
        "use std::io::{self, Write};\n"
        "use serde::Serialize;\n"
        "use crate::h::{Handler, Other as O};\n"
        "use a::{b::{C, D}, E};\n"
        "use crate::ops::*;\n"
        "fn main() {}\n",
        CBM_LANG_RUST, "t", "main.rs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_EQ(r->imports.count, 10);
    ASSERT_EQ(assert_rust_import(r, "HashMap", "std::collections::HashMap"), 0);
    ASSERT_EQ(assert_rust_import(r, "io", "std::io"), 0);
    ASSERT_EQ(assert_rust_import(r, "Write", "std::io::Write"), 0);
    ASSERT_EQ(assert_rust_import(r, "Serialize", "serde::Serialize"), 0);
    ASSERT_EQ(assert_rust_import(r, "Handler", "crate::h::Handler"), 0);
    ASSERT_EQ(assert_rust_import(r, "O", "crate::h::Other"), 0);
    ASSERT_EQ(assert_rust_import(r, "C", "a::b::C"), 0);
    ASSERT_EQ(assert_rust_import(r, "D", "a::b::D"), 0);
    ASSERT_EQ(assert_rust_import(r, "E", "a::E"), 0);
    ASSERT_EQ(assert_rust_import(r, "*", "crate::ops::*"), 0);
    cbm_free_result(r);
    PASS();
}

TEST(c_imports) {
    CBMFileResult *r = extract("#include <stdio.h>\n#include <stdlib.h>\n#include "
                               "\"mylib.h\"\n\nint main() { return 0; }\n",
                               CBM_LANG_C, "t", "main.c");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GT(r->imports.count, 0);
    ASSERT(has_import(r, "stdio.h"));
    cbm_free_result(r);
    PASS();
}

/* Every header keeps its includes inside its include guard, and plenty of
 * sources include behind `#ifdef`. Reading only the top level of the file
 * left a guarded header with no imports at all. */
TEST(c_imports_inside_preprocessor_blocks) {
    static const CBMLanguage langs[] = {CBM_LANG_C, CBM_LANG_CPP};
    for (size_t li = 0; li < sizeof(langs) / sizeof(langs[0]); li++) {
        CBMFileResult *r = extract("#ifndef GUARD_H\n"
                                   "#define GUARD_H\n"
                                   "#include \"first.h\"\n"
                                   "#include <second.h>\n"
                                   "#if defined(USE_X)\n"
                                   "#include \"x_only.h\"\n"
                                   "#elif defined(USE_Z)\n"
                                   "#include \"z_only.h\"\n"
                                   "#else\n"
                                   "#include \"y_only.h\"\n"
                                   "#endif\n"
                                   "int guarded(void);\n"
                                   "#endif\n",
                                   langs[li], "t", "guard.h");
        ASSERT_NOT_NULL(r);
        ASSERT(has_import(r, "first.h"));
        ASSERT(has_import(r, "second.h"));
        ASSERT(has_import(r, "x_only.h"));
        ASSERT(has_import(r, "z_only.h"));
        ASSERT(has_import(r, "y_only.h"));
        ASSERT_EQ(r->imports.count, 5);
        cbm_free_result(r);
    }
    /* Top-level includes come out once, as before. */
    CBMFileResult *r = extract("#include \"top.h\"\n"
                               "#ifdef WITH_EXTRA\n"
                               "#include \"extra.h\"\n"
                               "#endif\n"
                               "int f(void) { return 0; }\n",
                               CBM_LANG_C, "t", "top.c");
    ASSERT_NOT_NULL(r);
    ASSERT_EQ(r->imports.count, 2);
    ASSERT(has_import(r, "top.h"));
    ASSERT(has_import(r, "extra.h"));
    cbm_free_result(r);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════
 * Group: per-function complexity metrics (Tier A — local AST metrics)
 *
 * cbm_compute_complexity stamps each Function/Method with cyclomatic,
 * cognitive, loop_count and loop_depth in the same tree-sitter walk that
 * extracts the definition. loop_depth (max nested-loop depth) is the
 * polynomial-degree proxy used as a queryable bottleneck signal.
 * ═══════════════════════════════════════════════════════════════════ */

/* Return the first definition with the given name, or NULL. */
static const CBMDefinition *find_def(CBMFileResult *r, const char *name) {
    for (int i = 0; i < r->defs.count; i++) {
        if (strcmp(r->defs.items[i].name, name) == 0)
            return &r->defs.items[i];
    }
    return NULL;
}

/* The definitions walk kept its pending frames under a ceiling (8M frames,
 * env CBM_WALK_DEFS_MAX) and stopped pushing once it was reached. Children are
 * pushed last-to-first, so a file wider than the ceiling lost its FIRST
 * top-level definitions. The ceiling and its env knob are gone; the knob is set
 * here to a value this file exceeds to prove it no longer decides content. */
enum { WIDE_DEFS = 1000, WIDE_DEFS_OLD_CAP = 256 };

TEST(walk_defs_wide_file_extracts_every_definition) {
    size_t cap = (size_t)WIDE_DEFS * 32 + 64;
    char *src = malloc(cap);
    ASSERT_NOT_NULL(src);
    size_t pos = 0;
    for (int i = 0; i < WIDE_DEFS; i++) {
        pos += (size_t)snprintf(src + pos, cap - pos, "int wd%d(void) { return %d; }\n", i, i);
    }
    char lim[16];
    snprintf(lim, sizeof(lim), "%d", WIDE_DEFS_OLD_CAP);
    cbm_setenv("CBM_WALK_DEFS_MAX", lim, 1);
    CBMFileResult *r = extract(src, CBM_LANG_C, "t", "wide_defs.c");
    cbm_unsetenv("CBM_WALK_DEFS_MAX");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    for (int i = 0; i < WIDE_DEFS; i++) {
        char name[16];
        snprintf(name, sizeof(name), "wd%d", i);
        ASSERT_NOT_NULL(find_def(r, name));
    }
    cbm_free_result(r);
    free(src);
    PASS();
}

/* ── Walker stacks must never cap graph content ──────────────────────
 *
 * The complexity walker used a fixed-size pending stack (4096 nodes) and
 * silently stopped pushing children once full. Children are pushed
 * last-to-first, so a wide body lost its FIRST statements: a function with 5000
 * top-level branches under-reported its cyclomatic count. This builds a body
 * wider than the old cap and asserts the exact metrics. */
enum { WIDE_STMTS = 5000 };

/* C function `wide` whose body holds `n` top-level statements alternating
 * `if (x) g();` and `while (x) g();`. Caller frees. */
static char *build_wide_branch_fn(int n) {
    size_t cap = (size_t)n * 24 + 64;
    char *src = malloc(cap);
    if (!src)
        return NULL;
    size_t pos = (size_t)snprintf(src, cap, "void g(void);\nvoid wide(int x) {\n");
    for (int i = 0; i < n; i++) {
        pos += (size_t)snprintf(src + pos, cap - pos, "%s",
                                (i % 2 == 0) ? "if (x) g();\n" : "while (x) g();\n");
    }
    snprintf(src + pos, cap - pos, "}\n");
    return src;
}

TEST(complexity_wide_body_exceeds_old_stack_cap) {
    char *src = build_wide_branch_fn(WIDE_STMTS);
    ASSERT_NOT_NULL(src);
    CBMFileResult *r = extract(src, CBM_LANG_C, "t", "wide.c");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMDefinition *d = find_def(r, "wide");
    ASSERT_NOT_NULL(d);
    /* every if/while is one branching node at nesting depth 0 */
    ASSERT_EQ(d->complexity, WIDE_STMTS);
    ASSERT_EQ(d->cognitive, WIDE_STMTS);
    ASSERT_EQ(d->loop_count, WIDE_STMTS / 2);
    ASSERT_EQ(d->loop_depth, 1);
    cbm_free_result(r);
    free(src);
    PASS();
}

/* #668: walk_defs used a fixed stack of 4096 frames that overflowed small thread
 * stacks and SILENTLY DROPPED every top-level definition past 4096; a large file
 * was indexed as a File node with zero children (#213). A file with more
 * top-level defs must extract ALL of them. */
TEST(walk_defs_no_truncation_over_4096_issue668) {
    enum { N = 5000, LINE = 48 };
    static const struct {
        const char *line; /* one definition of f<i> */
        CBMLanguage lang;
        const char *path;
        const char *label;
    } cases[] = {
        {"int f%d(void) { return 0; }\n", CBM_LANG_C, "big.c", "Function"},
        {"int f%d() { return 0; }\n", CBM_LANG_CPP, "big.cpp", "Function"},
        {"class f%d { int x; }\n", CBM_LANG_CSHARP, "Big.cs", "Class"},
        {"fn f%d() -> i32 { 0 }\n", CBM_LANG_RUST, "big.rs", "Function"},
    };
    char *src = malloc((size_t)N * LINE + 1);
    ASSERT_NOT_NULL(src);
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        size_t off = 0;
        for (int i = 0; i < N; i++) {
            off += (size_t)snprintf(src + off, LINE, cases[c].line, i);
        }
        CBMFileResult *r = extract(src, cases[c].lang, "t", cases[c].path);
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->has_error);
        ASSERT_EQ(count_defs_with_label(r, cases[c].label), N);
        cbm_free_result(r);
    }
    free(src);
    PASS();
}

TEST(complexity_nested_loops_and_branches) {
    CBMFileResult *r = extract("void deepLoops() {\n"
                               "    for (int i = 0; i < 10; i++) {\n"
                               "        for (int j = 0; j < 10; j++) {\n"
                               "            while (more()) {\n"
                               "                doWork();\n"
                               "            }\n"
                               "        }\n"
                               "    }\n"
                               "}\n"
                               "void single() {\n"
                               "    for (int i = 0; i < 10; i++) {\n"
                               "        if (i > 5) {\n"
                               "            doWork();\n"
                               "        }\n"
                               "    }\n"
                               "}\n"
                               "void flat() {\n"
                               "    doWork();\n"
                               "    doMore();\n"
                               "}\n",
                               CBM_LANG_CPP, "t", "loops.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMDefinition *deep = find_def(r, "deepLoops");
    ASSERT_NOT_NULL(deep);
    ASSERT_EQ(deep->loop_depth, 3); /* three nested loops */
    ASSERT_EQ(deep->loop_count, 3);
    const CBMDefinition *single = find_def(r, "single");
    ASSERT_NOT_NULL(single);
    ASSERT_EQ(single->loop_depth, 1);
    ASSERT_EQ(single->loop_count, 1);
    /* The loop and the nested `if`; nesting weighs on the cognitive score. */
    ASSERT_EQ(single->complexity, 2);
    ASSERT_EQ(single->cognitive, 3);
    const CBMDefinition *flat = find_def(r, "flat");
    ASSERT_NOT_NULL(flat);
    ASSERT_EQ(flat->loop_depth, 0);
    ASSERT_EQ(flat->loop_count, 0);
    cbm_free_result(r);
    PASS();
}

/* Linear scans and allocations inside a loop: the hidden O(n^2) signals. */
TEST(complexity_linear_scan_and_alloc_in_loop) {
    CBMFileResult *r = extract("bool scanInLoop(List xs, int t) {\n"
                               "    for (int i = 0; i < 10; i++) {\n"
                               "        if (xs.find(t)) return true;\n"
                               "        xs.push_back(i);\n"
                               "    }\n"
                               "    return xs.find(0);\n"
                               "}\n",
                               CBM_LANG_CPP, "t", "scan.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMDefinition *d = find_def(r, "scanInLoop");
    ASSERT_NOT_NULL(d);
    ASSERT_EQ(d->linear_scan_in_loop, 1); /* the find() after the loop does not count */
    ASSERT_EQ(d->alloc_in_loop, 1);
    cbm_free_result(r);
    PASS();
}

TEST(complexity_recursion_in_loop_and_guarded) {
    CBMFileResult *r = extract("void recurInLoop(int n) {\n"
                               "    for (int i = 0; i < n; i++) {\n"
                               "        recurInLoop(n - 1);\n"
                               "    }\n"
                               "}\n"
                               "int guarded(int n) {\n"
                               "    if (n > 0) {\n"
                               "        return guarded(n - 1);\n"
                               "    }\n"
                               "    return 0;\n"
                               "}\n",
                               CBM_LANG_CPP, "t", "recur.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMDefinition *d = find_def(r, "recurInLoop");
    ASSERT_NOT_NULL(d);
    ASSERT_TRUE(d->is_recursive);
    ASSERT_TRUE(d->recursion_in_loop);
    ASSERT_TRUE(d->unguarded_recursion); /* no self-call inside a conditional */
    d = find_def(r, "guarded");
    ASSERT_NOT_NULL(d);
    ASSERT_TRUE(d->is_recursive);
    ASSERT_FALSE(d->recursion_in_loop);
    ASSERT_FALSE(d->unguarded_recursion); /* self-call is guarded by `if (n > 0)` */
    cbm_free_result(r);
    PASS();
}

/* #599, #876: only a call on the same object is self-recursion. The receiver of
 * a same-named call may be the base class, an unrelated object, a field of this
 * object (the whole chain counts, not its first segment), a call result or a
 * local. */
TEST(complexity_receiver_decides_recursion_issue599) {
    static const struct {
        const char *src;
        CBMLanguage lang;
        const char *path;
        const char *name;
        bool recursive;
    } cases[] = {
        {"class B : A { void Step(int n) { if (n > 0) { this.Step(n - 1); } } }", CBM_LANG_CSHARP,
         "this.cs", "Step", true},
        {"class B : A { void Save() { base.Save(); } }", CBM_LANG_CSHARP, "base.cs", "Save",
         false},
        {"class B { void Recur(int n) { this.obj.Recur(n); } }", CBM_LANG_CSHARP, "chain.cs",
         "Recur", false},
        {"class B { int Get(int u) { return http.Get(u); } }", CBM_LANG_CSHARP, "other.cs", "Get",
         false},
        {"class B { int Fetch(int u) { return Store().Fetch(u); } }", CBM_LANG_CSHARP, "result.cs",
         "Fetch", false},
        {"class B { void Execute(C conn, P paths) { foreach (var p in paths) { "
         "var cur = conn.Cursor(); cur.Execute(p); } } }",
         CBM_LANG_CSHARP, "local.cs", "Execute", false},
        {"struct D : C { void step(int n) { C::step(n); } };", CBM_LANG_CPP, "base.cpp", "step",
         false},
        {"int get(int url) { return http.get(url); }", CBM_LANG_CPP, "other.cpp", "get", false},
        {"void Store::save(int n) { backup->save(n); }", CBM_LANG_CPP, "field.cpp", "save", false},
        {"impl S { fn recur(&self, n: i32) { if n > 0 { self.recur(n - 1); } } }", CBM_LANG_RUST,
         "self.rs", "recur", true},
        {"impl S { fn chain(&self, n: i32) { self.obj.chain(n); } }", CBM_LANG_RUST, "chain.rs",
         "chain", false},
        {"impl S { fn check(&self) -> i32 { make().check() } }", CBM_LANG_RUST, "result.rs",
         "check", false},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CBMFileResult *r = extract(cases[i].src, cases[i].lang, "t", cases[i].path);
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->has_error);
        const CBMDefinition *d = find_def(r, cases[i].name);
        ASSERT_NOT_NULL(d);
        if (d->is_recursive != cases[i].recursive) {
            printf("    %s: is_recursive=%d\n", cases[i].path, d->is_recursive);
        }
        ASSERT_EQ(d->is_recursive, cases[i].recursive);
        ASSERT_FALSE(d->unguarded_recursion);
        ASSERT_FALSE(d->recursion_in_loop);
        cbm_free_result(r);
    }
    PASS();
}

/* Deep chained member access + parameter count structure smells. */
TEST(complexity_access_depth_and_params) {
    CBMFileResult *r = extract("int deepAccess(Foo x, int a, int b, int c) {\n"
                               "    return x.alpha.beta.gamma.delta;\n"
                               "}\n",
                               CBM_LANG_CPP, "t", "access.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMDefinition *d = find_def(r, "deepAccess");
    ASSERT_NOT_NULL(d);
    ASSERT_EQ(d->max_access_depth, 4);
    ASSERT_EQ(d->param_count, 4);
    cbm_free_result(r);
    PASS();
}

/* Count calls whose callee_name is exactly `name` (has_call is substring). */
static int count_calls_exact(CBMFileResult *r, const char *name) {
    int n = 0;
    for (int i = 0; i < r->calls.count; i++) {
        if (r->calls.items[i].callee_name && strcmp(r->calls.items[i].callee_name, name) == 0)
            n++;
    }
    return n;
}

/* The def QN of `name` and the enclosing-function QN of the call `callee` inside
 * it, from one extraction result. */
static void rust_def_and_scope(const CBMFileResult *r, const char *name, const char *callee,
                               const char **def_qn, const char **scope_qn) {
    *def_qn = NULL;
    *scope_qn = NULL;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->name && d->qualified_name && strcmp(d->name, name) == 0) {
            *def_qn = d->qualified_name;
        }
    }
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *c = &r->calls.items[i];
        if (c->callee_name && strcmp(c->callee_name, callee) == 0 && c->enclosing_func_qn &&
            strstr(c->enclosing_func_qn, name)) {
            *scope_qn = c->enclosing_func_qn;
        }
    }
}

/* F-R4: a method of a generic impl (`impl<T> Gen<T>`, `impl<'a> Life<'a>`) got a
 * call scope that kept the generic arguments ("...Gen<T>.in_generic") while the
 * def side strips them ("...Gen.in_generic"), so no node carried the scope and
 * every call in the body fell back to the File node (base census: 84,331 Rust
 * CALLS sourced from a File although inside a function, 96% of all File-sourced
 * Rust CALLS). The def QN and the call scope must agree. */
TEST(extract_rust_generic_impl_call_scope_matches_def) {
    CBMFileResult *r = extract("pub struct Plain;\n"
                               "impl Plain {\n"
                               "    pub fn in_plain(&self) -> u32 { helper() }\n"
                               "}\n"
                               "pub struct Gen<T> { v: T }\n"
                               "impl<T> Gen<T> {\n"
                               "    pub fn in_generic(&self) -> u32 { helper() }\n"
                               "}\n"
                               "pub struct Life<'a> { s: &'a str }\n"
                               "impl<'a> Life<'a> {\n"
                               "    pub fn in_lifetime(&self) -> u32 { helper() }\n"
                               "}\n"
                               "pub fn helper() -> u32 { 1 }\n",
                               CBM_LANG_RUST, "t", "src/lib.rs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    static const char *const methods[] = {"in_plain", "in_generic", "in_lifetime", NULL};
    for (int m = 0; methods[m]; m++) {
        const char *def_qn = NULL;
        const char *scope_qn = NULL;
        rust_def_and_scope(r, methods[m], "helper", &def_qn, &scope_qn);
        ASSERT_NOT_NULL(def_qn);
        ASSERT_NOT_NULL(scope_qn);
        ASSERT_STR_EQ(scope_qn, def_qn);
    }
    cbm_free_result(r);
    PASS();
}

/* Rust generic_function nodes wrap the ordinary callee in a `function` field.
 * Every explicit generic-argument shape must retain the same callee spelling
 * as a plain call for both qualified and bare functions. */
TEST(extract_rust_generic_call_callee_matches_plain_call) {
    CBMFileResult *r = extract("struct Item;\n"
                               "mod path { fn f<'a: 'a, T, const N: usize>(_x: &'a [T; N]) -> usize { N } }\n"
                               "fn f<'a: 'a, T, const N: usize>(_x: &'a [T; N]) -> usize { N }\n"
                               "fn caller<'a, const V: usize>(items: &'a [Item; V], pair: &'a [Item; 2]) {\n"
                               "    path::f(items);\n"
                               "    path::f::<Item, 2>(pair);\n"
                               "    path::f::<'a, Item, 2>(pair);\n"
                               "    path::f::<Item, V>(items);\n"
                               "    path::f::<'a, Item, V>(items);\n"
                               "    f(items);\n"
                               "    f::<Item, 2>(pair);\n"
                               "    f::<'a, Item, 2>(pair);\n"
                               "    f::<Item, V>(items);\n"
                               "    f::<'a, Item, V>(items);\n"
                               "}\n",
                               CBM_LANG_RUST, "t", "src/lib.rs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_EQ(count_calls_exact(r, "path::f"), 5);
    ASSERT_EQ(count_calls_exact(r, "f"), 5);
    cbm_free_result(r);
    PASS();
}

/* A multiline generic member chain has two call sites per caller: the inner
 * `get::<ClassicSysEnter>()` and the outer `or_count(...)`. Count each callee
 * shape per caller so extraction loss and duplicate records cannot cancel out.
 * Callee text deliberately keeps the source whitespace; only the member tail
 * is part of this extraction contract. */
TEST(extract_rust_multiline_generic_member_chain_every_site) {
    CBMFileResult *r = extract("struct ClassicSysEnter;\n"
                               "struct Cells;\n"
                               "impl Cells {\n"
                               "    fn get<T>(&self) -> Self { Cells }\n"
                               "    fn or_count<S>(&self, _sink: S) -> Option<()> { None }\n"
                               "}\n"
                               "fn first(cells: Cells) {\n"
                               "    cells\n"
                               "        .get::<ClassicSysEnter>()\n"
                               "        .or_count(|| ());\n"
                               "}\n"
                               "fn second(cells: Cells) {\n"
                               "    cells\n"
                               "        .get::<ClassicSysEnter>()\n"
                               "        .or_count(|| ());\n"
                               "}\n",
                               CBM_LANG_RUST, "t", "src/cells.rs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    int first_calls = 0;
    int second_calls = 0;
    int first_gets = 0;
    int second_gets = 0;
    int first_or_counts = 0;
    int second_or_counts = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *c = &r->calls.items[i];
        if (!c->enclosing_func_qn) {
            continue;
        }
        if (strstr(c->enclosing_func_qn, ".first") != NULL) {
            first_calls++;
            if (c->callee_name && strstr(c->callee_name, ".get") != NULL &&
                strstr(c->callee_name, "or_count") == NULL) {
                first_gets++;
            }
            if (c->callee_name && strstr(c->callee_name, "or_count") != NULL) {
                first_or_counts++;
            }
        } else if (strstr(c->enclosing_func_qn, ".second") != NULL) {
            second_calls++;
            if (c->callee_name && strstr(c->callee_name, ".get") != NULL &&
                strstr(c->callee_name, "or_count") == NULL) {
                second_gets++;
            }
            if (c->callee_name && strstr(c->callee_name, "or_count") != NULL) {
                second_or_counts++;
            }
        }
    }
    ASSERT_EQ(first_calls, 2);
    ASSERT_EQ(second_calls, 2);
    ASSERT_EQ(first_gets, 1);
    ASSERT_EQ(second_gets, 1);
    ASSERT_EQ(first_or_counts, 1);
    ASSERT_EQ(second_or_counts, 1);
    cbm_free_result(r);
    PASS();
}

/* #961: a C function whose body braces are split across #ifdef/#else
 * branches (one open brace per branch, a single shared close) parses with
 * an ERROR region on the raw source — both branches are present at once —
 * and the defs walk silently dropped the function while its callers stayed
 * (cbm_path_within_root, handle_process_kill). The preprocessed second
 * pass (simplecpp picks one branch, same-file token lines stay aligned)
 * must recover the definition with its original line. */
TEST(extract_c_ifdef_split_brace_fn_recovered_issue961) {
    CBMFileResult *r = extract("static int a(void) { return 1; }\n"
                               "static int b(void) { return 2; }\n"
                               "int split_brace_fn(int x) {\n"
                               "#ifdef _WIN32\n"
                               "    if (a() && b()) {\n"
                               "#else\n"
                               "    if (a() || b()) {\n"
                               "#endif\n"
                               "        x += 1;\n"
                               "    }\n"
                               "    return x;\n"
                               "}\n"
                               "int after_fn(int x) { return x; }\n",
                               CBM_LANG_C, "t", "split.c");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *d = find_def(r, "split_brace_fn");
    if (!d) {
        fprintf(stderr, "  [961] FAIL split_brace_fn dropped (defs walk lost the "
                        "#ifdef-split function)\n");
    }
    ASSERT_NOT_NULL(d);
    ASSERT_EQ((int)d->start_line, 3);
    /* Error recovery must stay localized: neighbours extract either way. */
    ASSERT_NOT_NULL(find_def(r, "a"));
    ASSERT_NOT_NULL(find_def(r, "after_fn"));
    cbm_free_result(r);
    PASS();
}

static const char *CPP_PREPROC_SIGNATURE_GAP_SRC =
    "struct Rect {};\n"
    "struct IBinder {};\n"
    "struct IRegionSamplingListener {};\n"
    "typedef int status_t;\n"
    "\n"
    "class SurfaceFlinger {\n"
    "public:\n"
    "    status_t addRegionSamplingListener(const Rect&, const IBinder&,\n"
    "                                       const IRegionSamplingListener&, bool);\n"
    "    status_t addRegionSamplingListener(const Rect&, const IBinder&,\n"
    "                                       const IRegionSamplingListener&);\n"
    "    void commit();\n"
    "    void composite();\n"
    "};\n"
    "\n"
    "#ifdef FLYME_GRAPHICS_EXTEND_LUMARGB\n"
    "status_t SurfaceFlinger::addRegionSamplingListener(const Rect& samplingArea,\n"
    "                                                   const IBinder& stopLayerHandle,\n"
    "                                                   const IRegionSamplingListener& listener,\n"
    "                                                   const bool rgbSample) {\n"
    "#else\n"
    "status_t SurfaceFlinger::addRegionSamplingListener(const Rect& samplingArea,\n"
    "                                                   const IBinder& stopLayerHandle,\n"
    "                                                   const IRegionSamplingListener& listener) "
    "{\n"
    "#endif\n"
    "    return 0;\n"
    "}\n"
    "\n"
    "void SurfaceFlinger::commit() {}\n"
    "\n"
    "void SurfaceFlinger::composite() {}\n";

/* #946 fixture from the original report: both preprocessor choices must keep
 * raw definitions primary while recovering later methods at original lines. */
TEST(extract_cpp_preproc_signature_gap_issue946) {
    const char *defines[] = {"FLYME_GRAPHICS_EXTEND_LUMARGB", NULL};
    for (int enabled = 0; enabled < 2; enabled++) {
        CBMFileResult *r = cbm_extract_file(
            CPP_PREPROC_SIGNATURE_GAP_SRC, (int)strlen(CPP_PREPROC_SIGNATURE_GAP_SRC), CBM_LANG_CPP,
            "t", "SurfaceFlinger.cpp", 0, enabled ? defines : NULL, NULL);
        ASSERT_NOT_NULL(r);
        const CBMDefinition *add = find_def(r, "addRegionSamplingListener");
        const CBMDefinition *commit = find_def(r, "commit");
        const CBMDefinition *composite = find_def(r, "composite");
        ASSERT_NOT_NULL(add);
        ASSERT_NOT_NULL(commit);
        ASSERT_NOT_NULL(composite);
        ASSERT_EQ(add->start_line, 22u);
        ASSERT_EQ(add->end_line, 27u);
        ASSERT_EQ(commit->start_line, 29u);
        ASSERT_EQ(commit->end_line, 29u);
        ASSERT_EQ(composite->start_line, 31u);
        ASSERT_EQ(composite->end_line, 31u);
        cbm_free_result(r);
    }
    PASS();
}

/* Macro expansion can produce callable-looking AST nodes, but no callable
 * definition exists in the original span; recovery must fail closed. */
TEST(extract_cpp_preproc_macro_generated_callable_skipped_issue949) {
    const char *src = "#define MAKE_FN(name) int name() { return 1; }\n"
                      "#ifdef ENABLE_GENERATED\n"
                      "MAKE_FN(generated)\n"
                      "#endif\n"
                      "int visible() { return 0; }\n";
    const char *defines[] = {"ENABLE_GENERATED", NULL};
    CBMFileResult *r =
        cbm_extract_file(src, (int)strlen(src), CBM_LANG_CPP, "t", "macro.cpp", 0, defines, NULL);
    ASSERT_NOT_NULL(r);
    ASSERT_NULL(find_def(r, "generated"));
    ASSERT_NOT_NULL(find_def(r, "visible"));
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_GTE(r->error_region_count, 1);
    ASSERT_NOT_NULL(r->error_ranges);
    cbm_free_result(r);
    PASS();
}

/* #949 follow-up: an included header shifts physical lines in simplecpp's
 * expanded output. The #1050 name-on-same-line guard skipped this recoverable
 * definition; explicit source ownership mapping must restore its original
 * coordinates while keeping header definitions out of the main file. */
TEST(extract_c_ifdef_split_brace_after_include_remapped_issue949) {
    char tmpdir[512];
    snprintf(tmpdir, sizeof(tmpdir), "%s/cbm_line_map_XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(tmpdir));

    char header_path[512];
    snprintf(header_path, sizeof(header_path), "%s/padding.h", tmpdir);
    FILE *header = cbm_fopen(header_path, "wb");
    ASSERT_NOT_NULL(header);
    for (int i = 0; i < 40; i++) {
        ASSERT_GTE(fprintf(header, "static int header_pad_%d(void) { return %d; }\n", i, i), 0);
    }
    ASSERT_EQ(fclose(header), 0);

    const char *includes[] = {tmpdir, NULL};
    const char *src = "#include \"padding.h\"\n"
                      "static int before(void) { return 1; }\n"
                      "int shifted_split(int x) {\n"
                      "#ifdef _WIN32\n"
                      "    if (before()) {\n"
                      "#else\n"
                      "    if (x > 0) {\n"
                      "#endif\n"
                      "        x += 1;\n"
                      "    }\n"
                      "    return x;\n"
                      "}\n"
                      "int after(void) { return 2; }\n";
    CBMFileResult *r =
        cbm_extract_file(src, (int)strlen(src), CBM_LANG_C, "t", "shifted.c", 0, NULL, includes);
    cbm_unlink(header_path);
    cbm_rmdir(tmpdir);

    ASSERT_NOT_NULL(r);
    const CBMDefinition *d = find_def(r, "shifted_split");
    ASSERT_NOT_NULL(d);
    ASSERT_EQ(d->start_line, 3u);
    ASSERT_EQ(d->end_line, 12u);
    ASSERT_NULL(find_def(r, "header_pad_0"));
    ASSERT_NOT_NULL(find_def(r, "after"));
    ASSERT_FALSE(r->parse_incomplete);
    ASSERT_EQ(r->error_region_count, 0);
    ASSERT_NULL(r->error_ranges);
    cbm_free_result(r);
    PASS();
}

/* #961 inverse guard: a clean C file must not gain duplicate or phantom
 * defs from the recovery path (it only engages on raw-parse ERROR regions). */
TEST(extract_c_clean_file_no_recovery_duplicates_issue961) {
    CBMFileResult *r = extract("#ifdef _WIN32\n"
                               "static int w(void) { return 1; }\n"
                               "#else\n"
                               "static int u(void) { return 2; }\n"
                               "#endif\n"
                               "int use(int x) { return x; }\n",
                               CBM_LANG_C, "t", "clean.c");
    ASSERT_NOT_NULL(r);
    int use_count = 0;
    for (int i = 0; i < r->defs.count; i++) {
        if (r->defs.items[i].name && strcmp(r->defs.items[i].name, "use") == 0)
            use_count++;
    }
    ASSERT_EQ(use_count, 1);
    cbm_free_result(r);
    PASS();
}

/* True when `qn` carries the token-joined spelling of the `box<int, 2>`
 * template-id that the preprocessed buffer used to produce. */
static bool qn_has_token_spaced_box(const char *qn) {
    return qn && (strstr(qn, "box <") || strstr(qn, "< int") || strstr(qn, "int ,"));
}

/* dotnet/runtime vxsort shape (src/coreclr/gc/vxsort/smallsort/
 * bitonic_sort.*.generated.h): methods of an explicit specialization
 * `template<> struct bitonic<int64_t, AVX2>` carry an attribute macro defined in
 * another header (INLINE / NOINLINE), so the raw parse has ERROR regions on the
 * method lines and the #961 rescue re-extracts them from the preprocessed
 * buffer. That buffer used to join every token with one space, spelling the
 * scope `box < int , 2 >` where the raw pass spells `box<int, 2>`; the QN dedup
 * (strcmp) missed, so every method got a second node and the CALLS split across
 * both. One definition, one spelling, on every path. */
TEST(extract_cpp_template_specialization_preprocessed_qn_single_spelling) {
    CBMFileResult *r = extract("#ifndef BOX_H\n"
                               "#define BOX_H\n"
                               "namespace ns {\n"
                               "template <typename T, int M> struct box {\n"
                               "    static void sort(T *p);\n"
                               "};\n"
                               "template<> struct box<int, 2> {\n"
                               "    static INLINE void first(int *p) { p[0] = 0; }\n"
                               "    static INLINE void second(int *p) { first(p); }\n"
                               "};\n"
                               "}\n"
                               "#endif\n",
                               CBM_LANG_CPP, "t", "box.h");
    ASSERT_NOT_NULL(r);
    int first_count = 0;
    int second_count = 0;
    const char *first_qn = NULL;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (qn_has_token_spaced_box(d->qualified_name)) {
            fprintf(stderr, "  [tmplqn] FAIL token-spaced def QN: %s\n", d->qualified_name);
        }
        ASSERT_FALSE(qn_has_token_spaced_box(d->qualified_name));
        if (d->name && strcmp(d->name, "first") == 0) {
            first_count++;
            first_qn = d->qualified_name;
        }
        if (d->name && strcmp(d->name, "second") == 0) {
            second_count++;
        }
    }
    ASSERT_EQ(first_count, 1);
    ASSERT_EQ(second_count, 1);
    ASSERT_NOT_NULL(first_qn);
    ASSERT_NOT_NULL(strstr(first_qn, "ns.box<int, 2>.first"));
    /* Call scopes and LSP-resolved endpoints name the same single spelling, so
     * no CALLS edge lands on (or starts from) a phantom second node. */
    for (int i = 0; i < r->calls.count; i++) {
        ASSERT_FALSE(qn_has_token_spaced_box(r->calls.items[i].enclosing_func_qn));
    }
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *rc = &r->resolved_calls.items[i];
        ASSERT_FALSE(qn_has_token_spaced_box(rc->caller_qn));
        ASSERT_FALSE(qn_has_token_spaced_box(rc->callee_qn));
    }
    cbm_free_result(r);
    PASS();
}

/* Defs of `r` with this label, name and start line; `*qn` gets the last one's QN. */
static int count_defs_at(const CBMFileResult *r, const char *label, const char *name, uint32_t line,
                         const char **qn) {
    int n = 0;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->label && d->name && strcmp(d->label, label) == 0 && strcmp(d->name, name) == 0 &&
            d->start_line == line) {
            *qn = d->qualified_name;
            n++;
        }
    }
    return n;
}

/* A macro-generated struct body (the kernel's lib/tests/randstruct_kunit.c:
 * `struct s { DO_MANY_MEMBERS(m) };`, `struct t { mixed_members };`) opens a
 * raw ERROR region in which every later struct nests inside the broken one,
 * while the preprocessed parse gets them flat. The #961 rescue adopted the
 * flat copies next to the mis-nested raw ones: one definition, two QNs. The
 * flat copy replaces the raw one, and what sat under the raw QN (Fields, a
 * real nested struct, resolved member references) moves to the flat QN. The
 * body's `__aligned(16)` is unknown without the kernel headers, as in the
 * real file: a local error in the expanded parse that must not block it. */
TEST(extract_c_misnested_raw_struct_replaced_by_flat_copy) {
    CBMFileResult *r = extract("#define DO_MEMBERS(macro) macro(a) macro(b)\n"
                               "#define long_member(x) unsigned long x;\n"
                               "struct plain {\n"
                               "\tDO_MEMBERS(long_member)\n"
                               "};\n"
                               "\n"
                               "#define mixed_members \\\n"
                               "\tint a __aligned(16); \\\n"
                               "\tunion {       \\\n"
                               "\t\tchar c;   \\\n"
                               "\t\tlong g;   \\\n"
                               "\t};\n"
                               "\n"
                               "struct mixed_untouched {\n"
                               "\tmixed_members\n"
                               "};\n"
                               "\n"
                               "struct mixed_shuffled {\n"
                               "\tmixed_members\n"
                               "} __randomize_layout;\n"
                               "\n"
                               "struct contains_untouched {\n"
                               "\tint before;\n"
                               "\tstruct nested_real {\n"
                               "\t\tint deep;\n"
                               "\t} real;\n"
                               "\tstruct mixed_shuffled inner;\n"
                               "\tint after;\n"
                               "};\n"
                               "\n"
                               "static int helper(int x)\n"
                               "{\n"
                               "\treturn x + 1;\n"
                               "}\n"
                               "\n"
                               "static int check_layout(struct contains_untouched *c)\n"
                               "{\n"
                               "\treturn helper(c->before) + c->real.deep;\n"
                               "}\n",
                               CBM_LANG_C, "t", "mixed.c");
    ASSERT_NOT_NULL(r);
    static const struct {
        const char *label;
        const char *name;
        uint32_t line;
        const char *qn;
    } want[] = {
        {"Class", "mixed_shuffled", 18, "t.mixed.mixed_shuffled"},
        {"Class", "contains_untouched", 22, "t.mixed.contains_untouched"},
        {"Field", "before", 23, "t.mixed.contains_untouched.before"},
        {"Field", "after", 28, "t.mixed.contains_untouched.after"},
        /* A real nested struct keeps its real nesting. */
        {"Class", "nested_real", 24, "t.mixed.contains_untouched.nested_real"},
        {"Field", "deep", 25, "t.mixed.contains_untouched.nested_real.deep"},
        {"Function", "check_layout", 36, "t.mixed.check_layout"},
    };
    for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
        const char *qn = NULL;
        int n = count_defs_at(r, want[i].label, want[i].name, want[i].line, &qn);
        if (n != 1 || !qn || strcmp(qn, want[i].qn) != 0) {
            fprintf(stderr, "  [misnested] %s %s L%u: %d def(s), last QN %s (want one, %s)\n",
                    want[i].label, want[i].name, want[i].line, n, qn ? qn : "(none)", want[i].qn);
        }
        ASSERT_EQ(n, 1);
        ASSERT_STR_EQ(qn, want[i].qn);
    }
    /* Nothing is left on the mis-nested chain: no def, no call scope, no
     * resolved caller or member target. */
    static const char *const chain = "mixed_untouched.mixed_shuffled";
    for (int i = 0; i < r->defs.count; i++) {
        ASSERT_NULL(strstr(r->defs.items[i].qualified_name, chain));
    }
    int helper_calls = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *c = &r->calls.items[i];
        ASSERT_TRUE(!c->enclosing_func_qn || !strstr(c->enclosing_func_qn, chain));
        if (c->callee_name && strcmp(c->callee_name, "helper") == 0) {
            ASSERT_STR_EQ(c->enclosing_func_qn, "t.mixed.check_layout");
            helper_calls++;
        }
    }
    ASSERT_TRUE(helper_calls >= 1);
    int before_refs = 0;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *c = &r->resolved_calls.items[i];
        ASSERT_TRUE(!c->caller_qn || !strstr(c->caller_qn, chain));
        ASSERT_TRUE(!c->callee_qn || !strstr(c->callee_qn, chain));
        if (c->callee_qn && strcmp(c->callee_qn, "t.mixed.contains_untouched.before") == 0) {
            before_refs++;
        }
    }
    ASSERT_TRUE(before_refs >= 1);
    cbm_free_result(r);
    PASS();
}

/* The #961 rescue recovers defs the raw pass LOST. When the expanded tree scopes
 * a def differently from the raw one, its QN differs although the raw pass
 * already extracted the very same definition (same label, name, line). Here a
 * namespace-opening macro defined in the file is an identifier to the raw parse
 * and `namespace inner {` to the expanded one; rapidjson reader.h hits the same
 * divergence on the `NumberStream<...>` specializations nested in GenericReader.
 * Adopting the expanded copy mints a second node for one definition: the raw
 * copy wins. */
TEST(extract_cpp_preprocessed_rescue_skips_raw_def_on_same_line) {
    CBMFileResult *r = extract("#define OPEN_NS namespace inner {\n"
                               "#define CLOSE_NS }\n"
                               "OPEN_NS\n"
                               "template <typename T, int M> struct box {};\n"
                               "template<> struct box<int, 2> {\n"
                               "    static INLINE void first(int *p) { p[0] = 0; }\n"
                               "};\n"
                               "CLOSE_NS\n",
                               CBM_LANG_CPP, "t", "ns.h");
    ASSERT_NOT_NULL(r);
    int first_count = 0;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->name && strcmp(d->name, "first") == 0) {
            fprintf(stderr, "  [rescue-site] def first: %s line %u\n", d->qualified_name,
                    d->start_line);
            first_count++;
        }
    }
    ASSERT_EQ(first_count, 1);
    cbm_free_result(r);
    PASS();
}

/* The raw copy wins a same-site disagreement only while its QN is its own:
 * coreclr inc/holder.h's nested `class AddressInitHolder` loses its
 * `BaseWrapper` scope on the raw parse, and the raw parse also reads the
 * FORCEINLINE constructor as a file-scope Function of the same QN. Keeping the
 * raw Class there left no Class node at all (one node per QN); the correctly
 * scoped expanded copy must survive. */
TEST(extract_cpp_rescue_keeps_expanded_class_when_raw_qn_is_taken) {
    /* Minimized from holder.h (delta debugging against the rule with and
     * without this check). */
    CBMFileResult *r =
        extract("class BaseWrapper : public BaseHolder<TYPE, BASE, DEFAULTVALUE, IS_NULL>\n"
                "{\n"
                "    class AddressInitHolder\n"
                "    {\n"
                "        FORCEINLINE AddressInitHolder(BaseWrapper<TYPE,BASE,DEFAULTVALUE,IS_NULL> "
                "&holder)\n"
                "        {\n"
                "            unknown = static_cast<IUnknown*>(m_holder.m_value);\n"
                "        }\n"
                "#if defined(FEATURE_COMINTEROP) && !defined(STRIKE)\n"
                "        FORCEINLINE operator IInspectable **()\n"
                "#endif // FEATURE_COMINTEROP\n"
                "    {\n"
                "    }\n"
                "    }\n",
                CBM_LANG_CPP, "t", "holder.h");
    ASSERT_NOT_NULL(r);
    bool scoped_class = false;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->name && strcmp(d->name, "AddressInitHolder") == 0) {
            fprintf(stderr, "  [rescue-taken] %s %s line %u\n", d->label ? d->label : "-",
                    d->qualified_name, d->start_line);
            if (d->label && strcmp(d->label, "Class") == 0 && d->qualified_name &&
                strstr(d->qualified_name, "BaseWrapper.AddressInitHolder") != NULL &&
                strstr(d->qualified_name, "AddressInitHolder.AddressInitHolder") == NULL) {
                scoped_class = true;
            }
        }
    }
    ASSERT_TRUE(scoped_class);
    cbm_free_result(r);
    PASS();
}

/* #1989: build-system export macros (UE "<MOD>_API", CMake generate_export_header
 * "<lib>_EXPORT") are empty on the real compile line but opaque to tree-sitter,
 * so `class MOD_API Foo` misparses. The preprocessed second pass predefines the
 * conventional export-macro-shaped identifiers found in the file as empty, and
 * the recovery loop adopts the corrected type defs (superseding the raw
 * misparse artifacts). */
TEST(extract_cpp_export_macro_class_recovery_issue1989) {
    CBMFileResult *r = extract("#pragma once\n"
                               "UCLASS()\n"
                               "class DUMMY_API UFoo : public UObject\n"
                               "{\n"
                               "    GENERATED_BODY()\n"
                               "public:\n"
                               "    int32 X = 0;\n"
                               "};\n",
                               CBM_LANG_CPP, "p", "ue.h");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *cls = find_def(r, "UFoo");
    ASSERT_NOT_NULL(cls); /* was missing entirely before the fix */
    ASSERT_EQ(cls->start_line, 3u);
    ASSERT_NULL(find_def(r, "DUMMY_API")); /* macro-as-name artifact superseded */
    /* The raw misparse also mints a phantom Function def NAMED AFTER THE BASE
     * CLASS spanning the whole class ("UObject" from the declarator of the
     * broken function_definition shape) — it must be suppressed, not just the
     * macro-named artifact. */
    ASSERT_NULL(find_def(r, "UObject"));
    cbm_free_result(r);
    PASS();
}

TEST(extract_cpp_export_macro_struct_recovery_issue1989) {
    /* The struct case is the SILENT failure: the raw tree parses "successfully"
     * with the macro token as the name and raises no error flag at all. */
    CBMFileResult *r = extract("#pragma once\n"
                               "USTRUCT()\n"
                               "struct DUMMY_API FBar\n"
                               "{\n"
                               "    int32 Y;\n"
                               "};\n",
                               CBM_LANG_CPP, "p", "ue_struct.h");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *st = find_def(r, "FBar");
    ASSERT_NOT_NULL(st);
    ASSERT(st->label && strcmp(st->label, "Class") == 0); /* struct_specifier -> Class */
    ASSERT_NULL(find_def(r, "DUMMY_API"));
    cbm_free_result(r);
    PASS();
}

TEST(extract_cpp_export_macro_enum_recovery_issue1989) {
    /* `enum class MOD_API EKind` is lost to an ERROR region entirely. */
    CBMFileResult *r = extract("#pragma once\n"
                               "UENUM()\n"
                               "enum class DUMMY_API EKind : uint8\n"
                               "{\n"
                               "    A,\n"
                               "    B\n"
                               "};\n",
                               CBM_LANG_CPP, "p", "ue_enum.h");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(find_def(r, "EKind"));
    cbm_free_result(r);
    PASS();
}

TEST(extract_cpp_export_macro_free_function_recovery_issue1989) {
    /* A free function DEFINED with the export macro is lost to an ERROR region
     * on the raw tree (prototypes never mint defs — same as clean code). */
    CBMFileResult *r = extract("#pragma once\n"
                               "DUMMY_API int Add(int a, int b)\n"
                               "{\n"
                               "    return a + b;\n"
                               "}\n",
                               CBM_LANG_CPP, "p", "ue_fn.h");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(find_def(r, "Add"));
    cbm_free_result(r);
    PASS();
}

TEST(extract_cpp_export_macro_inline_method_recovery_issue1989) {
    /* The misparsed class parsed as a function body on the raw tree, so the
     * raw walk never extracted its inline methods — the rescued class def must
     * carry them in via the nested-span adoption. */
    CBMFileResult *r = extract("#pragma once\n"
                               "class DUMMY_API FCalc\n"
                               "{\n"
                               "public:\n"
                               "    int Add(int a, int b) { return a + b; }\n"
                               "};\n",
                               CBM_LANG_CPP, "p", "ue_inline.h");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *cls = find_def(r, "FCalc");
    ASSERT_NOT_NULL(cls);
    ASSERT(cls->label && strcmp(cls->label, "Class") == 0); /* not the raw "Function" mislabel */
    const CBMDefinition *m = find_def(r, "Add");
    ASSERT_NOT_NULL(m);
    ASSERT(m->label && strcmp(m->label, "Method") == 0);
    cbm_free_result(r);
    PASS();
}

/* Negative control the maintainer asked for: ordinary ALL_CAPS identifiers
 * (constants, enum values) must NOT be swept in as export-macro candidates and
 * stripped from the graph. Only the narrow _API/_EXPORT/... suffix shape is. */
TEST(extract_cpp_export_macro_negative_control_ordinary_caps_issue1989) {
    CBMFileResult *r = extract("#pragma once\n"
                               "#define MAX_CONNECTIONS 16\n"
                               "const int TIMEOUT_MS = 250;\n"
                               "enum class State { IDLE, RUNNING };\n"
                               "struct Config { int MAX_RETRIES; };\n",
                               CBM_LANG_CPP, "p", "caps.h");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(find_def(r, "Config"));
    ASSERT_TRUE(has_def(r, "Variable", "TIMEOUT_MS"));
    cbm_free_result(r);
    PASS();
}

/* C files get the same rescue (SQLITE_API-style prefixes are C, not C++). */
TEST(extract_c_export_macro_recovery_issue1989) {
    CBMFileResult *r = extract("typedef struct sqlite3 sqlite3;\n"
                               "SQLITE_API int sqlite3_open(const char *path)\n"
                               "{\n"
                               "    return 0;\n"
                               "}\n",
                               CBM_LANG_C, "p", "db.c");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(find_def(r, "sqlite3_open"));
    cbm_free_result(r);
    PASS();
}

/* ── PR C1: C graph defects behind the C/Doxygen doc-link audit ──────── */

static const CBMDefinition *c1_def(CBMFileResult *r, const char *label, const char *name) {
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->label && d->name && strcmp(d->label, label) == 0 && strcmp(d->name, name) == 0) {
            return d;
        }
    }
    return NULL;
}

/* Caller QN of the first raw-pass call to `callee`, or "" when there is none. */
static const char *c1_call_scope(CBMFileResult *r, const char *callee) {
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *c = &r->calls.items[i];
        if (c->callee_name && strcmp(c->callee_name, callee) == 0 &&
            c->source_origin == CBM_SOURCE_ORIGIN_RAW) {
            return c->enclosing_func_qn ? c->enclosing_func_qn : "";
        }
    }
    return "";
}

/* Caller QN of the first C-LSP resolution whose callee QN ends in ".<leaf>". */
static const char *c1_lsp_caller(CBMFileResult *r, const char *leaf) {
    size_t ll = strlen(leaf);
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *rc = &r->resolved_calls.items[i];
        size_t cl = rc->callee_qn ? strlen(rc->callee_qn) : 0;
        if (cl > ll && rc->callee_qn[cl - ll - 1] == '.' &&
            strcmp(rc->callee_qn + cl - ll, leaf) == 0) {
            return rc->caller_qn ? rc->caller_qn : "";
        }
    }
    return "";
}

/* xxhash.h shape: `XXH_PUBLIC_API <RetT> name(...)` has one leading identifier more than
 * the grammar admits. tree-sitter-cpp (every .h is C++) recovers it as `RetT::name` with a
 * zero-width MISSING "::" (a Method of the return type), with a pointer return as
 * `RetT::*name` (no name at all: the function was dropped), or keeps RetT as the name and
 * puts the real one in an ERROR before the parameters. The implementation sits behind a
 * guard the preprocessed pass does not take, as in xxhash.h, so only the raw parse sees
 * it. Def QN, call-scope QN and C-LSP caller QN must all name the real function. */
static const char *C1_MACRO_PREFIX_SRC =
    "#if defined(XXH_IMPLEMENTATION)\n"
    "XXH_PUBLIC_API XXH_errorcode XXH32_freeState(XXH32_state_t* statePtr)\n"
    "{\n"
    "    XXH_free(statePtr);\n"
    "    return XXH_OK;\n"
    "}\n"
    "\n"
    "XXH_PUBLIC_API XXH32_state_t* XXH32_createState(void)\n"
    "{\n"
    "    return (XXH32_state_t*)XXH_malloc(sizeof(XXH32_state_t));\n"
    "}\n"
    "\n"
    "XXH_PUBLIC_API XXH32_hash_t XXH32 (const void* input, size_t len, XXH32_hash_t seed)\n"
    "{\n"
    "    return XXH32_endian_align(input, len, seed);\n"
    "}\n"
    "#endif\n";

TEST(extract_cpp_macro_prefixed_function_names_c1) {
    CBMFileResult *r = extract(C1_MACRO_PREFIX_SRC, CBM_LANG_CPP, "p", "xxhash.h");
    ASSERT_NOT_NULL(r);
    char want[256];

    const CBMDefinition *free_state = c1_def(r, "Function", "XXH32_freeState");
    ASSERT_NOT_NULL(free_state);
    ASSERT_EQ(count_defs_named(r, "Method", "XXH32_freeState"), 0);
    snprintf(want, sizeof(want), "%s.XXH32_freeState", r->module_qn);
    ASSERT_STR_EQ(free_state->qualified_name, want);
    ASSERT_STR_EQ(c1_call_scope(r, "XXH_free"), want);

    const CBMDefinition *create = c1_def(r, "Function", "XXH32_createState");
    ASSERT_NOT_NULL(create);
    ASSERT_EQ((int)create->start_line, 8);
    ASSERT_EQ((int)create->end_line, 11);
    ASSERT_NOT_NULL(create->signature);

    const CBMDefinition *xxh32 = c1_def(r, "Function", "XXH32");
    ASSERT_NOT_NULL(xxh32);
    ASSERT_FALSE(has_def_any(r, "XXH32_hash_t"));
    ASSERT_STR_EQ(c1_call_scope(r, "XXH32_endian_align"), xxh32->qualified_name);
    cbm_free_result(r);
    PASS();
}

/* The C-LSP walks declarators on its own (c_process_function); its caller QN must
 * name the recovered function too, or the exact-equality LSP join drops the
 * type-aware resolution of every call inside it (the call falls back to a textual
 * strategy). jemalloc-style prefix: not an export-macro candidate, so the
 * preprocessed pass keeps the same misparse and cannot mask the raw one. */
TEST(extract_cpp_macro_prefixed_lsp_caller_c1) {
    CBMFileResult *r = extract("static int je_helper(int v) { return v; }\n"
                               "JE_ALWAYS_INLINE je_errorcode je_reset(je_state_t *st)\n"
                               "{\n"
                               "    return je_helper(1);\n"
                               "}\n"
                               "JE_ALWAYS_INLINE je_hash_t je_hash (const void *in, size_t n)\n"
                               "{\n"
                               "    return je_helper(2);\n"
                               "}\n",
                               CBM_LANG_CPP, "p", "je.h");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *reset = c1_def(r, "Function", "je_reset");
    const CBMDefinition *hash = c1_def(r, "Function", "je_hash");
    ASSERT_NOT_NULL(reset);
    ASSERT_NOT_NULL(hash);
    int from_reset = 0;
    int from_hash = 0;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const char *caller = r->resolved_calls.items[i].caller_qn;
        from_reset += caller && strcmp(caller, reset->qualified_name) == 0;
        from_hash += caller && strcmp(caller, hash->qualified_name) == 0;
    }
    ASSERT_GT(from_reset, 0);
    ASSERT_GT(from_hash, 0);
    ASSERT_STR_EQ(c1_lsp_caller(r, "je_helper"), reset->qualified_name);
    cbm_free_result(r);
    PASS();
}

/* The same recovery in the C grammar (lua's LUA_API): named after the return type
 * before. A function-like macro invocation that only looks like a declarator
 * (`... TEST_BEGIN (test_alignment) {`) has an untyped "parameter" no definition can
 * have, so its macro name is never adopted as the function name. */
TEST(extract_c_macro_prefixed_function_name_c1) {
    CBMFileResult *r =
        extract("#if defined(LUA_CORE)\n"
                "LUA_API lua_CFunction lua_atpanic (lua_State *L, lua_CFunction panicf) {\n"
                "  lua_CFunction old = G(L)->panic;\n"
                "  return old;\n"
                "}\n"
                "\n"
                "XXH_TEST_API XXH32_hash_t TEST_BEGIN (test_alignment) {\n"
                "  helper(1);\n"
                "}\n"
                "#endif\n",
                CBM_LANG_C, "p", "lapi.c");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(c1_def(r, "Function", "lua_atpanic"));
    ASSERT_FALSE(has_def_any(r, "lua_CFunction"));
    ASSERT_FALSE(has_def_any(r, "TEST_BEGIN"));
    cbm_free_result(r);
    PASS();
}

/* `struct X` / `enum X` / `class X` without a body is a reference, not a definition:
 * no Class/Enum def, so nothing competes with the real definition for its QN (a later
 * or smaller-path reference used to take the node: curl 132 structs, kernel
 * task_struct, redis redisServer) and no phantom type node appears in every file that
 * merely mentions the type (`struct timeval`). */
TEST(extract_c_tag_reference_is_not_a_definition_c1) {
    CBMFileResult *r = extract("struct node {\n"
                               "    int value;\n"
                               "    struct node *next;\n"
                               "};\n"
                               "struct node *head;\n"
                               "struct timeval tv;\n"
                               "enum color { RED, GREEN };\n"
                               "enum color paint(enum color c);\n"
                               "void walk(struct node *n);\n"
                               "struct opaque;\n",
                               CBM_LANG_C, "p", "list.c");
    ASSERT_NOT_NULL(r);
    ASSERT_EQ(count_defs_named(r, "Class", "node"), 1);
    const CBMDefinition *node = c1_def(r, "Class", "node");
    ASSERT_EQ((int)node->start_line, 1);
    ASSERT_EQ((int)node->end_line, 4);
    ASSERT_EQ(count_defs_named(r, "Enum", "color"), 1);
    ASSERT_EQ((int)c1_def(r, "Enum", "color")->start_line, 7);
    ASSERT_FALSE(has_def_any(r, "timeval"));
    ASSERT_FALSE(has_def_any(r, "opaque"));
    cbm_free_result(r);

    /* .h is parsed as C++: a forward declaration before the definition. */
    r = extract("class Widget;\n"
                "struct Config;\n"
                "Widget *make_widget(struct Config *cfg);\n"
                "class Widget {\n"
                "    int size;\n"
                "};\n",
                CBM_LANG_CPP, "p", "widget.h");
    ASSERT_NOT_NULL(r);
    ASSERT_EQ(count_defs_named(r, "Class", "Widget"), 1);
    ASSERT_EQ((int)c1_def(r, "Class", "Widget")->start_line, 4);
    ASSERT_FALSE(has_def_any(r, "Config"));
    cbm_free_result(r);
    PASS();
}

/* tree-sitter can give up on a whole region and leave the definition head as loose
 * ERROR tokens (kernel include/linux/sched.h: `struct task_struct {` at 826 is never a
 * struct_specifier). Its only nodes were then the references (642 won); with
 * references no longer minting defs the head itself must be recovered, spanning to
 * its matching brace counted over the first branch of each #if group. */
TEST(extract_c_struct_head_in_error_region_recovered_c1) {
    CBMFileResult *r = extract("#ifndef SCHED_H\n"
                               "#define SCHED_H\n"
                               "struct task_struct;\n"
                               "typedef struct task_struct *(*pick_f)(int cpu);\n"
                               "\n"
                               "/* Per-task scheduler state. */\n"
                               "struct task_struct {\n"
                               "\tint state;\n"
                               "#ifdef CONFIG_SMP\n"
                               "\tstruct {\n"
                               "#else\n"
                               "\tunion {\n"
                               "#endif\n"
                               "\t\tint on_cpu;\n"
                               "\t};\n"
                               "\tint prio;\n"
                               "};\n"
                               "#endif\n",
                               CBM_LANG_CPP, "p", "sched.h");
    ASSERT_NOT_NULL(r);
    ASSERT_EQ(count_defs_named(r, "Class", "task_struct"), 1);
    const CBMDefinition *ts = c1_def(r, "Class", "task_struct");
    ASSERT_EQ((int)ts->start_line, 7);
    ASSERT_EQ((int)ts->end_line, 17);
    ASSERT_NOT_NULL(c1_def(r, "Type", "pick_f"));
    cbm_free_result(r);
    PASS();
}

/* A stray `;` after an if-block leaves the following `else if (...) {...}` without its
 * `if`; inside a function the raw parse already lost (whole-file guard + split brace),
 * error recovery reads it as a DEFINITION: type `else`, name `if`. A C keyword is never
 * a function name (curl lib/vtls/openssl.c:4242, redis deps/tre/lib/tre-parse.c:1315). */
TEST(extract_c_keyword_is_never_a_function_name_c1) {
    CBMFileResult *r = extract("#ifdef USE_OPENSSL\n"
                               "static int check(int lib, int reason)\n"
                               "{\n"
                               "  int result = 0;\n"
                               "  if(lib == 1) {\n"
                               "#ifndef HAVE_BORINGSSL_LIKE\n"
                               "    result = 1; {\n"
                               "#else\n"
                               "    result = 2; {\n"
                               "#endif\n"
                               "  }\n"
                               "  };\n"
                               "  else if(reason == 2) {\n"
                               "    result = trace_retry(reason);\n"
                               "  }\n"
                               "  return result;\n"
                               "}\n"
                               "#endif\n",
                               CBM_LANG_C, "p", "openssl.c");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(has_def_any(r, "if"));
    ASSERT_TRUE(has_call(r, "trace_retry"));
    cbm_free_result(r);
    PASS();
}

/* Preprocessor-split code the raw parse cannot read: `#ifndef X (a)) { #else (b)) {
 * #endif` leaves an extra `{`, the file-level ERROR swallows the function header and
 * the function gets no node. The #961 rescue re-parses the preprocessed text, but a
 * whole-file `#ifdef USE_OPENSSL` with no build defines leaves it nothing to parse.
 * The first-branch projection restores it (curl ossl_connect_step2,
 * Curl_ossl_ctx_init, mbed_configure_ssl, ...: all 11 curl misses). */
TEST(extract_c_function_lost_to_split_branches_restored_c1) {
    CBMFileResult *r = extract("#ifdef USE_OPENSSL\n"
                               "static int ossl_step(int lib, int reason)\n"
                               "{\n"
                               "  int result = 0;\n"
                               "  if(lib == 1) {\n"
                               "    result = 1;\n"
                               "  }\n"
                               "  else if((lib == 2) &&\n"
                               "#ifndef HAVE_BORINGSSL_LIKE\n"
                               "          (reason == 3)) {\n"
                               "#else\n"
                               "          (reason == 4)) {\n"
                               "#endif\n"
                               "    result = trace_retry(reason);\n"
                               "  }\n"
                               "  return result;\n"
                               "}\n"
                               "\n"
                               "int ossl_after(void)\n"
                               "{\n"
                               "  return ossl_step(1, 2);\n"
                               "}\n"
                               "#endif\n",
                               CBM_LANG_C, "p", "openssl.c");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *step = c1_def(r, "Function", "ossl_step");
    ASSERT_NOT_NULL(step);
    ASSERT_EQ((int)step->start_line, 2);
    ASSERT_EQ((int)step->end_line, 17);
    ASSERT_EQ(count_defs_named(r, "Function", "ossl_after"), 1);
    cbm_free_result(r);
    PASS();
}

/* C typedefs carry no `name` field (the alias lives in the declarators), so no typedef
 * ever became a node and an anonymous `typedef struct {...} Name;` lost its fields and
 * enum constants too. xxhash: `@ref XXH32_state_t` could only resolve to the namespace
 * rename macro `#define XXH32_state_t XXH_IPREF(XXH32_state_t)`. */
TEST(extract_c_typedef_names_are_definitions_c1) {
    CBMFileResult *r = extract("typedef struct XXH32_state_s XXH32_state_t;\n"
                               "typedef struct {\n"
                               "    unsigned char digest[4];\n"
                               "} XXH32_canonical_t;\n"
                               "typedef enum { XXH_OK = 0, XXH_ERROR = 1 } XXH_errorcode;\n"
                               "typedef unsigned int XXH32_hash_t;\n"
                               "typedef int (*cmp_fn)(const void *a, const void *b);\n"
                               "typedef struct opaque_s opaque_s;\n"
                               "typedef struct node node;\n"
                               "struct node { int v; };\n"
                               "typedef struct named_s { int y; } named_t;\n"
                               "typedef struct same { int z; } same;\n",
                               CBM_LANG_C, "p", "xxhash.c");
    ASSERT_NOT_NULL(r);
    char want[256];
    ASSERT_NOT_NULL(c1_def(r, "Type", "XXH32_state_t"));
    const CBMDefinition *canon = c1_def(r, "Class", "XXH32_canonical_t");
    ASSERT_NOT_NULL(canon);
    ASSERT_EQ((int)canon->start_line, 2);
    snprintf(want, sizeof(want), "%s.XXH32_canonical_t.digest", r->module_qn);
    ASSERT_TRUE(has_def_qn(r, want));
    ASSERT_NOT_NULL(c1_def(r, "Enum", "XXH_errorcode"));
    snprintf(want, sizeof(want), "%s.XXH_OK", r->module_qn);
    ASSERT_TRUE(has_def_qn(r, want));
    ASSERT_NOT_NULL(c1_def(r, "Type", "XXH32_hash_t"));
    ASSERT_NOT_NULL(c1_def(r, "Type", "cmp_fn"));
    /* identity alias of an incomplete struct: often the only declaration of an
     * opaque handle type */
    ASSERT_NOT_NULL(c1_def(r, "Type", "opaque_s"));
    /* identity alias of a struct defined in the same file: the definition owns it */
    ASSERT_EQ(count_defs_named(r, "Class", "node"), 1);
    ASSERT_EQ(count_defs_named(r, "Type", "node"), 0);
    ASSERT_NOT_NULL(c1_def(r, "Class", "named_s"));
    ASSERT_NOT_NULL(c1_def(r, "Type", "named_t"));
    ASSERT_EQ(count_defs_named(r, "Class", "same"), 1);
    ASSERT_EQ(count_defs_named(r, "Type", "same"), 0);
    cbm_free_result(r);
    PASS();
}

static const CBMDefinition *c1_def_qn(CBMFileResult *r, const char *qn) {
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->qualified_name && strcmp(d->qualified_name, qn) == 0) {
            return d;
        }
    }
    return NULL;
}

/* The def with this label and name that starts on `line`. */
static const CBMDefinition *c1_def_at(CBMFileResult *r, const char *label, const char *name,
                                      int line) {
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->label && d->name && strcmp(d->label, label) == 0 && strcmp(d->name, name) == 0 &&
            (int)d->start_line == line) {
            return d;
        }
    }
    return NULL;
}

/* A preprocessor macro's QN is `<module>.<NAME>#macro` (CBM_MACRO_QN_SUFFIX); name and
 * label stay. C keeps macros apart from ordinary identifiers, so a macro and the
 * function, type or enumerator of the same name are two entities and need two QNs: the
 * namespace rename `#define XXH32 XXH_NAME2(XXH_NAMESPACE, XXH32)` held the QN of the
 * function XXH32 (110 of 174 audited xxhash doc links ended on such a macro), and the
 * #else stand-in `#define match_proxy(a) 1` replaced the function it stands in for
 * (curl, 41 functions). Every language routed through the #define path is covered,
 * and in each of them a macro defined twice carries `variants`: the namespace and the
 * list follow one language predicate. */
TEST(extract_c_macro_qn_is_fenced_c1) {
    static const struct {
        CBMLanguage lang;
        const char *file;
    } cases[] = {{CBM_LANG_C, "cfg.c"}, {CBM_LANG_CPP, "cfg.h"}};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CBMFileResult *r = extract("#define MAX_LEN 10\n"
                                   "#define SQUARE(x) ((x) * (x))\n"
                                   "#define MAX_LEN 20\n",
                                   cases[i].lang, "p", cases[i].file);
        ASSERT_NOT_NULL(r);
        char want[256];
        const CBMDefinition *max_len = c1_def(r, "Macro", "MAX_LEN");
        ASSERT_NOT_NULL(max_len);
        snprintf(want, sizeof(want), "%s.MAX_LEN" CBM_MACRO_QN_SUFFIX, r->module_qn);
        ASSERT_STR_EQ(max_len->qualified_name, want);
        const CBMDefinition *square = c1_def(r, "Macro", "SQUARE");
        ASSERT_NOT_NULL(square);
        snprintf(want, sizeof(want), "%s.SQUARE#macro", r->module_qn);
        ASSERT_STR_EQ(square->qualified_name, want);
        /* the plain QN is free for a definition of that name */
        snprintf(want, sizeof(want), "%s.MAX_LEN", r->module_qn);
        ASSERT_NULL(c1_def_qn(r, want));
        const CBMDefinition *redefined = c1_def_at(r, "Macro", "MAX_LEN", 3);
        ASSERT_NOT_NULL(redefined);
        ASSERT_NOT_NULL(redefined->variants);
        cbm_free_result(r);
    }

    CBMFileResult *r = extract("#ifdef USE_PROXY\n"
                               "int match_proxy(int a) { return a; }\n"
                               "#else\n"
                               "#define match_proxy(a) 1\n"
                               "#endif\n",
                               CBM_LANG_C, "p", "proxy.c");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *fn = c1_def(r, "Function", "match_proxy");
    const CBMDefinition *mac = c1_def(r, "Macro", "match_proxy");
    ASSERT_NOT_NULL(fn);
    ASSERT_NOT_NULL(mac);
    char want[256];
    snprintf(want, sizeof(want), "%s.match_proxy", r->module_qn);
    ASSERT_STR_EQ(fn->qualified_name, want);
    snprintf(want, sizeof(want), "%s.match_proxy#macro", r->module_qn);
    ASSERT_STR_EQ(mac->qualified_name, want);
    cbm_free_result(r);
    PASS();
}

/* The enumerators of a C enum live in the scope that holds the enum, so their QN is
 * `<scope>.<CONST>`: the enum's own name is not a segment. That is how a reference
 * spells them (`XXH_OK`, never `XXH_errorcode.XXH_OK`), and it gives the constants of
 * an anonymous enum, which has no name to nest under, a QN at all. `parent_class`
 * (the enum's QN) keeps the membership; an anonymous enum has no node to point at. */
TEST(extract_c_enumerators_are_flat_c1) {
    CBMFileResult *r = extract("enum color { RED, GREEN = 2 };\n"
                               "enum { ANON_A, ANON_B };\n"
                               "typedef enum { TD_A, TD_B } td_t;\n",
                               CBM_LANG_C, "p", "e.c");
    ASSERT_NOT_NULL(r);
    char qn[256];
    char parent[256];

    snprintf(qn, sizeof(qn), "%s.RED", r->module_qn);
    snprintf(parent, sizeof(parent), "%s.color", r->module_qn);
    const CBMDefinition *red = c1_def_qn(r, qn);
    ASSERT_NOT_NULL(red);
    ASSERT_STR_EQ(red->label, "Variable");
    ASSERT_NOT_NULL(red->parent_class);
    ASSERT_STR_EQ(red->parent_class, parent);
    snprintf(qn, sizeof(qn), "%s.GREEN", r->module_qn);
    ASSERT_NOT_NULL(c1_def_qn(r, qn));
    snprintf(qn, sizeof(qn), "%s.color.RED", r->module_qn);
    ASSERT_NULL(c1_def_qn(r, qn));
    ASSERT_NOT_NULL(c1_def_qn(r, parent)); /* the Enum itself keeps its QN */

    snprintf(qn, sizeof(qn), "%s.ANON_A", r->module_qn);
    const CBMDefinition *anon = c1_def_qn(r, qn);
    ASSERT_NOT_NULL(anon);
    ASSERT_STR_EQ(anon->label, "Variable");
    ASSERT_NULL(anon->parent_class);
    snprintf(qn, sizeof(qn), "%s.ANON_B", r->module_qn);
    ASSERT_NOT_NULL(c1_def_qn(r, qn));

    snprintf(qn, sizeof(qn), "%s.TD_A", r->module_qn);
    snprintf(parent, sizeof(parent), "%s.td_t", r->module_qn);
    const CBMDefinition *td = c1_def_qn(r, qn);
    ASSERT_NOT_NULL(td);
    ASSERT_NOT_NULL(td->parent_class);
    ASSERT_STR_EQ(td->parent_class, parent);
    ASSERT_EQ(count_defs_named(r, "Variable", "TD_A"), 1);
    cbm_free_result(r);
    PASS();
}

/* C++: an unscoped enum's enumerators belong to the enclosing scope (module, namespace
 * or class), whatever nesting holds the enum; `enum class` and `enum struct` are
 * scopes of their own and keep `<Enum>.<CONST>`. */
TEST(extract_cpp_enum_scoping_c1) {
    CBMFileResult *r = extract("enum Color { RED, GREEN };\n"
                               "namespace gfx {\n"
                               "enum Blend { ADD, MULTIPLY };\n"
                               "class Brush {\n"
                               "public:\n"
                               "    enum Shape { ROUND, SQUARE };\n"
                               "};\n"
                               "}\n"
                               "enum class Mode { FAST, SLOW };\n"
                               "enum struct Level { LOW, HIGH };\n",
                               CBM_LANG_CPP, "p", "shapes.hpp");
    ASSERT_NOT_NULL(r);
    static const struct {
        const char *qn_tail;
        const char *parent_tail;
    } want[] = {{"RED", "Color"},
                {"GREEN", "Color"},
                {"gfx.ADD", "gfx.Blend"},
                {"gfx.MULTIPLY", "gfx.Blend"},
                {"gfx.Brush.ROUND", "gfx.Brush.Shape"},
                {"gfx.Brush.SQUARE", "gfx.Brush.Shape"},
                {"Mode.FAST", "Mode"},
                {"Mode.SLOW", "Mode"},
                {"Level.LOW", "Level"},
                {"Level.HIGH", "Level"}};
    for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
        char qn[256];
        char parent[256];
        snprintf(qn, sizeof(qn), "%s.%s", r->module_qn, want[i].qn_tail);
        snprintf(parent, sizeof(parent), "%s.%s", r->module_qn, want[i].parent_tail);
        const CBMDefinition *d = c1_def_qn(r, qn);
        if (!d) {
            fprintf(stderr, "  [c1] no def with QN %s\n", qn);
        }
        ASSERT_NOT_NULL(d);
        ASSERT_STR_EQ(d->label, "Variable");
        ASSERT_NOT_NULL(d->parent_class);
        ASSERT_STR_EQ(d->parent_class, parent);
    }
    char qn[256];
    snprintf(qn, sizeof(qn), "%s.Color.RED", r->module_qn);
    ASSERT_NULL(c1_def_qn(r, qn));
    snprintf(qn, sizeof(qn), "%s.FAST", r->module_qn);
    ASSERT_NULL(c1_def_qn(r, qn));
    cbm_free_result(r);
    PASS();
}

/* A named and an anonymous enum inside a struct, and an anonymous one inside a union:
 * one C-looking source, read under each C-family language by the two tests below. */
static const char *const C1_ENUM_IN_STRUCT_SRC = "struct conn {\n"
                                                 "    enum state { ST_IDLE, ST_BUSY } st;\n"
                                                 "    enum { KIND_A, KIND_B } kind;\n"
                                                 "    int fd;\n"
                                                 "};\n"
                                                 "union box {\n"
                                                 "    enum { BOX_A, BOX_B } tag;\n"
                                                 "    int v;\n"
                                                 "};\n";

/* Is `<module>[.<scope>].<name>` the ONE Variable def of that name, with parent_class
 * `<module>.<parent_tail>` (NULL: no parent_class)? */
static bool c1_enumerator_at(CBMFileResult *r, const char *scope, const char *name,
                             const char *parent_tail) {
    char qn[256];
    snprintf(qn, sizeof(qn), "%s%s%s.%s", r->module_qn, scope[0] ? "." : "", scope, name);
    const CBMDefinition *d = c1_def_qn(r, qn);
    if (!d || !d->label || strcmp(d->label, "Variable") != 0 ||
        count_defs_named(r, "Variable", name) != 1) {
        const CBMDefinition *other = c1_def(r, "Variable", name);
        fprintf(stderr, "  [c1] want the one Variable %s, the Variable of that name is %s\n", qn,
                other ? other->qualified_name : "(none)");
        return false;
    }
    if (!parent_tail) {
        return d->parent_class == NULL;
    }
    char parent[256];
    snprintf(parent, sizeof(parent), "%s.%s", r->module_qn, parent_tail);
    return d->parent_class && strcmp(d->parent_class, parent) == 0;
}

/* C has no struct scope for ordinary identifiers: an enum declared inside a struct or
 * union puts its enumerators in the scope around it, and the code names them
 * unqualified (curl lib/cf-h1-proxy.c: `ts->keepon = KEEPON_CONNECT;`). In C
 * the struct is therefore no segment of a flat enumerator's QN, named
 * enum or anonymous; `parent_class` still names a named enum. */
TEST(extract_c_enum_inside_struct_is_file_scope_c1) {
    static const struct {
        CBMLanguage lang;
        const char *file;
    } cases[] = {{CBM_LANG_C, "link.c"}};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CBMFileResult *r = extract(C1_ENUM_IN_STRUCT_SRC, cases[i].lang, "p", cases[i].file);
        ASSERT_NOT_NULL(r);
        ASSERT_TRUE(c1_enumerator_at(r, "", "ST_IDLE", "conn.state"));
        ASSERT_TRUE(c1_enumerator_at(r, "", "ST_BUSY", "conn.state"));
        ASSERT_TRUE(c1_enumerator_at(r, "", "KIND_A", NULL));
        ASSERT_TRUE(c1_enumerator_at(r, "", "KIND_B", NULL));
        ASSERT_TRUE(c1_enumerator_at(r, "", "BOX_A", NULL));
        ASSERT_TRUE(c1_enumerator_at(r, "", "BOX_B", NULL));
        cbm_free_result(r);
    }
    PASS();
}

/* C++ does scope them: `conn::ST_IDLE`. The enclosing class stays the scope in C++
 * -- and so in every .h, which is parsed as C++ -- for the same source. This pins
 * the other side of the rule above: the C treatment must not reach C++. */
TEST(extract_cpp_enum_inside_class_keeps_class_scope_c1) {
    static const struct {
        CBMLanguage lang;
        const char *file;
    } cases[] = {{CBM_LANG_CPP, "link.h"}};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CBMFileResult *r = extract(C1_ENUM_IN_STRUCT_SRC, cases[i].lang, "p", cases[i].file);
        ASSERT_NOT_NULL(r);
        ASSERT_TRUE(c1_enumerator_at(r, "conn", "ST_IDLE", "conn.state"));
        ASSERT_TRUE(c1_enumerator_at(r, "conn", "ST_BUSY", "conn.state"));
        ASSERT_TRUE(c1_enumerator_at(r, "conn", "KIND_A", NULL));
        ASSERT_TRUE(c1_enumerator_at(r, "conn", "KIND_B", NULL));
        ASSERT_TRUE(c1_enumerator_at(r, "box", "BOX_A", NULL));
        ASSERT_TRUE(c1_enumerator_at(r, "box", "BOX_B", NULL));
        cbm_free_result(r);
    }
    PASS();
}

/* A macro inside an enumerator list is not enumerator grammar; the parser keeps every
 * bare identifier it can as an `enumerator` and wraps the rest in ERROR nodes. curl.h
 * declares its options as `CURLOPT(CURLOPT_URL, CURLOPTTYPE_STRINGPOINT, 2),`: the
 * second argument came back as a constant 115 times and, flattened, took the plain QN
 * of the macro `CURLOPTTYPE_LONG`. `X CURL_DEPRECATED(7.55.0, "Use Y") = BASE + 16,`
 * turned BASE and the words of the message into constants. Only the enumerator that
 * opens a slot is a constant; the comment above the macro call documents it. */
TEST(extract_c_enum_macro_wrapped_list_c1) {
    CBMFileResult *r = extract("typedef enum {\n"
                               "  /* doc of the first option */\n"
                               "  OPT(OPT_FIRST, TYPE_LONG, 1),\n"
                               "  OPT(OPT_SECOND, TYPE_STRING, 2),\n"
                               "  OPT_THIRD DEPRECATED(1.0, \"Use OPT_FIRST instead\")\n"
                               "      = BASE_LONG + 3,\n"
                               "  OPT_LAST\n"
                               "} option_t;\n",
                               CBM_LANG_C, "p", "opts.c");
    ASSERT_NOT_NULL(r);
    static const char *const real[] = {"OPT_FIRST", "OPT_SECOND", "OPT_THIRD", "OPT_LAST"};
    for (size_t i = 0; i < sizeof(real) / sizeof(real[0]); i++) {
        ASSERT_EQ(count_defs_named(r, "Variable", real[i]), 1);
    }
    static const char *const bogus[] = {"TYPE_LONG", "TYPE_STRING", "BASE_LONG",
                                        "Use",       "instead",     "OPT"};
    for (size_t i = 0; i < sizeof(bogus) / sizeof(bogus[0]); i++) {
        ASSERT_EQ(count_defs_named(r, "Variable", bogus[i]), 0);
    }
    const CBMDefinition *first = c1_def(r, "Variable", "OPT_FIRST");
    ASSERT_NOT_NULL(first->docstring);
    ASSERT_NOT_NULL(strstr(first->docstring, "doc of the first option"));
    ASSERT_NULL(c1_def(r, "Variable", "OPT_SECOND")->docstring);
    cbm_free_result(r);
    PASS();
}

/* One file may define a QN several times under one label: both branches of an #if, a
 * macro redefined per platform. The graph keeps one node per QN (the last by start
 * line), and before this the other definitions left no trace (curl 123 groups, redis
 * 87). The definition the graph keeps carries `variants`: every span of the group,
 * the kept one included, sorted by start line. A name defined once carries nothing. */
TEST(extract_c_variants_lists_same_file_duplicates_c1) {
    CBMFileResult *r = extract("#if A\n"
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
                               "int once(void) { return 0; }\n",
                               CBM_LANG_C, "p", "v.c");
    ASSERT_NOT_NULL(r);
    ASSERT_EQ(count_defs_named(r, "Function", "pick"), 2);
    const CBMDefinition *kept = c1_def_at(r, "Function", "pick", 4);
    const CBMDefinition *other = c1_def_at(r, "Function", "pick", 2);
    ASSERT_NOT_NULL(kept);
    ASSERT_NOT_NULL(other);
    ASSERT_NOT_NULL(kept->variants);
    ASSERT_STR_EQ(kept->variants, "[{\"file_path\":\"v.c\",\"start_line\":2,\"end_line\":2},"
                                  "{\"file_path\":\"v.c\",\"start_line\":4,\"end_line\":6}]");
    ASSERT_NULL(other->variants); /* one carrier per group: the node the graph keeps */

    const CBMDefinition *lim_a = c1_def_at(r, "Macro", "LIMIT", 9);
    const CBMDefinition *lim_b = c1_def_at(r, "Macro", "LIMIT", 11);
    ASSERT_NOT_NULL(lim_a);
    ASSERT_NOT_NULL(lim_b);
    char want[256];
    snprintf(want, sizeof(want),
             "[{\"file_path\":\"v.c\",\"start_line\":%u,\"end_line\":%u},"
             "{\"file_path\":\"v.c\",\"start_line\":%u,\"end_line\":%u}]",
             lim_a->start_line, lim_a->end_line, lim_b->start_line, lim_b->end_line);
    ASSERT_NOT_NULL(lim_b->variants);
    ASSERT_STR_EQ(lim_b->variants, want);
    ASSERT_NULL(lim_a->variants);

    ASSERT_NULL(c1_def(r, "Function", "once")->variants);
    cbm_free_result(r);
    PASS();
}

/* `variants` describes conditional compilation, so only the C-preprocessor
 * languages get it (cbm_is_c_preprocessor_lang). Both fixtures DO repeat a
 * (QN, label) on different lines, which is asserted so the guard cannot go
 * inert. */
TEST(extract_variants_only_in_c_preprocessor_languages_c1) {
    static const struct {
        CBMLanguage lang;
        const char *file;
        const char *src;
        const char *label;
        const char *name;
    } cases[] = {
        {CBM_LANG_CSHARP, "Pick.cs",
         "class A {\n#if X\n  int Pick() { return 1; }\n#else\n  int Pick() { return 2; }\n"
         "#endif\n}\n",
         "Method", "Pick"},
        {CBM_LANG_RUST, "pick.rs",
         "#[cfg(windows)]\nfn pick() {}\n#[cfg(not(windows))]\nfn pick() {}\n", "Function", "pick"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CBMFileResult *r = extract(cases[i].src, cases[i].lang, "p", cases[i].file);
        ASSERT_NOT_NULL(r);
        ASSERT_EQ(count_defs_named(r, cases[i].label, cases[i].name), 2);
        for (int d = 0; d < r->defs.count; d++) {
            ASSERT_NULL(r->defs.items[d].variants);
        }
        cbm_free_result(r);
    }
    PASS();
}

/* A field and a same-named method of one class body would share one qualified
 * name (one node per QN): the field is fenced `<Owner>.<name>#field` and the
 * method keeps the plain name. A field without a namesake keeps its name, and
 * so does a nested class's field named like a method of the outer class. */
TEST(field_named_like_method_is_fenced) {
    CBMFileResult *r = extract("public class Starter {\n"
                               "    private string executable;\n"
                               "    private string dir;\n"
                               "    public Starter executable(string p) { return this; }\n"
                               "    public void size() {}\n"
                               "    class Inner { int size; }\n}\n",
                               CBM_LANG_CSHARP, "t", "Starter.cs");
    ASSERT_NOT_NULL(r);
    static const char *const want[][3] = {
        {"Field", "executable", "t.Starter.Starter.executable#field"},
        {"Method", "executable", "t.Starter.Starter.executable"},
        {"Field", "dir", "t.Starter.Starter.dir"},
        {"Method", "size", "t.Starter.Starter.size"},
        {"Field", "size", "t.Starter.Starter.Inner.size"},
    };
    for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
        const CBMDefinition *d = c1_def(r, want[i][0], want[i][1]);
        ASSERT_NOT_NULL(d);
        ASSERT_STR_EQ(d->qualified_name, want[i][2]);
    }
    cbm_free_result(r);
    PASS();
}

/* A NUL byte inside a literal does not end the source. */
TEST(extract_nul_byte_in_string_parses_cleanly) {
    static const char src[] = "class K {\n"
                              "  string Key(string a, string b) { return a + \"\0\" + b; }\n"
                              "  int After() { return 1; }\n"
                              "}\n";
    CBMFileResult *r =
        cbm_extract_file(src, (int)(sizeof(src) - 1), CBM_LANG_CSHARP, "t", "K.cs", 0, NULL, NULL);
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->parse_incomplete);
    ASSERT_EQ(r->error_region_count, 0);
    ASSERT_NOT_NULL(find_def(r, "Key"));
    ASSERT_NOT_NULL(find_def(r, "After"));
    cbm_free_result(r);
    PASS();
}

/* #1989 review (P1): an over-long candidate-shaped identifier (>= 96 chars)
 * arriving AFTER a stored candidate must be rejected BEFORE the dedup
 * compares — the pre-fix dedup ran strncmp(out[k], src, len) with
 * len >= CBM_EXPORT_MACRO_NAME_MAX against 96-byte rows (out-of-bounds read;
 * sanitizer lanes crash). Locally unsanitized, so this pins the behavior
 * (normal candidate still recovers, no crash); CI's sanitized lanes guard
 * the memory error itself. */
TEST(extract_cpp_export_macro_overlong_candidate_safe_issue1989) {
    char src[4096];
    int off = snprintf(src, sizeof(src), "class MOD_API First { int v; };\nclass ");
    ASSERT_GTE(off, 0);
    memset(src + off, 'A', 100);
    off += 100;
    ASSERT_GTE(snprintf(src + off, sizeof(src) - (size_t)off, "_API Long { int w; };\n"), 0);
    CBMFileResult *r = extract(src, CBM_LANG_CPP, "p", "overlong.h");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *first = find_def(r, "First");
    ASSERT_NOT_NULL(first);
    ASSERT(first->label && strcmp(first->label, "Class") == 0);
    cbm_free_result(r);
    PASS();
}

/* #1989 review (P2): candidate-shaped tokens inside comments and string
 * literals must NOT consume the bounded budget — 32 of them ahead of the real
 * class would otherwise exhaust the cap and leave the real macro undefined. */
TEST(extract_cpp_export_macro_comment_string_budget_issue1989) {
    char src[8192];
    int off = 0;
    for (int n = 0; n < 31; n++) {
        ASSERT_GTE(snprintf(src + off, sizeof(src) - (size_t)off, "// see DOC%02d_API notes\n", n),
                   0);
        off += (int)strlen(src + off);
    }
    ASSERT_GTE(snprintf(src + off, sizeof(src) - (size_t)off,
                        "static const char *kRef = \"STRING_DOC_API\";\n"
                        "class REALMOD_API Real { int v; };\n"),
               0);
    CBMFileResult *r = extract(src, CBM_LANG_CPP, "p", "budget.h");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *cls = find_def(r, "Real");
    ASSERT_NOT_NULL(cls);
    ASSERT(cls->label && strcmp(cls->label, "Class") == 0);
    cbm_free_result(r);
    PASS();
}

/* #1989 review: the bounded-budget contract — 33 distinct candidates collect
 * only the first CBM_EXPORT_MACRO_MAX (32, in source order); the 33rd stays
 * unpredefined and its class keeps the raw misparse (value label, not Class). */
TEST(extract_cpp_export_macro_candidate_cap_issue1989) {
    char src[8192];
    int off = 0;
    for (int n = 0; n < 33; n++) {
        ASSERT_GTE(
            snprintf(src + off, sizeof(src) - (size_t)off, "class CAP%02d_API K%02d {};\n", n, n),
            0);
        off += (int)strlen(src + off);
    }
    CBMFileResult *r = extract(src, CBM_LANG_CPP, "p", "cap.h");
    ASSERT_NOT_NULL(r);
    int recovered = 0;
    for (int n = 0; n < 33; n++) {
        char name[8];
        snprintf(name, sizeof(name), "K%02d", n);
        const CBMDefinition *d = find_def(r, name);
        if (d && d->label && strcmp(d->label, "Class") == 0) {
            recovered++;
        }
    }
    ASSERT_EQ(recovered, 32);
    /* The cap contract's other half: the 33rd candidate (K32) must STILL be
     * present with its raw misparse — dropping the def entirely would be a
     * regression, not a graceful cap. */
    const CBMDefinition *cap_tail = find_def(r, "K32");
    ASSERT_NOT_NULL(cap_tail);
    ASSERT_TRUE(!cap_tail->label || strcmp(cap_tail->label, "Class") != 0);
    cbm_free_result(r);
    PASS();
}

/* #1989 review round 2: line-spliced // comments. A backslash before the
 * newline continues the comment (splicing happens before comment
 * recognition), so "FAKE_API" below is comment text and must NOT consume
 * budget. 32 spliced fake comments would otherwise exhaust the cap and leave
 * the real class unrecovered. */
TEST(extract_cpp_export_macro_spliced_comment_budget_issue1989) {
    char src[8192];
    int off = 0;
    for (int n = 0; n < 31; n++) {
        ASSERT_GTE(
            snprintf(src + off, sizeof(src) - (size_t)off, "// fake \\\nFAKE%02d_API notes\n", n),
            0);
        off += (int)strlen(src + off);
    }
    ASSERT_GTE(snprintf(src + off, sizeof(src) - (size_t)off,
                        "// last \\\r\nSPLICEFAKE_API notes\n"
                        "class REALMOD_API Real { int v; };\n"),
               0);
    CBMFileResult *r = extract(src, CBM_LANG_CPP, "p", "spliced.h");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *cls = find_def(r, "Real");
    ASSERT_NOT_NULL(cls);
    ASSERT(cls->label && strcmp(cls->label, "Class") == 0);
    cbm_free_result(r);
    PASS();
}

/* #1989 review round 2: C++ raw string literals. Tokens inside R"(...)"
 * must not be collected, and code after the literal must still be scanned —
 * an unmodeled raw string previously let "BAR_API" leak in AND masked the
 * real candidate after the literal's closing quote. An unrecognizable raw
 * form (unterminated/malformed delimiter) stops collection entirely so scan
 * state cannot be poisoned. */
TEST(extract_cpp_export_macro_raw_string_issue1989) {
    CBMFileResult *r = extract("const char *s = R\"(foo \" BAR_API)\";\n"
                               "class REALMOD_API Real { int v; };\n",
                               CBM_LANG_CPP, "p", "raw.h");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *cls = find_def(r, "Real");
    ASSERT_NOT_NULL(cls);
    ASSERT(cls->label && strcmp(cls->label, "Class") == 0);
    cbm_free_result(r);
    PASS();
}

TEST(extract_cpp_export_macro_raw_string_delimited_issue1989) {
    CBMFileResult *r = extract("auto log = R\"log(FOO_API \"quote\")log\";\n"
                               "class DELIMMOD_API Delim { int v; };\n",
                               CBM_LANG_CPP, "p", "raw_delim.h");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *cls = find_def(r, "Delim");
    ASSERT_NOT_NULL(cls);
    ASSERT(cls->label && strcmp(cls->label, "Class") == 0);
    cbm_free_result(r);
    PASS();
}

/* #1989 review: every conventional suffix variant must be collected and
 * recovered, not just _API. */
TEST(extract_cpp_export_macro_suffix_variants_issue1989) {
    CBMFileResult *r = extract("class LIB_EXPORT A1 { int v; };\n"
                               "class LIB_IMPORT B2 { int v; };\n"
                               "class LIB_DLLEXPORT C3 { int v; };\n"
                               "class LIB_DEPRECATED D4 { int v; };\n",
                               CBM_LANG_CPP, "p", "suffix.h");
    ASSERT_NOT_NULL(r);
    const char *names[] = {"A1", "B2", "C3", "D4"};
    for (int n = 0; n < 4; n++) {
        const CBMDefinition *d = find_def(r, names[n]);
        ASSERT_NOT_NULL(d);
        ASSERT(d->label && strcmp(d->label, "Class") == 0);
    }
    cbm_free_result(r);
    PASS();
}

/* #1989 review: caller-provided defines win — the collector must not push a
 * define for a name the caller already provided (a duplicate could flip the
 * expansion and silently change what parses). With an explicit empty define
 * the class still recovers; with a caller define that corrupts the header,
 * the injected empty define must NOT clobber it back into parsing. */
TEST(extract_cpp_export_macro_explicit_define_priority_issue1989) {
    const char *src = "class MYMOD_API Foo { int v; };\n";

    const char *empty_defines[] = {"MYMOD_API=", NULL};
    CBMFileResult *r = cbm_extract_file(src, (int)strlen(src), CBM_LANG_CPP, "p", "prio_empty.h", 0,
                                        empty_defines, NULL);
    ASSERT_NOT_NULL(r);
    const CBMDefinition *cls = find_def(r, "Foo");
    ASSERT_NOT_NULL(cls);
    ASSERT(cls->label && strcmp(cls->label, "Class") == 0);
    cbm_free_result(r);

    const char *body_defines[] = {"MYMOD_API=Junk", NULL};
    CBMFileResult *r2 = cbm_extract_file(src, (int)strlen(src), CBM_LANG_CPP, "p", "prio_body.h", 0,
                                         body_defines, NULL);
    ASSERT_NOT_NULL(r2);
    const CBMDefinition *foo2 = find_def(r2, "Foo");
    ASSERT_TRUE(foo2 == NULL || (foo2->label && strcmp(foo2->label, "Class") != 0));
    cbm_free_result(r2);
    PASS();
}

/* #1989 review round 2: the collector CONTRACT itself, called directly (the
 * reviewer's method): the raw string's inner token is not a candidate and the
 * code after the literal IS. */
TEST(extract_cpp_export_macro_collector_raw_string_contract_issue1989) {
    const char *src = "const char *s = R\"(foo \" BAR_API)\";\n"
                      "class REALMOD_API Real { int v; };\n";
    char out[CBM_EXPORT_MACRO_MAX][CBM_EXPORT_MACRO_NAME_MAX];
    int n = cbm_export_macro_candidates(src, (int)strlen(src), out, CBM_EXPORT_MACRO_MAX);
    ASSERT_EQ(n, 1);
    ASSERT(strcmp(out[0], "REALMOD_API") == 0);
    PASS();
}

/* Delimiter form R"log(...)log" works the same way. */
TEST(extract_cpp_export_macro_collector_raw_string_delim_contract_issue1989) {
    const char *src = "auto log = R\"log(FOO_API \"q\")log\";\n"
                      "class DELIMMOD_API Delim { int v; };\n";
    char out[CBM_EXPORT_MACRO_MAX][CBM_EXPORT_MACRO_NAME_MAX];
    int n = cbm_export_macro_candidates(src, (int)strlen(src), out, CBM_EXPORT_MACRO_MAX);
    ASSERT_EQ(n, 1);
    ASSERT(strcmp(out[0], "DELIMMOD_API") == 0);
    PASS();
}

/* A double quote is a legal raw-string delimiter character. Keep scanning
 * after R"""(...)""" so a later export macro is still collected. */
TEST(extract_cpp_export_macro_collector_raw_string_quote_delim_issue1989) {
    const char *src = "const char *s = R\"\"\"(FOO_API)\"\"\";\n"
                      "class QUOTEMOD_API Quoted { int v; };\n";
    char out[CBM_EXPORT_MACRO_MAX][CBM_EXPORT_MACRO_NAME_MAX];
    int n = cbm_export_macro_candidates(src, (int)strlen(src), out, CBM_EXPORT_MACRO_MAX);
    ASSERT_EQ(n, 1);
    ASSERT(strcmp(out[0], "QUOTEMOD_API") == 0);
    PASS();
}

/* Unterminated raw literal: the scan stops rather than mis-tokenizing the
 * rest of the file (uncertain state -> fail toward raw behavior). */
TEST(extract_cpp_export_macro_collector_raw_string_unterminated_issue1989) {
    const char *src = "const char *s = R\"(never closed BAR_API\n"
                      "class REALMOD_API Real { int v; };\n";
    char out[CBM_EXPORT_MACRO_MAX][CBM_EXPORT_MACRO_NAME_MAX];
    int n = cbm_export_macro_candidates(src, (int)strlen(src), out, CBM_EXPORT_MACRO_MAX);
    ASSERT_EQ(n, 0);
    PASS();
}

/* The call to `callee` on source line `line`, or NULL. */
static const CBMCall *call_at_line(CBMFileResult *r, const char *callee, int line) {
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *c = &r->calls.items[i];
        if (c->start_line == line && c->callee_name && strcmp(c->callee_name, callee) == 0) {
            return c;
        }
    }
    return NULL;
}

/* #946: ReGameDLL_CS defines its hookable methods as
 * `void CBasePlayer::__API_HOOK(ReloadWeapons)(...)`, a function-like macro in
 * the declarator (`#define __API_HOOK(fname) fname`, from a header). The grammar
 * nests that macro call as a function_declarator directly inside the definition's
 * own function_declarator, and the declarator walk named the definition after the
 * macro: every hook of a class collapsed into one Method `__API_HOOK`, calls in
 * each body were sourced to whichever hook was minted last, and no caller of
 * ReloadWeapons could reach it. The macro lives in a header here, as it does in
 * ReGameDLL, so the preprocessed second pass cannot expand it either. */
TEST(extract_cpp_macro_wrapped_declarator_names_def_issue946) {
    CBMFileResult *r = extract("#include \"precompiled.h\"\n"                            /* 1 */
                               "void helper();\n"                                        /* 2 */
                               "class CBasePlayer {\n"                                   /* 3 */
                               "public:\n"                                               /* 4 */
                               "    void ReloadWeapons(int slot);\n"                     /* 5 */
                               "    void Spawn();\n"                                     /* 6 */
                               "};\n"                                                    /* 7 */
                               "void CBasePlayer::__API_HOOK(ReloadWeapons)(int slot)\n" /* 8 */
                               "{\n"                                                     /* 9 */
                               "    helper();\n"                                         /* 10 */
                               "}\n"                                                     /* 11 */
                               "void EXT_FUNC CBasePlayer::__API_HOOK(Spawn)()\n"        /* 12 */
                               "{\n"                                                     /* 13 */
                               "    ReloadWeapons(0);\n"                                 /* 14 */
                               "}\n"                                                     /* 15 */
                               "void EXT_FUNC __API_HOOK(PM_Move)(int server)\n"         /* 16 */
                               "{\n"                                                     /* 17 */
                               "    helper();\n"                                         /* 18 */
                               "}\n",                                                    /* 19 */
                               CBM_LANG_CPP, "p", "player.cpp");
    ASSERT_NOT_NULL(r);
    /* One definition per hook, named after the macro argument. */
    ASSERT_EQ(count_defs_named(r, "Method", "__API_HOOK"), 0);
    ASSERT_EQ(count_defs_named(r, "Function", "__API_HOOK"), 0);
    ASSERT_TRUE(has_def_qn(r, "p.player.CBasePlayer.ReloadWeapons"));
    ASSERT_TRUE(has_def_qn(r, "p.player.CBasePlayer.Spawn"));
    ASSERT_TRUE(has_def_qn(r, "p.player.PM_Move"));
    const CBMDefinition *reload = find_def(r, "ReloadWeapons");
    ASSERT_NOT_NULL(reload);
    ASSERT_STR_EQ(reload->label, "Method");
    ASSERT_EQ((int)reload->start_line, 8);
    ASSERT_EQ((int)reload->end_line, 11);
    /* The real parameter list, not the macro's argument list. */
    ASSERT_EQ(reload->param_count, 1);
    /* Each in-body call is sourced to the hook whose body contains it. */
    const CBMCall *c10 = call_at_line(r, "helper", 10);
    ASSERT_NOT_NULL(c10);
    ASSERT_STR_EQ(c10->enclosing_func_qn, "p.player.CBasePlayer.ReloadWeapons");
    const CBMCall *c14 = call_at_line(r, "ReloadWeapons", 14);
    ASSERT_NOT_NULL(c14);
    ASSERT_STR_EQ(c14->enclosing_func_qn, "p.player.CBasePlayer.Spawn");
    const CBMCall *c18 = call_at_line(r, "helper", 18);
    ASSERT_NOT_NULL(c18);
    ASSERT_STR_EQ(c18->enclosing_func_qn, "p.player.PM_Move");
    cbm_free_result(r);
    PASS();
}

/* #946 precision controls: only a DEFINITION whose declarator nests a one-name
 * macro call is renamed. Macro call statements (file scope or in a body), calls
 * through a returned function pointer, a real function returning a function
 * pointer, a prototype, and a multi-argument wrapper whose name is ambiguous must
 * not mint a definition named after a macro argument. */
TEST(extract_c_macro_wrapped_declarator_controls_issue946) {
    CBMFileResult *r = extract("int (*get_handler(int k))(int);\n" /* 1 */
                               "int (*pick(int k))(int)\n"         /* 2 */
                               "{\n"                               /* 3 */
                               "    return 0;\n"                   /* 4 */
                               "}\n"                               /* 5 */
                               "REGISTER(on_boot);\n"              /* 6 */
                               "void WRAP(proto_only)(void);\n"    /* 7 */
                               "void PAIR(alpha, beta)(void)\n"    /* 8 */
                               "{\n"                               /* 9 */
                               "}\n"                               /* 10 */
                               "void run(int v)\n"                 /* 11 */
                               "{\n"                               /* 12 */
                               "    get_handler(v)(v);\n"          /* 13 */
                               "    TRACE(v_trace);\n"             /* 14 */
                               "}\n",                              /* 15 */
                               CBM_LANG_C, "p", "controls.c");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(has_def(r, "Function", "pick"));
    ASSERT_TRUE(has_def(r, "Function", "run"));
    ASSERT_FALSE(has_def_any(r, "on_boot"));
    ASSERT_FALSE(has_def_any(r, "proto_only"));
    ASSERT_FALSE(has_def_any(r, "alpha"));
    ASSERT_FALSE(has_def_any(r, "beta"));
    ASSERT_FALSE(has_def_any(r, "v"));
    ASSERT_FALSE(has_def_any(r, "v_trace"));
    const CBMCall *handler = call_at_line(r, "get_handler", 13);
    ASSERT_NOT_NULL(handler);
    ASSERT_STR_EQ(handler->enclosing_func_qn, "p.controls.run");
    cbm_free_result(r);
    PASS();
}

/* #1957: the same root cause in C. `static void FNAME(first_caller)(void)` and
 * `static void FNAME(later_function)(void)` collapsed into one Function FNAME
 * (the later one won), and sink() inside first_caller, on line 9, was sourced
 * to it: a call site outside its caller's range, from the textual extractor and
 * the C LSP alike. The second file is the kernel template-header shape
 * (arch/x86/kvm/mmu/paging_tmpl.h): FNAME token-pastes and is defined only
 * inside #if branches, so no preprocessing can expand it. */
TEST(extract_c_fname_macro_definitions_stay_distinct_issue1957) {
    CBMFileResult *r = extract("#define FNAME(x) x\n"                      /* 1 */
                               "\n"                                        /* 2 */
                               "static void sink(void)\n"                  /* 3 */
                               "{\n"                                       /* 4 */
                               "}\n"                                       /* 5 */
                               "\n"                                        /* 6 */
                               "static void FNAME(first_caller)(void)\n"   /* 7 */
                               "{\n"                                       /* 8 */
                               "    sink();\n"                             /* 9 */
                               "}\n"                                       /* 10 */
                               "\n"                                        /* 11 */
                               "static void FNAME(later_function)(void)\n" /* 12 */
                               "{\n"                                       /* 13 */
                               "}\n"                                       /* 14 */
                               "\n"                                        /* 15 */
                               "int main(void)\n"                          /* 16 */
                               "{\n"                                       /* 17 */
                               "    first_caller();\n"                     /* 18 */
                               "    return 0;\n"                           /* 19 */
                               "}\n",                                      /* 20 */
                               CBM_LANG_C, "p", "repro.c");
    ASSERT_NOT_NULL(r);
    ASSERT_EQ(count_defs_named(r, "Function", "FNAME"), 0);
    const CBMDefinition *first = find_def(r, "first_caller");
    ASSERT_NOT_NULL(first);
    ASSERT_EQ((int)first->start_line, 7);
    ASSERT_EQ((int)first->end_line, 10);
    const CBMDefinition *later = find_def(r, "later_function");
    ASSERT_NOT_NULL(later);
    ASSERT_EQ((int)later->start_line, 12);
    const CBMCall *sink = call_at_line(r, "sink", 9);
    ASSERT_NOT_NULL(sink);
    ASSERT_STR_EQ(sink->enclosing_func_qn, "p.repro.first_caller");
    int lsp_sink = 0;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *rc = &r->resolved_calls.items[i];
        if (rc->callee_qn && strcmp(rc->callee_qn, "p.repro.sink") == 0) {
            ASSERT_STR_EQ(rc->caller_qn, "p.repro.first_caller");
            lsp_sink++;
        }
    }
    ASSERT_GTE(lsp_sink, 1);
    cbm_free_result(r);

    CBMFileResult *t = extract("#if PTTYPE == 64\n"                                /* 1 */
                               "\t#define FNAME(name) paging##64_##name\n"         /* 2 */
                               "#else\n"                                           /* 3 */
                               "\t#error Invalid PTTYPE value\n"                   /* 4 */
                               "#endif\n"                                          /* 5 */
                               "static int FNAME(is_present)(unsigned long pte)\n" /* 6 */
                               "{\n"                                               /* 7 */
                               "\treturn test_bit(pte);\n"                         /* 8 */
                               "}\n"                                               /* 9 */
                               "static int FNAME(walk)(unsigned long pte)\n"       /* 10 */
                               "{\n"                                               /* 11 */
                               "\treturn check_pte(pte);\n"                        /* 12 */
                               "}\n",                                              /* 13 */
                               CBM_LANG_C, "p", "paging_tmpl.h");
    ASSERT_NOT_NULL(t);
    ASSERT_EQ(count_defs_named(t, "Function", "FNAME"), 0);
    ASSERT_TRUE(has_def_qn(t, "p.paging_tmpl.is_present"));
    ASSERT_TRUE(has_def_qn(t, "p.paging_tmpl.walk"));
    const CBMCall *bit = call_at_line(t, "test_bit", 8);
    ASSERT_NOT_NULL(bit);
    ASSERT_STR_EQ(bit->enclosing_func_qn, "p.paging_tmpl.is_present");
    const CBMCall *chk = call_at_line(t, "check_pte", 12);
    ASSERT_NOT_NULL(chk);
    ASSERT_STR_EQ(chk->enclosing_func_qn, "p.paging_tmpl.walk");
    cbm_free_result(t);
    PASS();
}

/* Rust: inline #[test]/#[tokio::test] functions must be marked is_test so the
 * store.c `is_test != 1` filter excludes them from graph context. Detection is
 * otherwise file-path-based (cbm_is_test_file), so test fns in a regular .rs
 * file leak. (#855) */
TEST(extract_rust_test_attr_marks_is_test_issue855) {
    CBMFileResult *r = extract("pub fn real_fn() {}\n"
                               "\n"
                               "#[test]\n"
                               "fn sync_test() {}\n"
                               "\n"
                               "#[tokio::test]\n"
                               "async fn async_test() {}\n",
                               CBM_LANG_RUST, "t", "src/lib.rs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);

    int real = -1, sync = -1, asyn = -1;
    for (int i = 0; i < r->defs.count; i++) {
        const char *n = r->defs.items[i].name;
        if (!n) {
            continue;
        }
        if (strcmp(n, "real_fn") == 0) {
            real = r->defs.items[i].is_test ? 1 : 0;
        } else if (strcmp(n, "sync_test") == 0) {
            sync = r->defs.items[i].is_test ? 1 : 0;
        } else if (strcmp(n, "async_test") == 0) {
            asyn = r->defs.items[i].is_test ? 1 : 0;
        }
    }
    ASSERT(real >= 0 && sync >= 0 && asyn >= 0 && "all three fns extracted");
    ASSERT(real == 0 && "real_fn is NOT a test");
    ASSERT(sync == 1 && "#[test] fn is_test");
    ASSERT(asyn == 1 && "#[tokio::test] fn is_test");

    cbm_free_result(r);
    PASS();
}

/* Function.is_test must follow the file's test-directory membership, not just
 * a test_/_test basename convention: a helper under tests/ with none of those
 * naming conventions (tests/helpers/fixtures.c) was previously indexed as an
 * ordinary, non-test Function — invisible to store.c's `is_test != 1`
 * dead-code/search filters even though trace_path's own independent path
 * check already treated the same file as a test (#1294). */
TEST(extract_c_test_dir_marks_is_test_issue1294) {
    const char *src = "void helper(void) {}\n";

    /* Regression: a test_*-named file directly under tests/ must remain a
     * test (this already worked before the fix). */
    CBMFileResult *r1 = extract(src, CBM_LANG_C, "t", "tests/test_pipeline.c");
    ASSERT_NOT_NULL(r1);
    ASSERT_FALSE(r1->has_error);
    ASSERT(has_def(r1, "Function", "helper"));
    int reg = -1;
    for (int i = 0; i < r1->defs.count; i++) {
        if (strcmp(r1->defs.items[i].label, "Function") == 0 && r1->defs.items[i].name &&
            strcmp(r1->defs.items[i].name, "helper") == 0) {
            reg = r1->defs.items[i].is_test ? 1 : 0;
        }
    }
    ASSERT(reg == 1 && "test_*.c directly under tests/ is a test (regression)");
    cbm_free_result(r1);

    /* Positive: a file under tests/ that matches none of the test_/_test
     * naming conventions must now ALSO be a test. */
    CBMFileResult *r2 = extract(src, CBM_LANG_C, "t", "tests/helpers/fixtures.c");
    ASSERT_NOT_NULL(r2);
    ASSERT_FALSE(r2->has_error);
    ASSERT(has_def(r2, "Function", "helper"));
    int nonconv = -1;
    for (int i = 0; i < r2->defs.count; i++) {
        if (strcmp(r2->defs.items[i].label, "Function") == 0 && r2->defs.items[i].name &&
            strcmp(r2->defs.items[i].name, "helper") == 0) {
            nonconv = r2->defs.items[i].is_test ? 1 : 0;
        }
    }
    ASSERT(nonconv == 1 && "non-test_-named file under tests/ is now a test");
    cbm_free_result(r2);

    /* Negative: a file with no test/ directory or test_/_test naming in its
     * path must never be flagged — this fix must not widen detection beyond
     * the tests/ (and sibling) directory tree. */
    CBMFileResult *r3 = extract(src, CBM_LANG_C, "t", "src/pipeline/helper.c");
    ASSERT_NOT_NULL(r3);
    ASSERT_FALSE(r3->has_error);
    ASSERT(has_def(r3, "Function", "helper"));
    int outside = -1;
    for (int i = 0; i < r3->defs.count; i++) {
        if (strcmp(r3->defs.items[i].label, "Function") == 0 && r3->defs.items[i].name &&
            strcmp(r3->defs.items[i].name, "helper") == 0) {
            outside = r3->defs.items[i].is_test ? 1 : 0;
        }
    }
    ASSERT(outside == 0 && "file outside tests/ is never a test");
    cbm_free_result(r3);

    PASS();
}

/* Same convergence for Method definitions, which take a separate code path from
 * free functions (#1294). */
TEST(extract_method_test_dir_marks_is_test_issue1294) {
    const char *src = "class Foo { void Helper() {} }\n";
    static const struct {
        const char *path;
        bool is_test;
    } cases[] = {{"tests/helpers/Base.cs", true}, {"app/models/Base.cs", false}};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CBMFileResult *r = extract(src, CBM_LANG_CSHARP, "t", cases[i].path);
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->has_error);
        const CBMDefinition *d = find_def(r, "Helper");
        ASSERT_NOT_NULL(d);
        ASSERT_STR_EQ(d->label, "Method");
        ASSERT_EQ(d->is_test, cases[i].is_test);
        cbm_free_result(r);
    }
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════
 * Doc comments: the whole comment run above a definition, above its
 * attributes / export / declaration wrapper, never a detached or
 * banner-only run, and never cut at 500 bytes.
 * ═══════════════════════════════════════════════════════════════════ */

/* The def with this label and name, or NULL. */
static const CBMDefinition *doc_def(CBMFileResult *r, const char *label, const char *name) {
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->label && d->name && strcmp(d->label, label) == 0 && strcmp(d->name, name) == 0) {
            return d;
        }
    }
    return NULL;
}

TEST(doc_rust_attribute_impl_method_and_inner_doc) {
    CBMFileResult *r = extract("//! The knob crate.\n"
                               "\n"
                               "/// Adds two steps.\n"
                               "/// Wraps on overflow.\n"
                               "#[inline]\n"
                               "pub fn add(a: u8, b: u8) -> u8 { a.wrapping_add(b) }\n"
                               "\n"
                               "pub struct Knob;\n"
                               "\n"
                               "impl Knob {\n"
                               "    /// Turns the knob once.\n"
                               "    pub fn turn(&self) {}\n"
                               "}\n",
                               CBM_LANG_RUST, "t", "lib.rs");
    ASSERT_NOT_NULL(r);
    /* The doc sits above the attribute; a run is joined line by line. */
    const CBMDefinition *add = doc_def(r, "Function", "add");
    ASSERT_NOT_NULL(add);
    ASSERT_STR_EQ(add->docstring, "/// Adds two steps.\n/// Wraps on overflow.");
    /* impl methods get their doc too; a single comment keeps its bytes. */
    const CBMDefinition *turn = doc_def(r, "Method", "turn");
    ASSERT_NOT_NULL(turn);
    ASSERT_STR_EQ(turn->docstring, "/// Turns the knob once.\n");
    /* The //! inner doc documents the crate (the File node), not the struct. */
    const CBMDefinition *knob = doc_def(r, "Struct", "Knob");
    ASSERT_NOT_NULL(knob);
    ASSERT_NULL(knob->docstring);
    cbm_free_result(r);
    PASS();
}

TEST(doc_csharp_xml_doc_run_and_top_level_function) {
    CBMFileResult *r = extract("/// Adds one.\n"
                               "static int AddOne(int x) => x + 1;\n"
                               "\n"
                               "namespace Knobs {\n"
                               "    public class Knob {\n"
                               "        /// <summary>\n"
                               "        /// Turns the knob.\n"
                               "        /// </summary>\n"
                               "        public void Turn() {}\n"
                               "    }\n"
                               "}\n",
                               CBM_LANG_CSHARP, "t", "Knob.cs");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *turn = doc_def(r, "Method", "Turn");
    ASSERT_NOT_NULL(turn);
    ASSERT_STR_EQ(turn->docstring, "/// <summary>\n/// Turns the knob.\n/// </summary>");
    const CBMDefinition *add = doc_def(r, "Function", "AddOne");
    ASSERT_NOT_NULL(add);
    ASSERT_STR_EQ(add->docstring, "/// Adds one.");
    cbm_free_result(r);
    PASS();
}

TEST(doc_c_typedef_struct) {
    CBMFileResult *r = extract("/* A file event. */\n"
                               "typedef struct aeFileEvent {\n"
                               "    int mask;\n"
                               "} aeFileEvent;\n",
                               CBM_LANG_C, "t", "ae.h");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *d = doc_def(r, "Class", "aeFileEvent");
    ASSERT_NOT_NULL(d);
    ASSERT_STR_EQ(d->docstring, "/* A file event. */");
    cbm_free_result(r);
    PASS();
}

TEST(doc_divider_only_run_is_not_doc) {
    CBMFileResult *r = extract("/*****************************/\n"
                               "void knob(void) {}\n"
                               "\n"
                               "// \xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\n"
                               "void dial(void) {}\n"
                               "\n"
                               "/* Resets the dial. */\n"
                               "void reset(void) {}\n",
                               CBM_LANG_C, "t", "knob.c");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *knob = doc_def(r, "Function", "knob");
    ASSERT_NOT_NULL(knob);
    ASSERT_NULL(knob->docstring);
    const CBMDefinition *dial = doc_def(r, "Function", "dial"); /* a box-drawing banner */
    ASSERT_NOT_NULL(dial);
    ASSERT_NULL(dial->docstring);
    const CBMDefinition *reset = doc_def(r, "Function", "reset");
    ASSERT_NOT_NULL(reset);
    ASSERT_STR_EQ(reset->docstring, "/* Resets the dial. */");
    cbm_free_result(r);
    PASS();
}

/* A comment group is the whole run above the definition; one separated by a
 * blank line documents nothing; a plain comment between a doc comment and the
 * definition does not replace the doc comment. */
TEST(doc_cpp_comment_runs) {
    CBMFileResult *r = extract("// Turn rotates the knob by one step.\n"
                               "// It is safe for concurrent use.\n"
                               "void turn() {}\n"
                               "\n"
                               "// Section: helpers.\n"
                               "\n"
                               "void reset() {}\n"
                               "\n"
                               "/** Stops the knob. */\n"
                               "// NOSONAR\n"
                               "void stop() {}\n"
                               "\n"
                               "/// Knob is a rotary control.\n"
                               "struct Knob {\n"
                               "    /** Turns the knob. */\n"
                               "    void turn_by(int n) {}\n"
                               "};\n",
                               CBM_LANG_CPP, "t", "knob.cpp");
    ASSERT_NOT_NULL(r);
    static const char *const want[][3] = {
        {"Function", "turn",
         "// Turn rotates the knob by one step.\n// It is safe for concurrent use."},
        {"Function", "reset", NULL},
        {"Function", "stop", "/** Stops the knob. */"},
        {"Class", "Knob", "/// Knob is a rotary control."},
        {"Method", "turn_by", "/** Turns the knob. */"},
    };
    for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
        const CBMDefinition *d = doc_def(r, want[i][0], want[i][1]);
        ASSERT_NOT_NULL(d);
        ASSERT_STR_EQ(d->docstring, want[i][2]);
    }
    cbm_free_result(r);
    PASS();
}

/* Docstrings are never cut: neither at the old 500-byte limit nor inside the
 * multi-byte character that used to straddle it (#1017). */
TEST(doc_long_comment_kept_whole) {
    char want[2048];
    int w = snprintf(want, sizeof(want), "/* ");
    /* U+6210 is 3 bytes (e6 88 90) and starts at offset 498. */
    while (w < 498) {
        want[w++] = 'A';
    }
    w += snprintf(want + w, sizeof(want) - (size_t)w, "\xe6\x88\x90\xe6\x88\x90");
    for (int i = 0; i < 12; i++) {
        w += snprintf(want + w, sizeof(want) - (size_t)w,
                      "\n * Line %02d of a long doc that keeps going past the cut.", i);
    }
    snprintf(want + w, sizeof(want) - (size_t)w, "\n */");
    char src[4096];
    snprintf(src, sizeof(src), "%s\nvoid compute() {}\n", want);
    CBMFileResult *r = extract(src, CBM_LANG_CPP, "t", "long.cpp");
    ASSERT_NOT_NULL(r);
    const CBMDefinition *d = doc_def(r, "Function", "compute");
    ASSERT_NOT_NULL(d);
    ASSERT_STR_EQ(d->docstring, want);
    cbm_free_result(r);
    PASS();
}

/* tree-sitter lists a comment inside an argument list as a named child; it is
 * not an argument. */
TEST(call_args_skip_comments_between_arguments) {
    static const struct {
        CBMLanguage lang;
        const char *path;
        const char *head;
        const char *tail;
    } cases[] = {{CBM_LANG_CPP, "a.cpp", "void f() {\n", "}\n"},
                 {CBM_LANG_CSHARP, "A.cs", "class A { void F() {\n", "} }\n"}};
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        char src[512];
        snprintf(src, sizeof(src),
                 "%s"
                 "    app.get(/* the orders listing */ \"/orders\", handler);\n"
                 "    new TestCase(\n"
                 "        /*\n"
                 "         * a multi-line note\n"
                 "         */\n"
                 "        \"x\", // trailing\n"
                 "        1);\n"
                 "%s",
                 cases[c].head, cases[c].tail);
        CBMFileResult *r = extract(src, cases[c].lang, "t", cases[c].path);
        ASSERT_NOT_NULL(r);
        int seen = 0;
        for (int i = 0; i < r->calls.count; i++) {
            const CBMCall *call = &r->calls.items[i];
            bool get = strcmp(call->callee_name, "app.get") == 0;
            if (!get && strcmp(call->callee_name, "TestCase") != 0) {
                continue;
            }
            seen++;
            ASSERT_EQ(call->arg_count, 2);
            ASSERT_STR_EQ(call->args[0].expr, get ? "\"/orders\"" : "\"x\"");
            ASSERT_STR_EQ(call->args[1].expr, get ? "handler" : "1");
        }
        ASSERT_EQ(seen, 2);
        cbm_free_result(r);
    }
    PASS();
}

/* A file whose root node has hundreds of thousands of FLAT SIBLINGS hung
 * extraction for over 15 minutes: walk_defs pushed children via index-based
 * ts_node_child(i), which is O(i) per call in tree-sitter — O(n^2) per wide
 * node.
 *
 * Extracts a fixture of n comment lines (flat children under the root, plus
 * sparse real defs so the breadth check cannot pass vacuously). Returns elapsed
 * milliseconds; stores the def count. */
static long extract_wide_flat_ms(int n, int *out_defs) {
    const size_t cap = (size_t)n * 24 + (size_t)8192; /* "// wide filler N\n" <= 24 chars */
    char *src = malloc(cap);
    if (!src) {
        return -1;
    }
    size_t off = 0;
    /* CONSTANT def count (10), independent of n: defs that scale WITH n make
     * the fixture superlinear through the separate per-def sibling-scan cost
     * (O(defs x siblings)) — on windows-CLANG64 ASan that pushed the ratio
     * of LINEAR walk code to 43x. Ten spread-out defs keep the breadth check
     * honest while the sibling-scan term stays 10 x n = linear. */
    const int def_stride = n / 10;
    for (int i = 0; i < n; i++) {
        off += (size_t)snprintf(src + off, cap - off, "// wide filler %d\n", i);
        if (i % def_stride == 0) {
            off += (size_t)snprintf(src + off, cap - off, "int wide_a%d = %d;\n", i, i);
        }
    }
    struct timespec a;
    struct timespec b;
    cbm_clock_gettime(CLOCK_MONOTONIC, &a);
    CBMFileResult *r =
        cbm_extract_file(src, (int)off, CBM_LANG_C, "proj", "wide.c", 0, NULL, NULL);
    cbm_clock_gettime(CLOCK_MONOTONIC, &b);
    free(src);
    if (!r) {
        return -1;
    }
    *out_defs = r->defs.count;
    cbm_free_result(r);
    return (b.tv_sec - a.tv_sec) * 1000L + (b.tv_nsec - a.tv_nsec) / 1000000L;
}

/* Best-of-N. Timing noise only ever ADDS time, so the minimum of a few runs is
 * the cheapest good estimate of the noise-free cost. A single sample at each
 * size made the RATIO carry the noise of BOTH measurements: on a loaded Windows
 * VM this read 184ms -> 9387ms (51x) for code that measures ~20x unloaded, and
 * tripped a bound calibrated for exactly that linear case.
 *
 * Deliberately NOT solved by raising WF_RATIO_MAX: the bound sits where it does
 * because linear (~20x) and quadratic (~128x) are each >=2x away from it, so
 * inflating it moves the test toward the very signal it exists to catch. This
 * keeps the threshold and removes the variance instead. */
static long extract_wide_flat_ms_best_of(int n, int reps, int *out_defs) {
    long best = -1;
    for (int i = 0; i < reps; i++) {
        int defs = 0;
        long ms = extract_wide_flat_ms(n, &defs);
        if (ms < 0) {
            return ms;
        }
        if (best < 0 || ms < best) {
            best = ms;
            *out_defs = defs;
        }
    }
    return best;
}

TEST(extract_wide_flat_file_is_linear) {
    /* SCALING-RATIO guard: assert the COMPLEXITY CLASS, not a wall-clock
     * bound. Index-based ts_node_child(i) child loops are O(i) per call —
     * quadratic per wide node — and hung a 580k-sibling file for hours
     * (ms-typescript reallyLargeFile.ts). An absolute time bound conflates
     * machine speed with complexity: the gcc-13-ARM ASan CI leg runs this
     * extraction ~200x slower than clang at the SAME (measured perfectly
     * linear: 27.1s/54.2s/108.3s for 50k/100k/200k) complexity, and flunked
     * a 30s bound on linear code. Growing the input 4x must grow the time
     * ~4x when linear and ~16x when quadratic; the 10x bound splits those
     * decisively on every toolchain. The 120ms floor keeps clock noise from
     * mattering on fast machines. */
    /* Growth and bound CALIBRATED FROM MEASUREMENT, not models. The ASan
     * test build carries a large LINEAR per-line baseline (~31us/line on
     * clang-macOS, ~540us/line on gcc-13-ARM) that dilutes small-growth
     * ratios: at 8x growth the measured quadratic ratio was 22.4 — a 24x
     * bound false-passed the known-quadratic pre-merge walk. At 20x growth
     * the measured ratios are ~20x for linear code (both toolchains) and
     * ~128x for the quadratic walk (clang-macOS) — bound 40 sits >=2x from
     * both. The 120ms floor keeps clock noise irrelevant on fast hosts. */
    enum { WF_SMALL = 20 * 1000, WF_BIG = 400 * 1000, WF_RATIO_MAX = 40, WF_FLOOR_MS = 120 };
    int defs_small = 0;
    int defs_big = 0;
    /* Small is cheap, so sample it more; big dominates runtime, so twice is the
     * affordable compromise that still discards one unlucky sample. */
    long t_small = extract_wide_flat_ms_best_of(WF_SMALL, 3, &defs_small);
    long t_big = extract_wide_flat_ms_best_of(WF_BIG, 2, &defs_big);
    ASSERT_GTE(t_small, 0);
    ASSERT_GTE(t_big, 0);
    /* Anti-vacuous guard: the breadth was actually walked at both sizes. */
    ASSERT_GTE(defs_small, 8);
    ASSERT_GTE(defs_big, 8);
    fprintf(stderr, "  [wide-flat] t(%d)=%ldms t(%d)=%ldms\n", WF_SMALL, t_small, WF_BIG, t_big);
    long base = t_small > WF_FLOOR_MS ? t_small : WF_FLOOR_MS;
    if (t_big > WF_RATIO_MAX * base) {
        char msg[160];
        snprintf(msg, sizeof(msg),
                 "wide-flat scaling 20x input: %ldms -> %ldms (> %dx base %ldms) — "
                 "quadratic child access",
                 t_small, t_big, WF_RATIO_MAX, base);
        FAIL(msg);
    }
    PASS();
}

/* ── Result compaction (cbm_result_compact) ────────────────────────────── */

static const char *COMPACT_SRC = "using System;\n"
                                 "using System.Collections.Generic;\n"
                                 "\n"
                                 "namespace Shop {\n"
                                 "/// <summary>Holds items.</summary>\n"
                                 "public class Store : Base, IStore {\n"
                                 "    private Dictionary<string, int> data;\n"
                                 "\n"
                                 "    /// <summary>Returns items.</summary>\n"
                                 "    [Obsolete(\"use Get\")]\n"
                                 "    public List<string> ListItems(int limit, int offset = 0) {\n"
                                 "        var rows = Fetch(limit, offset);\n"
                                 "        foreach (var r in rows) {\n"
                                 "            Print(r, rows.Count);\n"
                                 "        }\n"
                                 "        if (rows == null) throw new ShopException(\"none\");\n"
                                 "        return rows;\n"
                                 "    }\n"
                                 "\n"
                                 "    public int Get(string key) { return Lookup(data, key); }\n"
                                 "\n"
                                 "    public int Put(string key, int value) {\n"
                                 "        this.data[key] = value;\n"
                                 "        last = key;\n"
                                 "        Print(key, value);\n"
                                 "        return Get(key);\n"
                                 "    }\n"
                                 "}\n"
                                 "}\n";

static bool cmp_str_eq(const char *a, const char *b) {
    if (!a || !b) {
        return a == b;
    }
    return strcmp(a, b) == 0;
}

static bool cmp_list_eq(const char **a, const char **b) {
    if (!a || !b) {
        return a == b;
    }
    int i = 0;
    for (; a[i] && b[i]; i++) {
        if (strcmp(a[i], b[i]) != 0) {
            return false;
        }
    }
    return a[i] == NULL && b[i] == NULL;
}

static size_t arena_capacity(const CBMArena *a) {
    size_t total = 0;
    for (int i = 0; i < a->nblocks; i++) {
        total += a->block_sizes[i];
    }
    return total;
}

/* 0 when both results hold the same records, field by field. */
static int results_equal(const CBMFileResult *x, const CBMFileResult *y) {
    ASSERT_EQ(x->defs.count, y->defs.count);
    for (int i = 0; i < x->defs.count; i++) {
        const CBMDefinition *a = &x->defs.items[i];
        const CBMDefinition *b = &y->defs.items[i];
        ASSERT(cmp_str_eq(a->name, b->name));
        ASSERT(cmp_str_eq(a->qualified_name, b->qualified_name));
        ASSERT(cmp_str_eq(a->label, b->label));
        ASSERT(cmp_str_eq(a->file_path, b->file_path));
        ASSERT(cmp_str_eq(a->signature, b->signature));
        ASSERT(cmp_str_eq(a->return_type, b->return_type));
        ASSERT(cmp_str_eq(a->docstring, b->docstring));
        ASSERT(cmp_str_eq(a->parent_class, b->parent_class));
        ASSERT(cmp_str_eq(a->impl_trait, b->impl_trait));
        ASSERT(cmp_str_eq(a->variants, b->variants));
        ASSERT(cmp_str_eq(a->decl_namespace, b->decl_namespace));
        ASSERT(cmp_list_eq(a->decorators, b->decorators));
        ASSERT(cmp_list_eq(a->base_classes, b->base_classes));
        ASSERT(cmp_list_eq(a->param_names, b->param_names));
        ASSERT(cmp_list_eq(a->param_types, b->param_types));
        ASSERT(cmp_list_eq(a->return_types, b->return_types));
        ASSERT_EQ(a->signature_param_count, b->signature_param_count);
        for (int k = 0; k < a->signature_param_count; k++) {
            ASSERT(cmp_str_eq(a->signature_param_types[k], b->signature_param_types[k]));
        }
        ASSERT_EQ(a->type_facts != NULL, b->type_facts != NULL);
        if (a->type_facts) {
            ASSERT(cmp_str_eq(a->type_facts->type_params, b->type_facts->type_params));
        }
        ASSERT_EQ(a->start_line, b->start_line);
        ASSERT_EQ(a->end_line, b->end_line);
        ASSERT_EQ(a->complexity, b->complexity);
        ASSERT_EQ(a->lines, b->lines);
        ASSERT_EQ(a->is_exported, b->is_exported);
    }
    ASSERT_EQ(x->calls.count, y->calls.count);
    for (int i = 0; i < x->calls.count; i++) {
        const CBMCall *a = &x->calls.items[i];
        const CBMCall *b = &y->calls.items[i];
        ASSERT(cmp_str_eq(a->callee_name, b->callee_name));
        ASSERT(cmp_str_eq(a->enclosing_func_qn, b->enclosing_func_qn));
        ASSERT_EQ(a->arg_count, b->arg_count);
        ASSERT_EQ(a->start_line, b->start_line);
        ASSERT_EQ(a->site_start_byte, b->site_start_byte);
        ASSERT_EQ(a->site_end_byte, b->site_end_byte);
        for (int k = 0; k < a->arg_count; k++) {
            ASSERT(cmp_str_eq(a->args[k].expr, b->args[k].expr));
            ASSERT(cmp_str_eq(a->args[k].value, b->args[k].value));
            ASSERT_EQ(a->args[k].index, b->args[k].index);
        }
    }
    ASSERT_EQ(x->usages.count, y->usages.count);
    for (int i = 0; i < x->usages.count; i++) {
        const CBMUsage *a = &x->usages.items[i];
        const CBMUsage *b = &y->usages.items[i];
        ASSERT(cmp_str_eq(a->ref_name, b->ref_name));
        ASSERT(cmp_str_eq(a->enclosing_func_qn, b->enclosing_func_qn));
        ASSERT_EQ(a->site_start_byte, b->site_start_byte);
        ASSERT_EQ(a->is_member_access, b->is_member_access);
    }
    ASSERT_EQ(x->imports.count, y->imports.count);
    for (int i = 0; i < x->imports.count; i++) {
        ASSERT(cmp_str_eq(x->imports.items[i].local_name, y->imports.items[i].local_name));
        ASSERT(cmp_str_eq(x->imports.items[i].module_path, y->imports.items[i].module_path));
    }
    ASSERT_EQ(x->throws.count, y->throws.count);
    for (int i = 0; i < x->throws.count; i++) {
        const CBMThrow *a = &x->throws.items[i];
        const CBMThrow *b = &y->throws.items[i];
        ASSERT(cmp_str_eq(a->exception_name, b->exception_name));
        ASSERT(cmp_str_eq(a->enclosing_func_qn, b->enclosing_func_qn));
    }
    ASSERT_EQ(x->rw.count, y->rw.count);
    for (int i = 0; i < x->rw.count; i++) {
        ASSERT(cmp_str_eq(x->rw.items[i].var_name, y->rw.items[i].var_name));
        ASSERT_EQ(x->rw.items[i].is_write, y->rw.items[i].is_write);
    }
    ASSERT_EQ(x->impl_traits.count, y->impl_traits.count);
    for (int i = 0; i < x->impl_traits.count; i++) {
        const CBMImplTrait *a = &x->impl_traits.items[i];
        const CBMImplTrait *b = &y->impl_traits.items[i];
        ASSERT(cmp_str_eq(a->trait_name, b->trait_name));
        ASSERT(cmp_str_eq(a->struct_name, b->struct_name));
        ASSERT(cmp_str_eq(a->struct_qn, b->struct_qn));
    }
    ASSERT_EQ(x->resolved_calls.count, y->resolved_calls.count);
    for (int i = 0; i < x->resolved_calls.count; i++) {
        const CBMResolvedCall *a = &x->resolved_calls.items[i];
        const CBMResolvedCall *b = &y->resolved_calls.items[i];
        ASSERT(cmp_str_eq(a->caller_qn, b->caller_qn));
        ASSERT(cmp_str_eq(a->callee_qn, b->callee_qn));
        ASSERT(cmp_str_eq(a->strategy, b->strategy));
    }
    ASSERT(cmp_str_eq(x->module_qn, y->module_qn));
    ASSERT(cmp_str_eq(x->namespace_name, y->namespace_name));
    ASSERT(cmp_list_eq(x->included_files, y->included_files));
    ASSERT(cmp_str_eq(x->error_ranges, y->error_ranges));
    ASSERT(cmp_str_eq(x->module_doc, y->module_doc));
    return 0;
}

/* Sources that fill the fields the C# one leaves empty: template facts, variants
 * and error ranges (C++), impl relations and inner docs (Rust). */
static const struct {
    const char *src;
    CBMLanguage lang;
    const char *path;
} COMPACT_MORE[] = {
    {"#if A\nint pick(int a) { return a; }\n#else\nint pick(int a) { return 1; }\n#endif\n"
     "template <typename T> struct Box { T v; T get() const { return v; } };\n"
     "int broken(int a) {\n    int x = ;\n    return pick(a);\n}\n",
     CBM_LANG_CPP, "box.cpp"},
    {"//! Shapes.\nuse std::fmt;\npub struct P { x: i32 }\nimpl fmt::Display for P {\n"
     "    fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result { write(f, self.x) }\n}\n",
     CBM_LANG_RUST, "p.rs"},
};
enum { COMPACT_MORE_COUNT = sizeof(COMPACT_MORE) / sizeof(COMPACT_MORE[0]) };

TEST(extract_compact_keeps_every_field_and_shrinks_the_arena) {
    CBMFileResult *r = extract(COMPACT_SRC, CBM_LANG_CSHARP, "t", "Store.cs");
    CBMFileResult *ref = extract(COMPACT_SRC, CBM_LANG_CSHARP, "t", "Store.cs");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(ref);
    ASSERT_FALSE(r->has_error);
    ASSERT_GTE(r->defs.count, 5); /* Store, data, ListItems, Get, Put */
    ASSERT_GTE(r->calls.count, 5);
    ASSERT_GTE(r->usages.count, 1);
    ASSERT_EQ(r->imports.count, 2);
    ASSERT_GTE(r->throws.count, 1);
    ASSERT_GTE(r->rw.count, 1);
    ASSERT_GTE(r->resolved_calls.count, 1);
    ASSERT_NOT_NULL(r->namespace_name);

    size_t used_before = cbm_arena_total(&r->arena);
    size_t cap_before = arena_capacity(&r->arena);
    cbm_result_compact(r);

    /* One exact block: capacity == bytes used, no dead headroom. */
    ASSERT_EQ(r->arena.nblocks, 1);
    ASSERT_EQ(arena_capacity(&r->arena), cbm_arena_total(&r->arena));
    ASSERT(cbm_arena_total(&r->arena) < used_before);
    ASSERT(arena_capacity(&r->arena) < cap_before);
    ASSERT_EQ(r->defs.cap, r->defs.count);
    ASSERT_EQ(r->calls.cap, r->calls.count);
    ASSERT_EQ(r->usages.cap, r->usages.count);

    /* Every field survives, by value. */
    ASSERT_EQ(results_equal(r, ref), 0);

    /* Interned by content: two records with the same enclosing QN share one
     * copy after compaction. */
    bool shared = false;
    for (int i = 0; i < r->calls.count && !shared; i++) {
        for (int j = i + 1; j < r->calls.count && !shared; j++) {
            shared = r->calls.items[i].enclosing_func_qn == r->calls.items[j].enclosing_func_qn;
        }
    }
    ASSERT(shared);

    /* The arena stays usable for the cross-file pass: growth restarts at the
     * small append block, never at twice the compact block (see
     * CBM_ARENA_APPEND_BLOCK). */
    char *later = cbm_arena_strdup(&r->arena, "appended after compaction");
    ASSERT_NOT_NULL(later);
    ASSERT_EQ(r->arena.nblocks, 2);
    ASSERT_EQ(r->arena.block_sizes[1], CBM_ARENA_APPEND_BLOCK);

    cbm_free_result(r);
    cbm_free_result(ref);

    for (int i = 0; i < COMPACT_MORE_COUNT; i++) {
        r = extract(COMPACT_MORE[i].src, COMPACT_MORE[i].lang, "t", COMPACT_MORE[i].path);
        ref = extract(COMPACT_MORE[i].src, COMPACT_MORE[i].lang, "t", COMPACT_MORE[i].path);
        ASSERT_NOT_NULL(r);
        ASSERT_NOT_NULL(ref);
        if (COMPACT_MORE[i].lang == CBM_LANG_CPP) {
            ASSERT_NOT_NULL(r->error_ranges);
        } else {
            ASSERT_EQ(r->impl_traits.count, 1);
            ASSERT_NOT_NULL(r->module_doc);
        }
        cbm_result_compact(r);
        ASSERT_EQ(r->arena.nblocks, 1);
        ASSERT_EQ(results_equal(r, ref), 0);
        cbm_free_result(r);
        cbm_free_result(ref);
    }
    PASS();
}

TEST(extract_compact_is_idempotent_and_survives_empty_results) {
    CBMFileResult *r = extract(COMPACT_SRC, CBM_LANG_CSHARP, "t", "Store.cs");
    ASSERT_NOT_NULL(r);
    cbm_result_compact(r);
    size_t once = cbm_arena_total(&r->arena);
    int defs = r->defs.count;
    cbm_result_compact(r);
    ASSERT_EQ(cbm_arena_total(&r->arena), once);
    ASSERT_EQ(r->defs.count, defs);
    ASSERT_EQ(r->arena.nblocks, 1);
    cbm_free_result(r);

    CBMFileResult *empty = extract("", CBM_LANG_CPP, "t", "empty.cpp");
    ASSERT_NOT_NULL(empty);
    cbm_result_compact(empty);
    ASSERT_EQ(empty->defs.count, 1); /* the Module */
    ASSERT_EQ(empty->calls.count, 0);
    ASSERT(empty->arena.nblocks >= 1);
    cbm_free_result(empty);

    cbm_result_compact(NULL); /* no-op */
    PASS();
}

/* ── Result spill (result_spill.c): park -> load is a faithful round trip ── */

TEST(extract_spill_round_trip_keeps_every_field) {
    CBMFileResult *r = extract(COMPACT_SRC, CBM_LANG_CSHARP, "t", "Store.cs");
    CBMFileResult *ref = extract(COMPACT_SRC, CBM_LANG_CSHARP, "t", "Store.cs");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(ref);
    cbm_result_compact(r);
    cbm_result_compact(ref);

    char dir[512];
    snprintf(dir, sizeof(dir), "%s/cbm_spill_XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(dir));
    cbm_result_spill_t *sp = cbm_result_spill_open(dir, 2, 3);
    ASSERT_NOT_NULL(sp);
    ASSERT_FALSE(cbm_result_spill_has(sp, 1));

    /* A result that is not compacted (two blocks) is refused, untouched. */
    CBMFileResult *raw = extract(COMPACT_SRC, CBM_LANG_CSHARP, "t", "Raw.cs");
    ASSERT_NOT_NULL(raw);
    if (raw->arena.nblocks > 1) {
        ASSERT_FALSE(cbm_result_spill_park(sp, 0, 2, raw));
        ASSERT_FALSE(cbm_result_spill_has(sp, 2));
    }
    cbm_free_result(raw);

    /* Park frees the in-memory result; the slot is then on disk. Each
     * precondition is named so a refusal says which one it was. */
    int defs_before = r->defs.count;
    int calls_before = r->calls.count;
    ASSERT_EQ(r->arena.nblocks, 1);
    ASSERT_NOT_NULL(r->cached_tree); /* the extraction helper keeps the tree: park drops it */
    ASSERT_TRUE(cbm_result_spill_park(sp, 1, 1, r));
    r = NULL;
    ASSERT_TRUE(cbm_result_spill_has(sp, 1));
    int peek_defs = -1;
    int peek_impls = -1;
    cbm_result_spill_peek_counts(sp, 1, &peek_defs, &peek_impls);
    ASSERT_EQ(peek_defs, defs_before);
    ASSERT_EQ(peek_impls, 0);

    CBMFileResult *back = cbm_result_spill_load(sp, 1);
    ASSERT_NOT_NULL(back);
    ASSERT_NULL(back->cached_tree);
    ASSERT_EQ(back->arena.nblocks, 1);
    ASSERT_EQ(back->defs.count, defs_before);
    ASSERT_EQ(back->calls.count, calls_before);
    ASSERT_EQ(results_equal(back, ref), 0);
    ASSERT_STR_EQ(cbm_result_spill_namespace(sp, 1), ref->namespace_name);
    for (int i = 0; i < back->defs.count; i++) {
        const CBMDefinition *a = &back->defs.items[i];
        /* Every pointer now lives in the loaded block, none in the old one. */
        const char *lo = back->arena.blocks[0];
        const char *hi = lo + back->arena.used;
        ASSERT(a->name >= lo && a->name < hi);
        ASSERT(a->qualified_name >= lo && a->qualified_name < hi);
    }
    /* Loading twice yields two independent copies. */
    CBMFileResult *again = cbm_result_spill_load(sp, 1);
    ASSERT_NOT_NULL(again);
    ASSERT(again->arena.blocks[0] != back->arena.blocks[0]);
    ASSERT_EQ(again->defs.count, defs_before);
    int64_t parked = 0;
    int64_t bytes = 0;
    int64_t loads = 0;
    cbm_result_spill_stats(sp, &parked, &bytes, &loads);
    ASSERT_EQ(parked, 1);
    ASSERT(bytes > 0);
    ASSERT_EQ(loads, 2);

    /* Results with template facts and with impl relations, through the same store. */
    for (int i = 0; i < COMPACT_MORE_COUNT; i++) {
        CBMFileResult *more =
            extract(COMPACT_MORE[i].src, COMPACT_MORE[i].lang, "t", COMPACT_MORE[i].path);
        CBMFileResult *more_ref =
            extract(COMPACT_MORE[i].src, COMPACT_MORE[i].lang, "t", COMPACT_MORE[i].path);
        ASSERT_NOT_NULL(more);
        ASSERT_NOT_NULL(more_ref);
        int slot = i == 0 ? 0 : 2;
        cbm_result_compact(more);
        ASSERT_TRUE(cbm_result_spill_park(sp, 0, slot, more));
        CBMFileResult *more_back = cbm_result_spill_load(sp, slot);
        ASSERT_NOT_NULL(more_back);
        ASSERT_EQ(results_equal(more_back, more_ref), 0);
        cbm_free_result(more_back);
        cbm_free_result(more_ref);
    }

    cbm_free_result(again);
    cbm_free_result(back);
    cbm_free_result(ref);
    cbm_result_spill_close(sp);
    cbm_rmdir(dir);
    PASS();
}

/* ── A skipped file gets no LSP walk, per-file or cross-file ── */

/* CBM_TEST_LSP_SKIP_ON names the file: the result carries lsp_skipped, the
 * per-file LSP walk did not run (no LSP-resolved calls), and the shared
 * cross-file dispatcher returns without touching it. The unified extractor
 * definitions are still there. Nothing in production sets lsp_skipped from a
 * clock any more — this pins what the flag DOES, which is what the cross-file
 * dispatcher and the per-file walks both have to honour. */
TEST(extract_lsp_skipped_file_gets_no_walk) {
    cbm_setenv("CBM_TEST_LSP_SKIP_ON", "budget_share.cs", 1);
    CBMFileResult *skipped = extract(COMPACT_SRC, CBM_LANG_CSHARP, "t", "budget_share.cs");
    cbm_unsetenv("CBM_TEST_LSP_SKIP_ON");
    CBMFileResult *walked = extract(COMPACT_SRC, CBM_LANG_CSHARP, "t", "walked.cs");
    ASSERT_NOT_NULL(skipped);
    ASSERT_NOT_NULL(walked);
    ASSERT_TRUE(skipped->lsp_skipped);
    ASSERT_FALSE(walked->lsp_skipped);
    ASSERT_GT(skipped->defs.count, 0);                      /* the unified extractor still ran */
    ASSERT_TRUE(skipped->defs.count <= walked->defs.count); /* the LSP walk adds its own defs */
    ASSERT_EQ(skipped->resolved_calls.count, 0);

    /* The dispatcher is the one gate for every language and both drivers. */
    int calls_before = skipped->calls.count;
    cbm_pxc_dispatch_file(CBM_LANG_CSHARP, skipped, COMPACT_SRC, (int)strlen(COMPACT_SRC),
                          "budget_share.cs", "t", NULL, NULL, NULL, 0, NULL, NULL, 0, NULL, NULL);
    ASSERT_EQ(skipped->calls.count, calls_before);
    ASSERT_EQ(skipped->resolved_calls.count, 0);

    cbm_free_result(skipped);
    cbm_free_result(walked);
    PASS();
}

/* CBM_TEST_WALK_BUDGET_NODES stops the unified walk after that many nodes: the
 * result is walk_truncated, therefore lsp_skipped, and the definitions the walk
 * had not reached are the only loss. There is no budget by default (see
 * CBM_WALK_MAX_NODES_DEFAULT), so this drives the same node counter an operator
 * would set with CBM_WALK_MAX_NODES rather than a mechanism of its own. */
TEST(extract_walk_truncated_when_a_node_budget_is_set) {
    cbm_setenv("CBM_TEST_WALK_BUDGET_NODES", "8", 1);
    CBMFileResult *cut = extract(COMPACT_SRC, CBM_LANG_CSHARP, "t", "walk_budget.cs");
    cbm_unsetenv("CBM_TEST_WALK_BUDGET_NODES");
    CBMFileResult *full = extract(COMPACT_SRC, CBM_LANG_CSHARP, "t", "walk_full.cs");
    ASSERT_NOT_NULL(cut);
    ASSERT_NOT_NULL(full);
    ASSERT_TRUE(cut->walk_truncated);
    ASSERT_TRUE(cut->lsp_skipped);
    ASSERT_FALSE(full->walk_truncated);
    ASSERT_TRUE(cut->usages.count <= full->usages.count);
    ASSERT_TRUE(cut->calls.count <= full->calls.count);
    cbm_free_result(cut);
    cbm_free_result(full);
    PASS();
}

/* The low-disk guard, pinned through the free-space seam rather than the host
 * disk: one byte under the floor refuses (spilling onto a nearly full disk is
 * a worse failure than the memory pressure it relieves), the floor itself
 * opens. The runner pins ample space everywhere else; restored before asserts. */
TEST(extract_spill_refuses_below_the_free_disk_floor) {
    char dir[512];
    snprintf(dir, sizeof(dir), "%s/cbm_spill_XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(dir));

    size_t floor_bytes = cbm_result_spill_free_floor_bytes_for_tests();
    size_t saved = cbm_result_spill_pin_free_bytes_for_tests(floor_bytes - 1);
    cbm_result_spill_t *below = cbm_result_spill_open(dir, 1, 1);
    (void)cbm_result_spill_pin_free_bytes_for_tests(floor_bytes);
    cbm_result_spill_t *at = cbm_result_spill_open(dir, 1, 1);
    (void)cbm_result_spill_pin_free_bytes_for_tests(saved);

    bool refused = below == NULL;
    bool opened = at != NULL;
    cbm_result_spill_close(below);
    cbm_result_spill_close(at);
    char spill_sub[600];
    snprintf(spill_sub, sizeof(spill_sub), "%s/spill", dir);
    cbm_rmdir(spill_sub);
    cbm_rmdir(dir);

    ASSERT_EQ(floor_bytes, (size_t)10 * 1024 * 1024 * 1024);
    ASSERT_TRUE(refused);
    ASSERT_TRUE(opened);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════
 * Deep nesting: the syntax-tree walkers must not spend stack per level
 *
 * Extraction runs on pipeline worker threads whose stack is
 * CBM_WORKER_STACK_SIZE (src/pipeline/worker_pool.h), not on the test runner's
 * main thread, whose size depends on the platform and its rlimit. Each probe
 * below therefore runs cbm_extract_file on a thread of exactly that size, so
 * a walker that recurses once per nesting level runs out of stack at the
 * depth it would in the pipeline. An overflow is a visible crash of the test
 * runner. A probe returns 0 when every expectation held and prints what did
 * not.
 *
 * DEEP_NEST_LEVELS: a walker frame holds at least its saved frame pointer and
 * return address plus the 32-byte TSNode it passes down, 48 bytes, so 200,000
 * frames need 9.6 MB — past the 8 MB worker stack even at that floor;
 * measured frames are larger and the sanitizer build adds red zones. The
 * parser is not the limit: tree-sitter keeps the nesting on its heap parse
 * stack and its node and cursor helpers are iterative, so the depth is the
 * walker's problem alone. The fixtures nest parentheses, which copy no text
 * per level (a nested call copies its argument text at every level).
 * ═══════════════════════════════════════════════════════════════════ */

enum { DEEP_NEST_LEVELS = 200000 };

typedef int (*deep_probe_fn)(void);

typedef struct {
    deep_probe_fn fn;
    int rc;
} deep_probe_job_t;

static void *deep_probe_thread_main(void *arg) {
    deep_probe_job_t *job = (deep_probe_job_t *)arg;
    job->rc = job->fn();
    return NULL;
}

/* 0 when the probe passed, its own code otherwise, 2 if no thread came up. */
static int deep_probe_on_worker_stack(deep_probe_fn fn) {
    deep_probe_job_t job = {fn, 3};
    cbm_thread_t thread;
    if (cbm_thread_create(&thread, CBM_WORKER_STACK_SIZE, deep_probe_thread_main, &job) != 0) {
        return 2;
    }
    (void)cbm_thread_join(&thread);
    return job.rc;
}

/* head, `levels` times '(', core, `levels` times ')', tail. *core_at receives
 * the byte offset of core. */
static char *build_nested_source(const char *head, const char *core, const char *tail, int levels,
                                 uint32_t *core_at) {
    size_t head_len = strlen(head);
    size_t core_len = strlen(core);
    size_t tail_len = strlen(tail);
    char *src = malloc(head_len + core_len + tail_len + 2 * (size_t)levels + 1);
    if (!src) {
        return NULL;
    }
    char *w = src;
    memcpy(w, head, head_len);
    w += head_len;
    memset(w, '(', (size_t)levels);
    w += levels;
    *core_at = (uint32_t)(w - src);
    memcpy(w, core, core_len);
    w += core_len;
    memset(w, ')', (size_t)levels);
    w += levels;
    memcpy(w, tail, tail_len + 1);
    return src;
}

/* A call at the bottom of a parenthesis nest, in every language. Expected: the
 * one call, at its exact bytes, from the function that makes it, and the
 * definition after the nest intact, in a cleanly parsed file. */
static int deep_parentheses_probe(void) {
    static const struct {
        CBMLanguage lang;
        const char *path;
        const char *head;
        const char *tail;
        const char *caller_qn;
        const char *after_label;
    } cases[] = {
        {CBM_LANG_C, "deep.c", "int f(int a);\nint g(void) { return ",
         "; }\nint after(void) { return 1; }\n", "t.deep.g", "Function"},
        {CBM_LANG_CPP, "deep.cpp", "int f(int a);\nint g() { return ",
         "; }\nint after() { return 1; }\n", "t.deep.g", "Function"},
        {CBM_LANG_CSHARP, "deep.cs", "class A { int f(int a) { return a; }\nint g() { return ",
         "; }\nint after() { return 1; } }\n", "t.deep.A.g", "Method"},
        {CBM_LANG_RUST, "deep.rs", "fn f(a: i32) -> i32 { a }\nfn g() -> i32 { ",
         " }\nfn after() -> i32 { 1 }\n", "t.deep.g", "Function"},
    };
    int rc = 0;
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        uint32_t call_at = 0;
        char *src =
            build_nested_source(cases[c].head, "f(1)", cases[c].tail, DEEP_NEST_LEVELS, &call_at);
        if (!src) {
            return 4;
        }
        CBMFileResult *r = extract(src, cases[c].lang, "t", cases[c].path);
        free(src);
        if (!r || r->has_error || r->parse_incomplete) {
            printf("    %s: extraction failed or the parse was not clean\n", cases[c].path);
            rc = 1;
        } else {
            int calls = 0;
            for (int i = 0; i < r->calls.count; i++) {
                const CBMCall *call = &r->calls.items[i];
                if (strcmp(call->callee_name, "f") != 0) {
                    continue;
                }
                calls++;
                if (call->site_start_byte != call_at || call->site_end_byte != call_at + 4 ||
                    strcmp(call->enclosing_func_qn, cases[c].caller_qn) != 0) {
                    printf("    %s: call at %u-%u from %s, expected %u-%u from %s\n",
                           cases[c].path, call->site_start_byte, call->site_end_byte,
                           call->enclosing_func_qn, call_at, call_at + 4, cases[c].caller_qn);
                    rc = 1;
                }
            }
            if (calls != 1 || !has_def(r, cases[c].after_label, "after")) {
                printf("    %s: %d calls of f, expected 1; after=%d\n", cases[c].path, calls,
                       has_def(r, cases[c].after_label, "after"));
                rc = 1;
            }
        }
        if (r) {
            cbm_free_result(r);
        }
    }
    return rc;
}

TEST(extract_deep_parentheses_complete) {
    ASSERT_EQ(deep_probe_on_worker_stack(deep_parentheses_probe), 0);
    PASS();
}

/* One invalid token at the bottom of DEEP_NEST_LEVELS parentheses. Every
 * enclosing parenthesized_expression then carries ts_node_has_error without
 * being an ERROR node, which is the chain cbm_collect_error_regions (cbm.c)
 * descends: it steps into a child that contains an error and stops at the
 * top-most ERROR or MISSING node. Nested ERROR nodes would not do — the walk
 * never enters an ERROR subtree, so they cost it one level. Expected: one
 * region, on the line of the nest only, with the neighbouring definitions
 * intact and the file still usable. */
static int deep_error_regions_probe(void) {
    uint32_t core_at = 0;
    char *src = build_nested_source("fn ok() -> i32 { 1 }\nconst X: i32 = ", "1 2",
                                    ";\nfn ok2() -> i32 { 1 }\n", DEEP_NEST_LEVELS, &core_at);
    if (!src) {
        return 4;
    }
    CBMFileResult *r = extract(src, CBM_LANG_RUST, "t", "deep_error.rs");
    int rc = 0;
    if (!r) {
        printf("    deep error regions: extraction failed\n");
        rc = 1;
    } else {
        if (!r->parse_incomplete || r->error_region_count != 1 || !r->error_ranges ||
            strcmp(r->error_ranges, "2-2") != 0) {
            printf("    deep error regions: incomplete=%d count=%d ranges=%s, expected one "
                   "region 2-2\n",
                   r->parse_incomplete ? 1 : 0, r->error_region_count,
                   r->error_ranges ? r->error_ranges : "(none)");
            rc = 1;
        }
        if (r->parse_unusable) {
            printf("    deep error regions: one line of three must not make the file unusable\n");
            rc = 1;
        }
        if (!has_def(r, "Function", "ok") || !has_def(r, "Function", "ok2")) {
            printf("    deep error regions: a definition next to the nest was lost\n");
            rc = 1;
        }
        cbm_free_result(r);
    }
    free(src);
    return rc;
}

TEST(extract_deep_error_regions_complete) {
    ASSERT_EQ(deep_probe_on_worker_stack(deep_error_regions_probe), 0);
    PASS();
}

/* `F(((...(obj.Handler)...)))`: a method group under ARGUMENT_WRAPPERS
 * parentheses is still a callable-value candidate, and its site is the method's
 * own name, as in the bare form. */
enum { ARGUMENT_WRAPPERS = 2000 };

TEST(extract_deep_argument_nesting_keeps_the_candidate_site) {
    const int levels[] = {ARGUMENT_WRAPPERS, 0};
    const uint32_t name_at = (uint32_t)strlen("obj.");
    const uint32_t name_len = (uint32_t)strlen("Handler");
    for (size_t l = 0; l < sizeof(levels) / sizeof(levels[0]); l++) {
        uint32_t core_at = 0;
        char *src = build_nested_source("class A { void M() { F(", "obj.Handler", "); } }\n",
                                        levels[l], &core_at);
        ASSERT_NOT_NULL(src);
        CBMFileResult *r = extract(src, CBM_LANG_CSHARP, "t", "arg.cs");
        free(src);
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->parse_incomplete);
        int seen = 0;
        for (int i = 0; i < r->usages.count; i++) {
            const CBMUsage *u = &r->usages.items[i];
            if (strcmp(u->ref_name, "Handler") != 0) {
                continue;
            }
            seen++;
            ASSERT_TRUE(u->may_be_call_reference);
            ASSERT_EQ(u->site_start_byte, core_at + name_at);
            ASSERT_EQ(u->site_end_byte, core_at + name_at + name_len);
        }
        ASSERT_EQ(seen, 1);
        cbm_free_result(r);
    }
    PASS();
}

/* #1527: the call-context metrics find each call's innermost enclosing
 * Function/Method with a line sweep instead of scanning every def per call.
 * The sweep must give the scan's exact answer -- smallest span, ties to the
 * lowest def index -- on nested, overlapping, same-line, malformed
 * (end < start) and unnamed/non-callable ranges. Fixed-seed generator:
 * deterministic, many shapes. */
static uint32_t enc_rand(uint32_t *state) {
    *state = (*state * 1103515245u) + 12345u;
    return (*state >> 16) & 0x7fffu;
}

TEST(extract_enclosing_sweep_matches_scan_issue1527) {
    static const char *const labels[] = {"Function", "Method", "Class", "Variable"};
    uint32_t seed = 1527;
    for (int round = 0; round < 40; round++) {
        CBMArena a;
        cbm_arena_init(&a);
        CBMFileResult r;
        memset(&r, 0, sizeof(r));
        int ndefs = round == 0 ? 0 : (int)(enc_rand(&seed) % 300);
        int ncalls = (int)(enc_rand(&seed) % 1500) + 1;
        int max_line = (int)(enc_rand(&seed) % 400) + 5;
        for (int i = 0; i < ndefs; i++) {
            CBMDefinition d;
            memset(&d, 0, sizeof(d));
            d.name = (enc_rand(&seed) % 10) == 0 ? NULL : "f";
            d.label = labels[enc_rand(&seed) % 4];
            d.start_line = 1 + (enc_rand(&seed) % (uint32_t)max_line);
            int len = (int)(enc_rand(&seed) % 60) - 3; /* a few malformed end < start */
            d.end_line = (uint32_t)((int)d.start_line + len > 0 ? (int)d.start_line + len : 0);
            cbm_defs_push(&r.defs, &a, d);
        }
        for (int i = 0; i < ncalls; i++) {
            CBMCall c;
            memset(&c, 0, sizeof(c));
            c.callee_name = "g";
            c.start_line = (int)(enc_rand(&seed) % (uint32_t)(max_line + 10)) - 2;
            cbm_calls_push(&r.calls, &a, c);
        }
        ASSERT_EQ(cbm_test_enclosing_sweep_mismatches(&r), 0);
        cbm_arena_destroy(&a);
    }
    PASS();
}

SUITE(extraction) {
    cbm_init();
    RUN_TEST(extract_c_macro_hidden_call_survives_preprocessed_pass_issue2010);
    RUN_TEST(extract_c_macros_issue375);
    RUN_TEST(extract_cpp_inc_linkage_and_callback);
    RUN_TEST(extract_cpp_namespace_alias_call_is_named_by_its_target);
    RUN_TEST(extract_cpp_macros_issue375);
    RUN_TEST(extract_cpp_functionlike_macro_type_arg_no_false_parse_partial_issue1071);
    RUN_TEST(extract_cpp_real_in_body_error_still_flagged_issue1071);
    RUN_TEST(extract_cpp_crlf_string_splice_keeps_later_functions_issue1546);
    RUN_TEST(extract_c_family_crlf_string_splice_parses_clean_issue1546);
    RUN_TEST(extract_c_crlf_splices_in_macro_comment_and_string_issue1546);
    RUN_TEST(macro_check_reads_no_source_for_regions_outside_functions_issue1735);
    RUN_TEST(macro_check_locates_lines_with_one_table_issue1735);
    RUN_TEST(class_field_is_one_field_not_also_a_variable);
    RUN_TEST(traversal_stack_not_in_result_arena_issue2010);
    RUN_TEST(csharp_class);
    RUN_TEST(csharp_interface);
    RUN_TEST(csharp_extension_block_members);
    RUN_TEST(csharp_constructor_of_type_named_extension);
    RUN_TEST(csharp_constructor_of_escaped_type_named_extension);
    RUN_TEST(csharp_extension_block_conditional_members);
    RUN_TEST(rust_function);
    RUN_TEST(rust_struct);
    RUN_TEST(c_function);
    RUN_TEST(c_struct);
    RUN_TEST(extract_c_anonymous_typedef_aggregate_is_named_by_its_typedef);
    RUN_TEST(extract_c_anonymous_typedef_aggregate_is_one_def);
    RUN_TEST(extract_c_function_pointer_member_is_a_field);
    RUN_TEST(csharp_method_return_type);
    RUN_TEST(csharp_is_exported_from_access_keywords);
    RUN_TEST(rust_impl_method_return_type);
    RUN_TEST(extract_c_member_declarators_name_and_type);
    RUN_TEST(c_function_return_type_preserves_pointer_and_qualifier);
    RUN_TEST(c_function_return_type_plain_unchanged);
    RUN_TEST(cpp_class);
    RUN_TEST(cpp_method_return_type_preserves_pointer_and_qualifier);
    RUN_TEST(member_iter_conditional_depth_past_16);
    RUN_TEST(rust_enum);
    RUN_TEST(cpp_function);
    RUN_TEST(cpp_gtest_same_name_collision_issue1266);
    RUN_TEST(cpp_gtest_f_unique_name_issue1266);
    RUN_TEST(cpp_gtest_body_caller_is_test_node);
    RUN_TEST(cpp_gtest_preprocessed_view_names_the_raw_test);
    RUN_TEST(cpp_gtest_preprocessed_view_one_line_pair);
    RUN_TEST(cpp_gtest_preprocessed_view_lookup_growth);
    RUN_TEST(cpp_out_of_line_method_issue428);
    RUN_TEST(c_caller_attribution);
    RUN_TEST(cpp_out_of_line_method_caller_attribution);
    RUN_TEST(cpp_out_of_line_ctor_dtor_caller_attribution);
    RUN_TEST(cpp_template_out_of_line_method_is_a_method_of_its_class);
    RUN_TEST(cpp_partial_specialization_out_of_line_method_belongs_to_its_specialization);
    RUN_TEST(cpp_variadic_and_template_template_class_methods_belong_to_the_class);
    RUN_TEST(cpp_namespace_qualified_definition_stays_a_function);
    RUN_TEST(cpp_macro_before_a_scoped_return_type_keeps_a_function);
    RUN_TEST(cpp_nested_and_namespaced_out_of_line_methods_belong_to_their_class);
    RUN_TEST(cpp_namespace_opened_after_many_sibling_blocks_stays_a_function);
    RUN_TEST(defs_push_cuts_multiline_names);
    RUN_TEST(rust_imports);
    RUN_TEST(c_imports);
    RUN_TEST(c_imports_inside_preprocessor_blocks);
    RUN_TEST(walk_defs_wide_file_extracts_every_definition);
    RUN_TEST(complexity_wide_body_exceeds_old_stack_cap);
    RUN_TEST(walk_defs_no_truncation_over_4096_issue668);
    RUN_TEST(complexity_nested_loops_and_branches);
    RUN_TEST(complexity_linear_scan_and_alloc_in_loop);
    RUN_TEST(complexity_recursion_in_loop_and_guarded);
    RUN_TEST(complexity_receiver_decides_recursion_issue599);
    RUN_TEST(complexity_access_depth_and_params);
    RUN_TEST(extract_rust_generic_impl_call_scope_matches_def);
    RUN_TEST(extract_rust_generic_call_callee_matches_plain_call);
    RUN_TEST(extract_rust_multiline_generic_member_chain_every_site);
    RUN_TEST(extract_c_ifdef_split_brace_fn_recovered_issue961);
    RUN_TEST(extract_cpp_preproc_signature_gap_issue946);
    RUN_TEST(extract_cpp_preproc_macro_generated_callable_skipped_issue949);
    RUN_TEST(extract_c_ifdef_split_brace_after_include_remapped_issue949);
    RUN_TEST(extract_c_clean_file_no_recovery_duplicates_issue961);
    RUN_TEST(extract_cpp_template_specialization_preprocessed_qn_single_spelling);
    RUN_TEST(extract_c_misnested_raw_struct_replaced_by_flat_copy);
    RUN_TEST(extract_cpp_preprocessed_rescue_skips_raw_def_on_same_line);
    RUN_TEST(extract_cpp_rescue_keeps_expanded_class_when_raw_qn_is_taken);
    RUN_TEST(extract_cpp_export_macro_class_recovery_issue1989);
    RUN_TEST(extract_cpp_export_macro_struct_recovery_issue1989);
    RUN_TEST(extract_cpp_export_macro_enum_recovery_issue1989);
    RUN_TEST(extract_cpp_export_macro_free_function_recovery_issue1989);
    RUN_TEST(extract_cpp_export_macro_inline_method_recovery_issue1989);
    RUN_TEST(extract_cpp_export_macro_negative_control_ordinary_caps_issue1989);
    RUN_TEST(extract_c_export_macro_recovery_issue1989);
    RUN_TEST(extract_cpp_macro_prefixed_function_names_c1);
    RUN_TEST(extract_cpp_macro_prefixed_lsp_caller_c1);
    RUN_TEST(extract_c_macro_prefixed_function_name_c1);
    RUN_TEST(extract_c_tag_reference_is_not_a_definition_c1);
    RUN_TEST(extract_c_struct_head_in_error_region_recovered_c1);
    RUN_TEST(extract_c_keyword_is_never_a_function_name_c1);
    RUN_TEST(extract_c_function_lost_to_split_branches_restored_c1);
    RUN_TEST(extract_c_typedef_names_are_definitions_c1);
    RUN_TEST(extract_c_macro_qn_is_fenced_c1);
    RUN_TEST(extract_c_enumerators_are_flat_c1);
    RUN_TEST(extract_cpp_enum_scoping_c1);
    RUN_TEST(extract_c_enum_inside_struct_is_file_scope_c1);
    RUN_TEST(extract_cpp_enum_inside_class_keeps_class_scope_c1);
    RUN_TEST(extract_c_enum_macro_wrapped_list_c1);
    RUN_TEST(extract_c_variants_lists_same_file_duplicates_c1);
    RUN_TEST(extract_variants_only_in_c_preprocessor_languages_c1);
    RUN_TEST(field_named_like_method_is_fenced);
    RUN_TEST(extract_nul_byte_in_string_parses_cleanly);
    RUN_TEST(extract_cpp_export_macro_overlong_candidate_safe_issue1989);
    RUN_TEST(extract_cpp_export_macro_comment_string_budget_issue1989);
    RUN_TEST(extract_cpp_export_macro_candidate_cap_issue1989);
    RUN_TEST(extract_cpp_export_macro_spliced_comment_budget_issue1989);
    RUN_TEST(extract_cpp_export_macro_raw_string_issue1989);
    RUN_TEST(extract_cpp_export_macro_raw_string_delimited_issue1989);
    RUN_TEST(extract_cpp_export_macro_suffix_variants_issue1989);
    RUN_TEST(extract_cpp_export_macro_explicit_define_priority_issue1989);
    RUN_TEST(extract_cpp_export_macro_collector_raw_string_contract_issue1989);
    RUN_TEST(extract_cpp_export_macro_collector_raw_string_delim_contract_issue1989);
    RUN_TEST(extract_cpp_export_macro_collector_raw_string_quote_delim_issue1989);
    RUN_TEST(extract_cpp_export_macro_collector_raw_string_unterminated_issue1989);
    RUN_TEST(extract_cpp_macro_wrapped_declarator_names_def_issue946);
    RUN_TEST(extract_c_macro_wrapped_declarator_controls_issue946);
    RUN_TEST(extract_c_fname_macro_definitions_stay_distinct_issue1957);
    RUN_TEST(extract_rust_test_attr_marks_is_test_issue855);
    RUN_TEST(extract_c_test_dir_marks_is_test_issue1294);
    RUN_TEST(extract_method_test_dir_marks_is_test_issue1294);
    RUN_TEST(doc_rust_attribute_impl_method_and_inner_doc);
    RUN_TEST(doc_csharp_xml_doc_run_and_top_level_function);
    RUN_TEST(doc_c_typedef_struct);
    RUN_TEST(doc_divider_only_run_is_not_doc);
    RUN_TEST(doc_cpp_comment_runs);
    RUN_TEST(doc_long_comment_kept_whole);
    RUN_TEST(call_args_skip_comments_between_arguments);
    RUN_TEST(extract_wide_flat_file_is_linear);
    RUN_TEST(extract_compact_keeps_every_field_and_shrinks_the_arena);
    RUN_TEST(extract_compact_is_idempotent_and_survives_empty_results);
    RUN_TEST(extract_spill_round_trip_keeps_every_field);
    RUN_TEST(extract_lsp_skipped_file_gets_no_walk);
    RUN_TEST(extract_walk_truncated_when_a_node_budget_is_set);
    RUN_TEST(extract_spill_refuses_below_the_free_disk_floor);
    RUN_TEST(extract_deep_parentheses_complete);
    RUN_TEST(extract_deep_error_regions_complete);
    RUN_TEST(extract_deep_argument_nesting_keeps_the_candidate_site);
    RUN_TEST(extract_enclosing_sweep_matches_scan_issue1527);
}
