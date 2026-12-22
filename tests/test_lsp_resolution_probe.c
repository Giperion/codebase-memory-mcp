/*
 * test_lsp_resolution_probe.c — Type-aware call resolution, one small project per
 * language and scenario, indexed through the MCP tool.
 *
 * Scenarios: S1 cross-file call, S2 method call on a typed receiver, S3
 * constructor, S4 static or class method, S5 chained call, S6 inherited method,
 * S7 generic or templated call, S8 call through a typed field.
 */
#include "test_framework.h"
#include "repro/repro_harness.h"

/* ══════════════════════════════════════════════════════════════════════
 * Harness helpers (LRP_ prefix — avoids collision with other suites).
 * ══════════════════════════════════════════════════════════════════════ */

/* Diagnostic: dump edge histogram to stderr on failure. */
static const char *LRP_ALL_EDGE_TYPES[] = {"CALLS",      "CALL_REFERENCE", "DEFINES", "DEFINES_METHOD",
                                           "IMPORTS",    "INHERITS",       "USAGE",   "IMPLEMENTS",
                                           "DECORATES",  "OVERRIDE",       NULL};

static void lrp_diag(cbm_store_t *store, const char *project, const char *scenario) {
    if (!store) {
        fprintf(stderr, "    [LRP] %s: no graph DB\n", scenario);
        return;
    }
    char line[512] = {0};
    for (int i = 0; LRP_ALL_EDGE_TYPES[i]; i++) {
        int c = cbm_store_count_edges_by_type(store, project, LRP_ALL_EDGE_TYPES[i]);
        if (c > 0 && strlen(line) < sizeof(line) - 40) {
            char one[48];
            snprintf(one, sizeof(one), "%s=%d ", LRP_ALL_EDGE_TYPES[i], c);
            strncat(line, one, sizeof(line) - strlen(line) - 1);
        }
    }
    fprintf(stderr, "    [LRP] %s edges=[%s]\n", scenario, line[0] ? line : "(none)");
}

/* Index and return whether CALLS >= floor; print the edge histogram when not. */
static int lrp_assert_calls(const RFile *files, int nfiles, int min_calls, const char *scenario) {
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, files, nfiles);
    int got = store ? cbm_store_count_edges_by_type(store, lp.project, "CALLS") : -1;
    if (got < min_calls) {
        fprintf(stderr, "  [LRP] %s FAIL calls=%d expected>=%d \n", scenario, got, min_calls);
        lrp_diag(store, lp.project, scenario);
    }
    rh_cleanup(&lp, store);
    return got >= min_calls;
}

/* Count one exact CALLS relationship by unique source/target node names.
 * Returning -1 distinguishes a malformed fixture or DB failure from a genuine
 * missing edge. This prevents broad CALLS totals (including macro/stdlib edges)
 * from masking a missing source-specific relationship. */
static int lrp_exact_edge_by_name(cbm_store_t *store, const char *project, const char *edge_type,
                                  const char *source_name, const char *target_name) {
    if (!store || !project || !edge_type || !source_name || !target_name) {
        return -1;
    }

    cbm_node_t *sources = NULL;
    cbm_node_t *targets = NULL;
    int source_count = 0;
    int target_count = 0;
    if (cbm_store_find_nodes_by_name(store, project, source_name, &sources, &source_count) !=
            CBM_STORE_OK ||
        cbm_store_find_nodes_by_name(store, project, target_name, &targets, &target_count) !=
            CBM_STORE_OK ||
        source_count != 1 || target_count != 1) {
        cbm_store_free_nodes(sources, source_count);
        cbm_store_free_nodes(targets, target_count);
        return -1;
    }

    int64_t source_id = sources[0].id;
    int64_t target_id = targets[0].id;
    cbm_store_free_nodes(sources, source_count);
    cbm_store_free_nodes(targets, target_count);

    cbm_edge_t *edges = NULL;
    int edge_count = 0;
    if (cbm_store_find_edges_by_source_type(store, source_id, edge_type, &edges, &edge_count) !=
        CBM_STORE_OK) {
        cbm_store_free_edges(edges, edge_count);
        return -1;
    }

    int matches = 0;
    for (int i = 0; i < edge_count; i++) {
        if (edges[i].target_id == target_id) {
            matches++;
        }
    }
    cbm_store_free_edges(edges, edge_count);
    return matches;
}

static int lrp_exact_calls_by_name(cbm_store_t *store, const char *project, const char *source_name,
                                   const char *target_name) {
    return lrp_exact_edge_by_name(store, project, "CALLS", source_name, target_name);
}

