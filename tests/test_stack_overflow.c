/*
 * test_stack_overflow.c — Large and deeply nested input (GitHub issue #199).
 *
 * Two failure modes:
 *   - extraction silently dropped AST nodes once a fixed traversal stack was full
 *     (512 entries for calls and imports, 256 for variables), so the sources here
 *     have more of each than any cap and every one must be found;
 *   - the parser and the type resolvers recurse, so nesting or a cycle of types
 *     overflowed the native stack. Those cases run in a child process, on a thread
 *     with the stack the pipeline gives its workers.
 */
#include "test_framework.h"
#include "test_helpers.h"
#include "cbm.h"
#include "foundation/compat_thread.h"
#include "foundation/subprocess.h"
#include "pipeline/worker_pool.h"
#include "tree_sitter/api.h"

#include <mimalloc.h>
#include <stdarg.h>

/* The runtime's allocator hooks (ts_runtime/src/alloc.h). */
extern void *(*ts_current_malloc)(size_t);
extern void (*ts_current_free)(void *);

/* ── Generated source ──────────────────────────────────────────── */

typedef struct {
    char *text;
    size_t length;
    size_t capacity;
} source_t;

static void put(source_t *s, const char *format, ...) {
    va_list args;
    va_start(args, format);
    int need = vsnprintf(NULL, 0, format, args);
    va_end(args);
    if (s->length + (size_t)need + 1 > s->capacity) {
        s->capacity = (s->capacity + (size_t)need + 1) * 2;
        s->text = realloc(s->text, s->capacity);
        if (!s->text) {
            abort();
        }
    }
    va_start(args, format);
    (void)vsnprintf(s->text + s->length, s->capacity - s->length, format, args);
    va_end(args);
    s->length += (size_t)need;
}

typedef struct {
    CBMLanguage language;
    const char *path;
    const char *open; /* what surrounds the functions of a file */
    const char *close;
    const char *function; /* head of a function, takes a number */
} language_t;

static const language_t LANGUAGES[] = {
    {CBM_LANG_C, "many.c", "", "", "int run_%d(void) {\n"},
    {CBM_LANG_CPP, "many.cpp", "", "", "int run_%d() {\n"},
    {CBM_LANG_CSHARP, "Many.cs", "class Many {\n", "}\n", "static int run_%d() {\n"},
    {CBM_LANG_RUST, "many.rs", "", "", "fn run_%d() -> i32 {\n"},
};
enum { LANGUAGE_COUNT = sizeof(LANGUAGES) / sizeof(LANGUAGES[0]) };

static CBMFileResult *extract(source_t *s, CBMLanguage lang, const char *path) {
    CBMFileResult *r = cbm_extract_file(s->text, (int)s->length, lang, "test", path, 0, NULL, NULL);
    free(s->text);
    memset(s, 0, sizeof(*s));
    return r;
}

/* Distinct calls whose callee is <prefix><number>. */
static int count_calls(const CBMFileResult *r, const char *prefix, int limit) {
    bool *seen = calloc((size_t)limit, sizeof(*seen));
    int found = 0;
    for (int i = 0; seen && i < r->calls.count; i++) {
        const char *callee = r->calls.items[i].callee_name;
        int number = -1;
        if (strncmp(callee, prefix, strlen(prefix)) == 0) {
            number = atoi(callee + strlen(prefix));
        }
        if (number >= 0 && number < limit && !seen[number]) {
            seen[number] = true;
            found++;
        }
    }
    free(seen);
    return found;
}

/* ── Nothing is dropped ────────────────────────────────────────── */

/* 1100 calls, first in one function, then spread over 55 sibling functions that
 * the traversal stack must hold at the same time. */
TEST(calls_exceed_stack_cap) {
    enum { CALLS = 1100 };
    static const int per_function[] = {CALLS, 20};
    for (int l = 0; l < LANGUAGE_COUNT; l++) {
        for (int v = 0; v < 2; v++) {
            const language_t *lang = &LANGUAGES[l];
            source_t s = {0};
            put(&s, "%s", lang->open);
            for (int i = 0; i < CALLS; i++) {
                if (i % per_function[v] == 0) {
                    put(&s, lang->function, i);
                }
                put(&s, "  func_%d();\n", i);
                if ((i + 1) % per_function[v] == 0) {
                    put(&s, "  return 0;\n}\n");
                }
            }
            put(&s, "%s", lang->close);
            CBMFileResult *r = extract(&s, lang->language, lang->path);
            ASSERT_NOT_NULL(r);
            ASSERT_FALSE(r->has_error);
            int found = count_calls(r, "func_", CALLS);
            cbm_free_result(r);
            ASSERT_EQ(found, CALLS);
        }
    }
    PASS();
}