/* ── C ─────────────────────────────────────────────────────────── */

/* S1 — C cross-file plain function call. */
TEST(lrp_c_s1_crossfile_call) {
    static const RFile f[] = {
        {"util.c", "int add(int a, int b) { return a + b; }\n"},
        {"main.c", "int add(int a, int b);\n\nint run(int x) { return add(x, 1); }\n"}};
    ASSERT_TRUE(lrp_assert_calls(f, 2, 1, "c/S1/crossfile_call"));
    PASS();
}

/* S2 — C method-like call via function pointer in struct. */
TEST(lrp_c_s2_funcptr_in_struct) {
    /* The C lsp_cross should detect obj.method() where method is a function
     * pointer field with a known type.  This is the C approximation of S2. */
    static const RFile f[] = {
        {"ops.c",
         "typedef struct { int (*compute)(int); } Ops;\n\n"
         "static int double_it(int x) { return x * 2; }\n\n"
         "Ops make_ops(void) {\n    Ops o;\n    o.compute = double_it;\n    return o;\n}\n"},
        {"main.c", "typedef struct { int (*compute)(int); } Ops;\n"
                   "Ops make_ops(void);\n\n"
                   "int run(int n) {\n    Ops o = make_ops();\n    return o.compute(n);\n}\n"}};
    ASSERT_TRUE(lrp_assert_calls(f, 2, 1, "c/S2/funcptr_in_struct"));
    PASS();
}

/* S3 — C "constructor" pattern (factory function returns pointer). */
TEST(lrp_c_s3_constructor) {
    static const RFile f[] = {{"buf.c",
                                  "#include <stdlib.h>\n"
                                  "typedef struct { int cap; int *data; } Buf;\n\n"
                                  "Buf *buf_new(int cap) {\n    Buf *b = malloc(sizeof(Buf));\n"
                                  "    b->cap = cap;\n    return b;\n}\n"},
                                 {"main.c", "typedef struct { int cap; int *data; } Buf;\n"
                                            "Buf *buf_new(int cap);\n\n"
                                            "Buf *make_buf(int n) { return buf_new(n); }\n"}};
    ASSERT_TRUE(lrp_assert_calls(f, 2, 1, "c/S3/constructor"));
    PASS();
}

/* S4 — C "static" pattern: file-scoped helper called across TUs. */
TEST(lrp_c_s4_static_local) {
    /* Note: `static` in C means file-scoped — a static helper in util.c
     * should NOT be resolvable from main.c.  This probes that the resolver
     * does NOT create a spurious cross-file CALLS edge for a static function.
     * Correct outcome: calls == 0 from main.c to helper (it's not exported). */
    static const RFile f[] = {
        {"util.c", "static int helper(int x) { return x + 1; }\n\n"
                   "int exported(int x) { return helper(x); }\n"},
        {"main.c", "int exported(int x);\n\nint run(int n) { return exported(n); }\n"}};
    /* The CALLS edge run -> exported should exist.
     * The CALLS edge anything -> helper (static) should NOT span files.
     * We check that at least 1 CALLS edge resolves (run -> exported). */
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, f, 2);
    int calls = store ? cbm_store_count_edges_by_type(store, lp.project, "CALLS") : -1;
    rh_cleanup(&lp, store);
    ASSERT_TRUE(calls >= 1);
    PASS();
}

/* S5 — C chained dereference call (ptr->field->method). */
TEST(lrp_c_s5_chained_deref) {
    static const RFile f[] = {
        {"node.c", "typedef struct Node { int val; struct Node *next; } Node;\n\n"
                   "int node_val(const Node *n) { return n->val; }\n"},
        {"main.c", "typedef struct Node { int val; struct Node *next; } Node;\n"
                   "int node_val(const Node *n);\n\n"
                   "int run(Node *head) { return node_val(head->next); }\n"}};
    ASSERT_TRUE(lrp_assert_calls(f, 2, 1, "c/S5/chained_deref"));
    PASS();
}

/* S6 — C "inheritance" pattern: base struct embedded at start. */
TEST(lrp_c_s6_base_method) {
    static const RFile f[] = {
        {"shape.c", "typedef struct { int color; } Shape;\n\n"
                    "int shape_color(const Shape *s) { return s->color; }\n"},
        {"circle.c", "typedef struct { int color; } Shape;\n"
                     "typedef struct { Shape base; float radius; } Circle;\n"
                     "int shape_color(const Shape *s);\n\n"
                     "int run(Circle *c) { return shape_color(&c->base); }\n"}};
    ASSERT_TRUE(lrp_assert_calls(f, 2, 1, "c/S6/base_method"));
    PASS();
}

/* S7 — C generic callback dispatch. */
TEST(lrp_c_s7_generic_callback) {
    static const RFile f[] = {{"compare.c", "int int_cmp(const void *a, const void *b) {\n"
                                               "    return *(const int*)a - *(const int*)b;\n}\n"},
                                 {"sort.c", "typedef int (*CmpFn)(const void *, const void *);\n"
                                            "int int_cmp(const void *a, const void *b);\n\n"
                                            "int my_sort(int *arr, int n) {\n"
                                            "    CmpFn fn = int_cmp;\n"
                                            "    int direct = int_cmp(&arr[0], &arr[1]);\n"
                                            "    return direct + fn(&arr[0], &arr[1]);\n}\n"}};
    ASSERT_TRUE(lrp_assert_calls(f, 2, 1, "c/S7/generic_callback"));
    PASS();
}

/* S8 — C field-type-hint: accessing a known struct member's address. */
TEST(lrp_c_s8_field_call) {
    static const RFile f[] = {
        {"logger.c", "typedef struct { int level; } Logger;\n\n"
                     "void log_msg(const Logger *l, const char *msg) { (void)l; (void)msg; }\n"},
        {"service.c", "typedef struct { int level; } Logger;\n"
                      "typedef struct { Logger logger; int id; } Service;\n"
                      "void log_msg(const Logger *l, const char *msg);\n\n"
                      "void run(Service *svc, const char *m) { log_msg(&svc->logger, m); }\n"}};
    ASSERT_TRUE(lrp_assert_calls(f, 2, 1, "c/S8/field_call"));
    PASS();
}

/* ── C++ ─────────────────────────────────────────────────────────── */

/* S1 — C++ cross-file plain function call. */
TEST(lrp_cpp_s1_crossfile_call) {
    static const RFile f[] = {
        {"util.cpp", "int square(int x) { return x * x; }\n"},
        {"main.cpp", "int square(int x);\n\nint run(int n) { return square(n); }\n"}};
    ASSERT_TRUE(lrp_assert_calls(f, 2, 1, "cpp/S1/crossfile_call"));
    PASS();
}

/* S2 — C++ method dispatch on object (non-virtual). */
TEST(lrp_cpp_s2_method_dispatch) {
    static const RFile f[] = {
        {"counter.cpp", "class Counter {\npublic:\n"
                        "    int n;\n    Counter() : n(0) {}\n"
                        "    void inc() { n++; }\n    int val() const { return n; }\n};\n"},
        {"main.cpp", "class Counter;\n\n"
                     "int run() {\n    Counter c;\n    c.inc();\n    return c.val();\n}\n"}};
    ASSERT_TRUE(lrp_assert_calls(f, 2, 1, "cpp/S2/method_dispatch"));
    PASS();
}

/* S3 — C++ constructor call. */
TEST(lrp_cpp_s3_constructor) {
    static const RFile f[] = {
        {"widget.cpp", "class Widget {\npublic:\n    int id;\n"
                       "    Widget(int id) : id(id) {}\n"
                       "    int get_id() const { return id; }\n};\n"},
        {"main.cpp", "class Widget { public: Widget(int); int get_id() const; };\n\n"
                     "int run(int n) {\n    Widget w(n);\n    return w.get_id();\n}\n"}};
    ASSERT_TRUE(lrp_assert_calls(f, 2, 1, "cpp/S3/constructor"));
    PASS();
}

/* S4 — C++ static method call (Class::method). */
TEST(lrp_cpp_s4_static_method) {
    static const RFile f[] = {{"registry.cpp", "class Registry {\npublic:\n"
                                                  "    static int count() { return 42; }\n};\n"},
                                 {"main.cpp", "class Registry { public: static int count(); };\n\n"
                                              "int run() { return Registry::count(); }\n"}};
    ASSERT_TRUE(lrp_assert_calls(f, 2, 1, "cpp/S4/static_method"));
    PASS();
}

/* S5 — C++ chained method call. */
TEST(lrp_cpp_s5_chained) {
    static const RFile f[] = {
        {"builder.cpp", "class Builder {\npublic:\n"
                        "    Builder& add(int x) { (void)x; return *this; }\n"
                        "    int build() { return 1; }\n};\n"},
        {"main.cpp", "class Builder { public: Builder& add(int); int build(); };\n\n"
                     "int run() { return Builder().add(1).build(); }\n"}};
    ASSERT_TRUE(lrp_assert_calls(f, 2, 1, "cpp/S5/chained"));
    PASS();
}