/* level_0(level_1(... level_199(0) ...)) */
TEST(nested_calls_are_all_found) {
    enum { DEPTH = 200 };
    for (int l = 0; l < LANGUAGE_COUNT; l++) {
        const language_t *lang = &LANGUAGES[l];
        source_t s = {0};
        put(&s, "%s", lang->open);
        put(&s, lang->function, 0);
        put(&s, "  return ");
        for (int i = 0; i < DEPTH; i++) {
            put(&s, "level_%d(", i);
        }
        put(&s, "0");
        for (int i = 0; i < DEPTH; i++) {
            put(&s, ")");
        }
        put(&s, ";\n}\n%s", lang->close);
        CBMFileResult *r = extract(&s, lang->language, lang->path);
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->has_error);
        int found = count_calls(r, "level_", DEPTH);
        cbm_free_result(r);
        ASSERT_EQ(found, DEPTH);
    }
    PASS();
}

TEST(imports_exceed_stack_cap) {
    enum { IMPORTS = 600 };
    static const char *const forms[LANGUAGE_COUNT] = {
        "#include \"module_%d.h\"\n",
        "#include \"module_%d.h\"\n",
        "using Module%d;\n",
        "use crate::module_%d::Thing;\n",
    };
    for (int l = 0; l < LANGUAGE_COUNT; l++) {
        source_t s = {0};
        for (int i = 0; i < IMPORTS; i++) {
            put(&s, forms[l], i);
        }
        CBMFileResult *r = extract(&s, LANGUAGES[l].language, LANGUAGES[l].path);
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->has_error);
        int found = r->imports.count;
        cbm_free_result(r);
        ASSERT_GTE(found, IMPORTS);
    }
    PASS();
}

TEST(variables_exceed_stack_cap) {
    enum { VARIABLES = 300 };
    static const struct {
        CBMLanguage language;
        const char *path;
        const char *form;
    } cases[] = {
        {CBM_LANG_C, "vars.c", "int var_%d = 1;\n"},
        {CBM_LANG_CPP, "vars.cpp", "int var_%d = 1;\n"},
        {CBM_LANG_RUST, "vars.rs", "static VAR_%d: i32 = 1;\n"},
    };
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        source_t s = {0};
        for (int i = 0; i < VARIABLES; i++) {
            put(&s, cases[c].form, i);
        }
        CBMFileResult *r = extract(&s, cases[c].language, cases[c].path);
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->has_error);
        int found = 0;
        for (int i = 0; i < r->defs.count; i++) {
            found += _strnicmp(r->defs.items[i].name, "var_", 4) == 0;
        }
        cbm_free_result(r);
        ASSERT_EQ(found, VARIABLES);
    }
    PASS();
}

/* ── No crash ──────────────────────────────────────────────────── */

/* cbm_init() must bind the tree-sitter runtime to mimalloc: a block allocated by
 * one allocator and freed by another corrupted the heap mid-parse on large
 * templated headers (#424). */
TEST(ts_allocator_bound_to_mimalloc_issue424) {
    cbm_init();
    void *block = ts_current_malloc(100);
    ASSERT_NOT_NULL(block);
    ASSERT_TRUE(mi_is_in_heap_region(block));
    ts_current_free(block);
    ASSERT_TRUE(ts_current_malloc != malloc);
    ASSERT_TRUE(ts_current_free != free);
    PASS();
}

/* f(f(f(...f(1)...))): the parser and the resolver walk see `depth` levels. */
static void make_deep_calls(source_t *s, const language_t *lang, const char *callee, int depth) {
    put(s, "%s%s", lang->open, callee);
    put(s, lang->function, 0);
    put(s, "  return ");
    for (int i = 0; i < depth; i++) {
        put(s, "f(");
    }
    put(s, "1");
    for (int i = 0; i < depth; i++) {
        put(s, ")");
    }
    put(s, ";\n}\n%s", lang->close);
}