/* S6 — C++ virtual inherited method call. */
TEST(lrp_cpp_s6_virtual_inherited) {
    static const RFile f[] = {
        {"shape.cpp", "class Shape {\npublic:\n    virtual int area() const { return 0; }\n};\n"},
        {"circle.cpp", "class Shape { public: virtual int area() const; };\n\n"
                       "class Circle : public Shape {\npublic:\n"
                       "    int r;\n    Circle(int r) : r(r) {}\n"
                       "    int area() const override { return r * r * 3; }\n"
                       "    int run() const { return Shape::area(); }\n};\n"}};
    ASSERT_TRUE(lrp_assert_calls(f, 2, 1, "cpp/S6/virtual_inherited"));
    PASS();
}

/* S7 — C++ template function call. */
TEST(lrp_cpp_s7_template) {
    static const RFile f[] = {
        {"algo.cpp", "template<typename T>\nT clamp(T v, T lo, T hi) {\n"
                     "    if (v < lo) return lo;\n    if (v > hi) return hi;\n    return v;\n}\n"},
        {"main.cpp", "template<typename T> T clamp(T v, T lo, T hi);\n\n"
                     "int run(int n) { return clamp(n, 0, 100); }\n"}};
    ASSERT_TRUE(lrp_assert_calls(f, 2, 1, "cpp/S7/template"));
    PASS();
}

/* S8 — C++ member field method call. */
TEST(lrp_cpp_s8_field_call) {
    static const RFile f[] = {
        {"logger.cpp",
         "class Logger {\npublic:\n    void log(const char *msg) { (void)msg; }\n};\n"},
        {"service.cpp", "class Logger { public: void log(const char *); };\n\n"
                        "class Service {\n    Logger logger;\npublic:\n"
                        "    void run(const char *m) { logger.log(m); }\n};\n"}};
    ASSERT_TRUE(lrp_assert_calls(f, 2, 1, "cpp/S8/field_call"));
    PASS();
}

/* ── Rust ─────────────────────────────────────────────────────────── */

/* S1 — Rust cross-file plain function call. */
TEST(lrp_rust_s1_crossfile_call) {
    static const RFile f[] = {
        {"lib.rs", "pub fn square(x: i32) -> i32 { x * x }\n"},
        {"main.rs", "mod lib;\n\nfn run(n: i32) -> i32 { lib::square(n) }\n"}};
    ASSERT_TRUE(lrp_assert_calls(f, 2, 1, "rust/S1/crossfile_call"));
    PASS();
}

/* S2 — Rust method dispatch via impl block (receiver type). */
TEST(lrp_rust_s2_method_dispatch) {
    /* Counter is in counter.rs; run() in runner.rs calls c.inc() and c.value().
     * Without lsp_cross, the receiver type Counter is unknown in runner.rs,
     * so the method calls may not resolve to the correct impl methods. */
    static const RFile f[] = {{"counter.rs", "pub struct Counter { n: i32 }\n\n"
                                                "impl Counter {\n"
                                                "    pub fn new(n: i32) -> Self { Counter { n } }\n"
                                                "    pub fn inc(&mut self) { self.n += 1; }\n"
                                                "    pub fn value(&self) -> i32 { self.n }\n}\n"},
                                 {"runner.rs",
                                  "mod counter;\n\nfn run(c: &mut counter::Counter) -> i32 {\n"
                                  "    c.inc();\n    c.value()\n}\n"}};
    ASSERT_TRUE(lrp_assert_calls(f, 2, 1, "rust/S2/method_dispatch"));
    PASS();
}

/* S3 — Rust constructor (associated fn new). */
TEST(lrp_rust_s3_constructor) {
    static const RFile f[] = {
        {"point.rs",
         "pub struct Point { pub x: f64, pub y: f64 }\n\n"
         "impl Point {\n    pub fn new(x: f64, y: f64) -> Self { Point { x, y } }\n"
         "    pub fn dist(&self) -> f64 { (self.x * self.x + self.y * self.y).sqrt() }\n}\n"},
        {"main.rs", "mod point;\n\nfn run() -> f64 {\n"
                    "    let p = point::Point::new(3.0, 4.0);\n    p.dist()\n}\n"}};
    ASSERT_TRUE(lrp_assert_calls(f, 2, 1, "rust/S3/constructor"));
    PASS();
}

/* S4 — Rust static / associated method call (Type::method). */
TEST(lrp_rust_s4_static_method) {
    static const RFile f[] = {
        {"config.rs", "pub struct Config { pub debug: bool }\n\n"
                      "impl Config {\n    pub fn default() -> Self { Config { debug: false } }\n"
                      "    pub fn is_debug(&self) -> bool { self.debug }\n}\n"},
        {"app.rs", "mod config;\n\nfn run() -> bool {\n"
                   "    let cfg = config::Config::default();\n    cfg.is_debug()\n}\n"}};
    ASSERT_TRUE(lrp_assert_calls(f, 2, 1, "rust/S4/static_method"));
    PASS();
}

/* S5 — Rust chained method call. */
TEST(lrp_rust_s5_chained) {
    static const RFile f[] = {
        {"builder.rs", "pub struct Builder { items: Vec<i32> }\n\n"
                       "impl Builder {\n"
                       "    pub fn new() -> Self { Builder { items: vec![] } }\n"
                       "    pub fn add(mut self, x: i32) -> Self { self.items.push(x); self }\n"
                       "    pub fn build(self) -> Vec<i32> { self.items }\n}\n"},
        {"main.rs", "mod builder;\n\nfn run() -> Vec<i32> {\n"
                    "    builder::Builder::new().add(1).add(2).build()\n}\n"}};
    ASSERT_TRUE(lrp_assert_calls(f, 2, 1, "rust/S5/chained"));
    PASS();
}

/* S6 — Rust trait method call on concrete type. */
TEST(lrp_rust_s6_trait_method) {
    /* Trait Display is defined in display.rs; Dog implements it in dog.rs.
     * run() in main.rs calls d.show() on a Dog where show() comes from the trait. */
    static const RFile f[] = {
        {"display.rs", "pub trait Display {\n    fn show(&self) -> String;\n}\n"},
        {"dog.rs", "mod display;\n\npub struct Dog { pub name: String }\n\n"
                   "impl display::Display for Dog {\n"
                   "    fn show(&self) -> String { self.name.clone() }\n}\n"},
        {"main.rs", "mod dog;\n\nfn run(d: &dog::Dog) -> String {\n    d.show()\n}\n"}};
    ASSERT_TRUE(lrp_assert_calls(f, 3, 1, "rust/S6/trait_method"));
    PASS();
}

/* S7 — Rust generic function call. */
TEST(lrp_rust_s7_generic) {
    static const RFile f[] = {
        {"algo.rs", "pub fn max_of<T: PartialOrd>(a: T, b: T) -> T {\n"
                    "    if a > b { a } else { b }\n}\n"},
        {"main.rs", "mod algo;\n\nfn run(x: i32, y: i32) -> i32 {\n    algo::max_of(x, y)\n}\n"}};
    ASSERT_TRUE(lrp_assert_calls(f, 2, 1, "rust/S7/generic"));
    PASS();
}

/* S8 — Rust field method call. */
TEST(lrp_rust_s8_field_call) {
    static const RFile f[] = {
        {"logger.rs", "pub struct Logger;\n\nimpl Logger {\n"
                      "    pub fn log(&self, msg: &str) { let _ = msg; }\n}\n"},
        {"service.rs", "mod logger;\n\npub struct Service { pub logger: logger::Logger }\n\n"
                       "impl Service {\n"
                       "    pub fn run(&self, msg: &str) { self.logger.log(msg); }\n}\n"}};
    ASSERT_TRUE(lrp_assert_calls(f, 2, 1, "rust/S8/field_call"));
    PASS();
}

/* Cross-file call hidden inside format!'s token tree. The visible() control
 * proves the target and ordinary cross-file resolution are present; hidden()
 * requires the Rust LSP's semantic result to be paired with a synthetic
 * CBMCall carrier before pass_calls can materialize the exact graph edge. */
TEST(lrp_rust_crossfile_macro_hidden_call_carrier) {
    static const RFile f[] = {
        {"lib.rs", "pub fn render() -> &'static str { \"ok\" }\n"},
        {"main.rs", "mod lib;\n\n"
                    "pub fn visible() -> &'static str { lib::render() }\n\n"
                    "pub fn hidden() -> String { format!(\"{}\", lib::render()) }\n"}};

    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, f, 2);
    int visible_to_render = lrp_exact_calls_by_name(store, lp.project, "visible", "render");
    int hidden_to_render = lrp_exact_calls_by_name(store, lp.project, "hidden", "render");
    if (visible_to_render != 1 || hidden_to_render != 1) {
        fprintf(stderr,
                "  [LRP] rust/macro_hidden_carrier visible->render=%d "
                "hidden->render=%d (expected 1 each)\n",
                visible_to_render, hidden_to_render);
        lrp_diag(store, lp.project, "rust/macro_hidden_carrier");
    }
    rh_cleanup(&lp, store);

    ASSERT_EQ(visible_to_render, 1); /* ordinary-call control */
    ASSERT_EQ(hidden_to_render, 1);  /* synthetic carrier regression guard */
    PASS();
}