/* 400 class templates with operator overloads, the shape of json.hpp (#424). */
static void make_large_templated_header(source_t *s) {
    put(s, "#include <cstddef>\nnamespace ns {\n");
    for (int i = 0; i < 400; i++) {
        put(s,
            "template <typename T> struct Box%d {\n"
            "  T value;\n"
            "  bool operator<(const Box%d &o) const { return value < o.value; }\n"
            "  bool operator==(const Box%d &o) const { return value == o.value; }\n"
            "  T get() const { return value; }\n"
            "};\n",
            i, i, i);
    }
    put(s, "}\n");
}

/* More arguments than the callee has parameters: an index into the parameter
 * types by argument position reads past their end. */
static const char CPP_EXTRA_LAMBDAS[] =
    "struct A {\n"
    "  void run(void (*r)()) {}\n"
    "  void go() { run([] {}, [] {}, [] {}, [] {}, [] {}, [] {}); }\n"
    "};\n";
static const char CSHARP_EXTRA_LAMBDAS[] =
    "using System;\n"
    "class A {\n"
    "  void Run(Action r) {}\n"
    "  void Go() { Run(() => {}, () => {}, () => {}, () => {}, () => {}, () => {}); }\n"
    "}\n";
static const char RUST_EXTRA_CLOSURES[] =
    "struct A;\n"
    "impl A {\n"
    "    fn run<F: Fn()>(&self, f: F) {}\n"
    "    fn go(&self) { self.run(|| {}, || {}, || {}, || {}, || {}, || {}); }\n"
    "}\n";

/* Types that are their own ancestors, directly and through a branching cycle:
 * a member lookup must stop. */
static const char CPP_CYCLE[] = "struct B;\nstruct C;\n"
                                "struct A : B, C { int a; };\n"
                                "struct B : A, C { int b; };\n"
                                "struct C : A, B { int c; };\n"
                                "typedef struct Y X;\ntypedef X Y;\n"
                                "int use(A &a, X &x) { a.missing(); x.gone(); return a.absent; }\n";
static const char CSHARP_CYCLE[] =
    "interface A : B, C { }\ninterface B : A, C { }\ninterface C : A, B { }\n"
    "class D : E { }\nclass E : D { }\n"
    "class U { int Use(A a, D d) { a.Missing(); d.Gone(); return a.Absent + d.Lost; } }\n";
static const char RUST_CYCLE[] =
    "trait A: B + C {}\ntrait B: A + C {}\ntrait C: A + B {}\n"
    "type X = Y;\ntype Y = X;\n"
    "struct S;\nimpl std::ops::Deref for S { type Target = S; fn deref(&self) -> &S { self } }\n"
    "fn use_it<T: A>(t: &T, x: X, s: S) { t.missing(); x.gone(); s.lost(); }\n";