/* ── C# ─────────────────────────────────────────────────────────── */

/* S1 — C# cross-file plain static call. */
TEST(lrp_csharp_s1_crossfile_call) {
    static const RFile f[] = {
        {"Util.cs", "namespace App {\n    class Util {\n"
                    "        public static int Square(int x) { return x * x; }\n    }\n}\n"},
        {"Main.cs", "namespace App {\n    class Main {\n"
                    "        public int Run(int n) { return Util.Square(n); }\n    }\n}\n"}};
    ASSERT_TRUE(lrp_assert_calls(f, 2, 1, "csharp/S1/crossfile_call"));
    PASS();
}

/* S2 — C# method dispatch on typed instance. */
TEST(lrp_csharp_s2_method_dispatch) {
    static const RFile f[] = {
        {"Counter.cs", "namespace App {\n    class Counter {\n        private int n = 0;\n"
                       "        public void Inc() { n++; }\n        public int Value() { return n; "
                       "}\n    }\n}\n"},
        {"Runner.cs",
         "namespace App {\n    class Runner {\n"
         "        public int Run() {\n            var c = new Counter();\n"
         "            c.Inc();\n            return c.Value();\n        }\n    }\n}\n"}};
    ASSERT_TRUE(lrp_assert_calls(f, 2, 1, "csharp/S2/method_dispatch"));
    PASS();
}

/* S3 — C# constructor call (new T()). */
TEST(lrp_csharp_s3_constructor) {
    static const RFile f[] = {
        {"Widget.cs", "namespace App {\n    class Widget {\n        public string Name;\n"
                      "        public Widget(string name) { Name = name; }\n"
                      "        public string Label() { return Name; }\n    }\n}\n"},
        {"Factory.cs",
         "namespace App {\n    class Factory {\n"
         "        public Widget Make(string name) { return new Widget(name); }\n    }\n}\n"}};
    ASSERT_TRUE(lrp_assert_calls(f, 2, 1, "csharp/S3/constructor"));
    PASS();
}

/* S4 — C# static method call. */
TEST(lrp_csharp_s4_static_method) {
    static const RFile f[] = {
        {"MathHelper.cs",
         "namespace App {\n    class MathHelper {\n"
         "        public static int Clamp(int v, int lo, int hi) {\n"
         "            return v < lo ? lo : v > hi ? hi : v;\n        }\n    }\n}\n"},
        {"App.cs",
         "namespace App {\n    class AppEntry {\n"
         "        public int Run(int n) { return MathHelper.Clamp(n, 0, 100); }\n    }\n}\n"}};
    ASSERT_TRUE(lrp_assert_calls(f, 2, 1, "csharp/S4/static_method"));
    PASS();
}

/* S5 — C# chained method call. */
TEST(lrp_csharp_s5_chained) {
    static const RFile f[] = {
        {"Builder.cs", "namespace App {\n    using System.Collections.Generic;\n"
                       "    class Builder {\n        private List<int> items = new List<int>();\n"
                       "        public Builder Add(int x) { items.Add(x); return this; }\n"
                       "        public List<int> Build() { return items; }\n    }\n}\n"},
        {"Main.cs",
         "namespace App {\n    using System.Collections.Generic;\n"
         "    class Main {\n        public List<int> Run() {\n"
         "            return new Builder().Add(1).Add(2).Build();\n        }\n    }\n}\n"}};
    ASSERT_TRUE(lrp_assert_calls(f, 2, 1, "csharp/S5/chained"));
    PASS();
}

/* S6 — C# inherited method call. */
TEST(lrp_csharp_s6_inherited_method) {
    static const RFile f[] = {
        {"Base.cs", "namespace App {\n    class Base {\n"
                    "        public virtual string Describe() { return \"base\"; }\n    }\n}\n"},
        {"Child.cs", "namespace App {\n    class Child : Base {\n"
                     "        public string Run() { return Describe(); }\n    }\n}\n"}};
    ASSERT_TRUE(lrp_assert_calls(f, 2, 1, "csharp/S6/inherited_method"));
    PASS();
}

/* S7 — C# generic method call. */
TEST(lrp_csharp_s7_generic) {
    static const RFile f[] = {
        {"Container.cs",
         "namespace App {\n    using System.Collections.Generic;\n"
         "    class Container {\n"
         "        public static T First<T>(List<T> xs) {\n"
         "            return xs.Count > 0 ? xs[0] : default;\n        }\n    }\n}\n"},
        {"App.cs", "namespace App {\n    using System.Collections.Generic;\n"
                   "    class AppEntry {\n"
                   "        public string Run() {\n"
                   "            var xs = new List<string> { \"hello\" };\n"
                   "            return Container.First(xs);\n        }\n    }\n}\n"}};
    ASSERT_TRUE(lrp_assert_calls(f, 2, 1, "csharp/S7/generic"));
    PASS();
}

/* S8 — C# field-type-hint (this.field.method()). */
TEST(lrp_csharp_s8_field_type_hint) {
    static const RFile f[] = {
        {"Logger.cs", "namespace App {\n    class Logger {\n"
                      "        public void Log(string msg) { }\n    }\n}\n"},
        {"Service.cs", "namespace App {\n    class Service {\n"
                       "        private Logger logger = new Logger();\n"
                       "        public void Run(string msg) { logger.Log(msg); }\n    }\n}\n"}};
    ASSERT_TRUE(lrp_assert_calls(f, 2, 1, "csharp/S8/field_type_hint"));
    PASS();
}

/* ── Type references and constructors against a same-named decoy ───── */

/* Edges of `edge_type` from the one node whose QN ends in `source_suffix` to
 * nodes whose QN ends in `target_suffix`; -1 when the source is not unique. */
static int lrp_edges_by_qn_suffix(cbm_store_t *store, const char *project, const char *edge_type,
                                  const char *source_suffix, const char *target_suffix) {
    if (!store) {
        return -1;
    }
    cbm_node_t *sources = NULL;
    int source_count = 0;
    if (cbm_store_find_nodes_by_qn_suffix(store, project, source_suffix, &sources, &source_count) !=
            CBM_STORE_OK ||
        source_count != 1) {
        cbm_store_free_nodes(sources, source_count);
        return -1;
    }
    int64_t source_id = sources[0].id;
    cbm_store_free_nodes(sources, source_count);

    cbm_edge_t *edges = NULL;
    int edge_count = 0;
    if (cbm_store_find_edges_by_source_type(store, source_id, edge_type, &edges, &edge_count) !=
        CBM_STORE_OK) {
        return -1;
    }
    int matches = 0;
    for (int i = 0; i < edge_count; i++) {
        cbm_node_t target = {0};
        if (cbm_store_find_node_by_id(store, edges[i].target_id, &target) != CBM_STORE_OK) {
            continue;
        }
        size_t qn_length = target.qualified_name ? strlen(target.qualified_name) : 0;
        size_t length = strlen(target_suffix);
        if (qn_length > length && target.qualified_name[qn_length - length - 1] == '.' &&
            strcmp(target.qualified_name + qn_length - length, target_suffix) == 0) {
            matches++;
        }
        cbm_node_free_fields(&target);
    }
    cbm_store_free_edges(edges, edge_count);
    return matches;
}

/* A duplicate type name must not let the unique-name fallback hide the namespace
 * the file imports. */
TEST(lrp_csharp_usage_type_with_decoy) {
    static const RFile f[] = {
        {"a/Types.cs", "namespace First {\n    public class Config { public int Selected; }\n}\n"},
        {"b/Types.cs", "namespace Second {\n    public class Config { public int Decoy; }\n}\n"},
        {"Main.cs", "using First;\nnamespace App {\n    class Chooser {\n"
                    "        public int Choose(Config cfg) { return cfg.Selected; }\n    }\n}\n"}};
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, f, 3);
    int exact = lrp_edges_by_qn_suffix(store, lp.project, "USAGE", "Chooser.Choose",
                                       "a.Types.Config");
    int decoy = lrp_edges_by_qn_suffix(store, lp.project, "USAGE", "Chooser.Choose",
                                       "b.Types.Config");
    rh_cleanup(&lp, store);
    ASSERT_EQ(exact, 1);
    ASSERT_EQ(decoy, 0);
    PASS();
}