static bool make_case(source_t *s, const char *name, CBMLanguage *lang, const char **path) {
    static const char *const callee[LANGUAGE_COUNT] = {
        "int f(int a) { return a; }\n",
        "int f(int a) { return a; }\n",
        "static int f(int a) { return a; }\n",
        "fn f(a: i32) -> i32 { a }\n",
    };
    enum { DEPTH = 30000 };
    /* Nesting of one kind, for the walks of C# and Rust that a nest of calls does
     * not reach: callable values, types of expressions, patterns, statements. */
    static const struct {
        const char *name;
        int language;
        const char *head;
        const char *open;
        const char *core;
        const char *close;
        const char *tail;
    } nests[] = {
        {"cs-parentheses", 2, "class A { static int f(int a) { return a; } void g() { var x = ", "(",
         "f(1)", ")", "; } }\n"},
        {"cs-blocks", 2, "class A { static int f(int a) { return a; } void g() { ", "{", "f(1);", "}",
         " } }\n"},
        {"rust-parentheses", 3, "fn f(a: i32) -> i32 { a }\nfn g() { let x = ", "(", "f(1)", ")",
         "; }\n"},
        {"rust-references", 3, "fn f(a: i32) -> i32 { a }\nfn g() { let x = ", "& ", "f(1)", "",
         "; }\n"},
        {"rust-sums", 3, "fn f(a: i32) -> i32 { a }\nfn g() { let x = 1", "", "", " + f(1)",
         "; }\n"},
        {"rust-patterns", 3, "fn f(a: i32) -> i32 { a }\nfn g() { let ", "(", "x", ",)",
         " = f(1); }\n"},
    };
    static const struct {
        const char *name;
        int language; /* index into LANGUAGES */
        const char *source;
    } fixed[] = {
        {"cpp-lambdas", 1, CPP_EXTRA_LAMBDAS},   {"cs-lambdas", 2, CSHARP_EXTRA_LAMBDAS},
        {"rust-lambdas", 3, RUST_EXTRA_CLOSURES}, {"cpp-cycle", 1, CPP_CYCLE},
        {"cs-cycle", 2, CSHARP_CYCLE},           {"rust-cycle", 3, RUST_CYCLE},
    };
    int l = -1;
    if (strncmp(name, "deep-", 5) == 0) {
        l = atoi(name + 5);
        make_deep_calls(s, &LANGUAGES[l], callee[l], DEPTH);
    } else if (strcmp(name, "templated-header") == 0) {
        l = 1;
        make_large_templated_header(s);
    }
    for (size_t i = 0; i < sizeof(fixed) / sizeof(fixed[0]); i++) {
        if (strcmp(name, fixed[i].name) == 0) {
            l = fixed[i].language;
            put(s, "%s", fixed[i].source);
        }
    }
    for (size_t i = 0; i < sizeof(nests) / sizeof(nests[0]); i++) {
        if (strcmp(name, nests[i].name) == 0) {
            l = nests[i].language;
            put(s, "%s", nests[i].head);
            for (int n = 0; n < DEPTH; n++) {
                put(s, "%s", nests[i].open);
            }
            put(s, "%s", nests[i].core);
            for (int n = 0; n < DEPTH; n++) {
                put(s, "%s", nests[i].close);
            }
            put(s, "%s", nests[i].tail);
        }
    }
    if (l < 0) {
        return false;
    }
    *lang = LANGUAGES[l].language;
    *path = LANGUAGES[l].path;
    return true;
}

typedef struct {
    const char *name;
    bool ok;
} case_run_t;

static void *extract_case(void *opaque) {
    case_run_t *run = opaque;
    source_t s = {0};
    CBMLanguage lang;
    const char *path;
    if (make_case(&s, run->name, &lang, &path)) {
        CBMFileResult *r = extract(&s, lang, path);
        run->ok = r != NULL;
        cbm_free_result(r);
    }
    return NULL;
}

TEST_ROLE(stack_overflow_case) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    cbm_init();
    case_run_t run = {.name = argc == 3 ? argv[2] : ""};
    cbm_thread_t thread;
    if (cbm_thread_create(&thread, CBM_WORKER_STACK_SIZE, extract_case, &run) != 0 ||
        cbm_thread_join(&thread) != 0) {
        return 2;
    }
    return run.ok ? 0 : 1;
}

/* Extracts the case in a child; CBM_PROC_CLEAN when it came back. */
static cbm_proc_outcome_t run_case(const char *name) {
    const char *argv[] = {cbm_test_program_path, "stack_overflow_case", name, NULL};
    cbm_proc_opts_t opts = {
        .bin = cbm_test_program_path, .argv = argv, .quiet_timeout_ms = 120000};
    cbm_proc_result_t result = {0};
    (void)cbm_subprocess_run(&opts, &result);
    return result.outcome;
}

TEST(cpp_large_templated_header_no_crash_issue424) {
    ASSERT_EQ(run_case("templated-header"), CBM_PROC_CLEAN);
    PASS();
}
TEST(deep_nesting_no_crash_c) {
    ASSERT_EQ(run_case("deep-0"), CBM_PROC_CLEAN);
    PASS();
}
TEST(deep_nesting_no_crash_cpp) {
    ASSERT_EQ(run_case("deep-1"), CBM_PROC_CLEAN);
    PASS();
}
TEST(deep_nesting_no_crash_csharp) {
    ASSERT_EQ(run_case("deep-2"), CBM_PROC_CLEAN);
    PASS();
}
TEST(deep_nesting_no_crash_rust) {
    ASSERT_EQ(run_case("deep-3"), CBM_PROC_CLEAN);
    PASS();
}
TEST(deep_nesting_of_other_kinds_no_crash) {
    ASSERT_EQ(run_case("cs-parentheses"), CBM_PROC_CLEAN);
    ASSERT_EQ(run_case("cs-blocks"), CBM_PROC_CLEAN);
    ASSERT_EQ(run_case("rust-parentheses"), CBM_PROC_CLEAN);
    ASSERT_EQ(run_case("rust-references"), CBM_PROC_CLEAN);
    ASSERT_EQ(run_case("rust-sums"), CBM_PROC_CLEAN);
    ASSERT_EQ(run_case("rust-patterns"), CBM_PROC_CLEAN);
    PASS();
}
TEST(lambda_args_exceed_params_no_crash) {
    ASSERT_EQ(run_case("cpp-lambdas"), CBM_PROC_CLEAN);
    ASSERT_EQ(run_case("cs-lambdas"), CBM_PROC_CLEAN);
    ASSERT_EQ(run_case("rust-lambdas"), CBM_PROC_CLEAN);
    PASS();
}
TEST(cyclic_types_no_crash) {
    ASSERT_EQ(run_case("cpp-cycle"), CBM_PROC_CLEAN);
    ASSERT_EQ(run_case("cs-cycle"), CBM_PROC_CLEAN);
    ASSERT_EQ(run_case("rust-cycle"), CBM_PROC_CLEAN);
    PASS();
}

/* ── The guards do not cost a resolution ───────────────────────── */

static bool resolves(source_t *s, CBMLanguage lang, const char *path, const char *callee) {
    CBMFileResult *r = extract(s, lang, path);
    bool found = false;
    for (int i = 0; r && i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *call = &r->resolved_calls.items[i];
        found = found || (call->confidence > 0 && call->callee_qn && strstr(call->callee_qn, callee));
    }
    if (r) {
        cbm_free_result(r);
    }
    return found;
}

/* A base that is reachable both by a long chain and directly: having seen it once
 * at the depth limit must not hide what the short way finds. */
TEST(shallower_revisit_preserves_inherited_method) {
    enum { CHAIN = 62 };
    source_t s = {0};
    put(&s, "struct Target { void inherited(); };\nstruct Shared : Target {};\n");
    put(&s, "struct D%d : Shared {};\n", CHAIN - 1);
    for (int i = CHAIN - 2; i >= 0; i--) {
        put(&s, "struct D%d : D%d {};\n", i, i + 1);
    }
    put(&s, "struct Root : D0, Shared {};\nvoid use(Root &value) { value.inherited(); }\n");
    ASSERT_TRUE(resolves(&s, CBM_LANG_CPP, "revisit.cpp", "inherited"));

    put(&s, "interface Target { void Inherited(); }\ninterface Shared : Target { }\n");
    for (int i = 0; i < CHAIN - 1; i++) {
        put(&s, "interface D%d : D%d { }\n", i, i + 1);
    }
    put(&s, "interface D%d : Shared { }\ninterface Root : D0, Shared { }\n", CHAIN - 1);
    put(&s, "class U { void Use(Root value) { value.Inherited(); } }\n");
    ASSERT_TRUE(resolves(&s, CBM_LANG_CSHARP, "Revisit.cs", "Inherited"));
    PASS();
}

SUITE(stack_overflow) {
    RUN_TEST(ts_allocator_bound_to_mimalloc_issue424);
    RUN_TEST(calls_exceed_stack_cap);
    RUN_TEST(nested_calls_are_all_found);
    RUN_TEST(imports_exceed_stack_cap);
    RUN_TEST(variables_exceed_stack_cap);
    RUN_TEST(cpp_large_templated_header_no_crash_issue424);
    RUN_TEST(deep_nesting_no_crash_c);
    RUN_TEST(deep_nesting_no_crash_cpp);
    RUN_TEST(deep_nesting_no_crash_csharp);
    RUN_TEST(deep_nesting_no_crash_rust);
    RUN_TEST(deep_nesting_of_other_kinds_no_crash);
    RUN_TEST(lambda_args_exceed_params_no_crash);
    RUN_TEST(cyclic_types_no_crash);
    RUN_TEST(shallower_revisit_preserves_inherited_method);
}