TEST(lrp_cpp_usage_type_with_decoy) {
    static const RFile f[] = {
        {"a/types.h", "struct Config { int selected; };\n"},
        {"b/types.h", "struct Config { int decoy; };\n"},
        {"main.cpp", "#include \"a/types.h\"\nint choose(Config *cfg) { return cfg->selected; }\n"}};
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, f, 3);
    int exact = lrp_edges_by_qn_suffix(store, lp.project, "USAGE", "main.choose", "a.types.Config");
    int decoy = lrp_edges_by_qn_suffix(store, lp.project, "USAGE", "main.choose", "b.types.Config");
    rh_cleanup(&lp, store);
    ASSERT_EQ(exact, 1);
    ASSERT_EQ(decoy, 0);
    PASS();
}

/* `new T()` binds only to a constructor the class declares itself: B declares
 * none, so MakeB calls the class B and never the inherited A.A; C declares its
 * own, so MakeC calls C.C. */
TEST(lrp_csharp_subclass_constructor_own_only) {
    static const RFile f[] = {
        {"Main.cs", "namespace App {\n"
                    "    class A { public bool Ready; public A() { Ready = true; } }\n"
                    "    class B : A { public int Go() { return 1; } }\n"
                    "    class C : A { public C() { Ready = false; } }\n"
                    "    class Factory {\n"
                    "        public B MakeB() { return new B(); }\n"
                    "        public C MakeC() { return new C(); }\n"
                    "    }\n}\n"}};
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, f, 1);
    const char *p = lp.project;
    int b_class = lrp_edges_by_qn_suffix(store, p, "CALLS", "Factory.MakeB", "Main.B");
    int b_base = lrp_edges_by_qn_suffix(store, p, "CALLS", "Factory.MakeB", "Main.A.A");
    int c_own = lrp_edges_by_qn_suffix(store, p, "CALLS", "Factory.MakeC", "Main.C.C");
    int c_base = lrp_edges_by_qn_suffix(store, p, "CALLS", "Factory.MakeC", "Main.A.A");
    rh_cleanup(&lp, store);
    ASSERT_EQ(b_class, 1);
    ASSERT_EQ(b_base, 0);
    ASSERT_EQ(c_own, 1);
    ASSERT_EQ(c_base, 0);
    PASS();
}

SUITE(lsp_resolution_probe) {
    RUN_TEST(lrp_c_s1_crossfile_call);
    RUN_TEST(lrp_c_s2_funcptr_in_struct);
    RUN_TEST(lrp_c_s3_constructor);
    RUN_TEST(lrp_c_s4_static_local);
    RUN_TEST(lrp_c_s5_chained_deref);
    RUN_TEST(lrp_c_s6_base_method);
    RUN_TEST(lrp_c_s7_generic_callback);
    RUN_TEST(lrp_c_s8_field_call);
    RUN_TEST(lrp_cpp_s1_crossfile_call);
    RUN_TEST(lrp_cpp_s2_method_dispatch);
    RUN_TEST(lrp_cpp_s3_constructor);
    RUN_TEST(lrp_cpp_s4_static_method);
    RUN_TEST(lrp_cpp_s5_chained);
    RUN_TEST(lrp_cpp_s6_virtual_inherited);
    RUN_TEST(lrp_cpp_s7_template);
    RUN_TEST(lrp_cpp_s8_field_call);
    RUN_TEST(lrp_rust_s1_crossfile_call);
    RUN_TEST(lrp_rust_s2_method_dispatch);
    RUN_TEST(lrp_rust_s3_constructor);
    RUN_TEST(lrp_rust_s4_static_method);
    RUN_TEST(lrp_rust_s5_chained);
    RUN_TEST(lrp_rust_s6_trait_method);
    RUN_TEST(lrp_rust_s7_generic);
    RUN_TEST(lrp_rust_s8_field_call);
    RUN_TEST(lrp_rust_crossfile_macro_hidden_call_carrier);
    RUN_TEST(lrp_csharp_s1_crossfile_call);
    RUN_TEST(lrp_csharp_s2_method_dispatch);
    RUN_TEST(lrp_csharp_s3_constructor);
    RUN_TEST(lrp_csharp_s4_static_method);
    RUN_TEST(lrp_csharp_s5_chained);
    RUN_TEST(lrp_csharp_s6_inherited_method);
    RUN_TEST(lrp_csharp_s7_generic);
    RUN_TEST(lrp_csharp_s8_field_type_hint);
    RUN_TEST(lrp_csharp_usage_type_with_decoy);
    RUN_TEST(lrp_cpp_usage_type_with_decoy);
    RUN_TEST(lrp_csharp_subclass_constructor_own_only);
}
