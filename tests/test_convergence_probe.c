/*
 * test_convergence_probe.c — Corners of the graph no other suite covers: reads and
 * writes of globals, closures, recursion, async calls, operator overloads, trait
 * objects, enum methods, nested classes, constants, macros, properties.
 */
#include "test_framework.h"
#include "repro/repro_harness.h"

/* Count edges of `edge_type`; -1 on DB error. */
static int cp_edges(cbm_store_t *store, const char *project, const char *edge_type) {
    if (!store) return -1;
    return cbm_store_count_edges_by_type(store, project, edge_type);
}

/* Count nodes with a given label. */
static int cp_count_label(cbm_store_t *store, const char *project, const char *label) {
    if (!store) return -1;
    cbm_node_t *nodes = NULL;
    int count = 0;
    if (cbm_store_find_nodes_by_label(store, project, label, &nodes, &count) != CBM_STORE_OK)
        return -1;
    cbm_store_free_nodes(nodes, count);
    return count;
}

/* Diagnostic edge histogram (stderr only, so test output stays clean). */
static const char *CP_ALL_EDGE_TYPES[] = {
    "CALLS",      "CALL_REFERENCE", "CONTAINS_FILE", "CONTAINS_FOLDER", "DECORATES", "DEFINES",
    "IMPLEMENTS", "DEFINES_METHOD", "IMPORTS",       "INHERITS",        "OVERRIDE",  "READS",
    "RAISES",     "THROWS",         "USAGE",         "WRITES",          NULL};

static void cp_diag(cbm_store_t *store, const char *project, const char *label) {
    if (!store) { fprintf(stderr, "  [CP] %s: no graph DB\n", label); return; }
    char line[640] = {0};
    for (int i = 0; CP_ALL_EDGE_TYPES[i]; i++) {
        int c = cbm_store_count_edges_by_type(store, project, CP_ALL_EDGE_TYPES[i]);
        if (c > 0 && strlen(line) < sizeof(line) - 48) {
            char one[56];
            snprintf(one, sizeof(one), "%s=%d ", CP_ALL_EDGE_TYPES[i], c);
            strncat(line, one, sizeof(line) - strlen(line) - 1);
        }
    }
    fprintf(stderr, "  [CP] %s edges=[%s]\n", label, line[0] ? line : "(none)");
}

/* Index `files` and return whether the graph has at least `min` edges of the type. */
static bool cp_edges_at_least(const RFile *files, int nfiles, const char *edge_type, int min) {
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, files, nfiles);
    int got = cp_edges(store, lp.project, edge_type);
    if (got < min) {
        cp_diag(store, lp.project, files[0].name);
    }
    rh_cleanup(&lp, store);
    return got >= min;
}

/* B4 — C#: static field read/write. */
TEST(cp_reads_writes_cs_static_field) {
    static const RFile f[] = {
        {"Registry.cs",
         "namespace App {\n    class Registry {\n"
         "        private static int _count = 0;\n\n"
         "        public static void Register() { _count++; }\n\n"
         "        public static int Count() { return _count; }\n    }\n}\n"}};
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, f, 1);
    int reads  = cp_edges(store, lp.project, "READS");
    int writes = cp_edges(store, lp.project, "WRITES");
    if (reads < 1 && writes < 1)
        cp_diag(store, lp.project, "reads_writes/cs_static_field");
    rh_cleanup(&lp, store);
    ASSERT_TRUE(reads >= 1 || writes >= 1);
    PASS();
}

/* ── D2: Recursive calls ─────────────────────────────────────────── */

/* D2c — Rust recursive function. */
TEST(cp_recursive_rust) {
    static const RFile f[] = {
        {"math.rs",
         "pub fn sum(n: u64) -> u64 {\n"
         "    if n == 0 { return 0; }\n    n + sum(n - 1)\n}\n\n"
         "pub fn run() -> u64 { sum(5) }\n"}};
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, f, 1);
    int calls = cp_edges(store, lp.project, "CALLS");
    if (calls < 1) cp_diag(store, lp.project, "recursive/rust");
    rh_cleanup(&lp, store);
    ASSERT_TRUE(calls >= 1);  /* run->sum (self-loop sum->sum suppressed by design) */
    PASS();
}

/* ── D3: Async/await call resolution ─────────────────────────────── */

/* D3c — C# async Task / await. */
TEST(cp_async_csharp_task) {
    static const RFile f[] = {
        {"Svc.cs",
         "using System.Threading.Tasks;\n\nnamespace App {\n"
         "    class Svc {\n"
         "        async Task<string> FetchAsync(string url) {\n"
         "            await Task.Delay(0);\n            return url;\n        }\n\n"
         "        async Task<string> RunAsync(string url) {\n"
         "            return await FetchAsync(url);\n        }\n    }\n}\n"}};
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, f, 1);
    int calls = cp_edges(store, lp.project, "CALLS");
    if (calls < 1) cp_diag(store, lp.project, "async/csharp_task");
    rh_cleanup(&lp, store);
    ASSERT_TRUE(calls >= 1);
    PASS();
}

/* D3d — Rust .await on an async fn. */
TEST(cp_async_rust_await) {
    static const RFile f[] = {
        {"svc.rs",
         "async fn fetch(url: &str) -> String { url.to_string() }\n\n"
         "async fn run(url: &str) -> String {\n    fetch(url).await\n}\n"}};
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, f, 1);
    int calls   = cp_edges(store, lp.project, "CALLS");
    int fn_count = cp_count_label(store, lp.project, "Function");
    if (calls < 1) cp_diag(store, lp.project, "async/rust_await");
    rh_cleanup(&lp, store);
    ASSERT_TRUE(fn_count >= 2);  /* async fns must still become Function nodes */
    ASSERT_TRUE(calls >= 1);
    PASS();
}

/* ── D4: Operator-overload / index-operator calls ────────────────── */

/* D4b — Rust Add trait operator overload. */
TEST(cp_operator_rust_add) {
    static const RFile f[] = {
        {"point.rs",
         "use std::ops::Add;\n\n"
         "#[derive(Clone, Copy)]\npub struct Point { pub x: i32, pub y: i32 }\n\n"
         "impl Add for Point {\n    type Output = Point;\n\n"
         "    fn add(self, other: Point) -> Point {\n"
         "        Point { x: self.x + other.x, y: self.y + other.y }\n    }\n}\n\n"
         "pub fn combine(a: Point, b: Point) -> Point { a + b }\n"}};
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, f, 1);
    int calls = cp_edges(store, lp.project, "CALLS");
    if (calls < 1) cp_diag(store, lp.project, "operator/rust_add");
    rh_cleanup(&lp, store);
    ASSERT_TRUE(calls >= 1);
    PASS();
}

/* ── D5: Calls through interface/trait objects ───────────────────── */

/* D5b — Rust dyn Trait dispatch. */
TEST(cp_interface_dispatch_rust_dyn) {
    static const RFile f[] = {
        {"shapes.rs",
         "pub trait Shape {\n    fn area(&self) -> f64;\n    fn perimeter(&self) -> f64;\n}\n\n"
         "pub struct Circle { pub r: f64 }\n\n"
         "impl Shape for Circle {\n"
         "    fn area(&self) -> f64 { std::f64::consts::PI * self.r * self.r }\n"
         "    fn perimeter(&self) -> f64 { 2.0 * std::f64::consts::PI * self.r }\n}\n\n"
         "pub fn describe(s: &dyn Shape) -> f64 { s.area() + s.perimeter() }\n\n"
         "pub fn run() -> f64 {\n    let c = Circle { r: 5.0 };\n    describe(&c)\n}\n"}};
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, f, 1);
    int calls = cp_edges(store, lp.project, "CALLS");
    if (calls < 1) cp_diag(store, lp.project, "interface_dispatch/rust_dyn");
    rh_cleanup(&lp, store);
    ASSERT_TRUE(calls >= 1);
    PASS();
}

/* ── D6: Calls on enum / sealed-class variant methods ────────────── */

/* D6b — Rust enum with impl. */
TEST(cp_enum_variant_rust_impl) {
    static const RFile f[] = {
        {"direction.rs",
         "pub enum Direction { North, South, East, West }\n\n"
         "impl Direction {\n"
         "    pub fn label(&self) -> &str {\n        match self {\n"
         "            Direction::North => \"N\", Direction::South => \"S\",\n"
         "            Direction::East  => \"E\", Direction::West  => \"W\",\n"
         "        }\n    }\n"
         "    pub fn opposite(&self) -> Direction {\n        match self {\n"
         "            Direction::North => Direction::South,\n"
         "            Direction::South => Direction::North,\n"
         "            Direction::East  => Direction::West,\n"
         "            Direction::West  => Direction::East,\n"
         "        }\n    }\n}\n\n"
         "pub fn describe(d: Direction) -> String {\n"
         "    format!(\"{} (opp: {})\", d.label(), d.opposite().label())\n}\n"}};
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, f, 1);
    int calls   = cp_edges(store, lp.project, "CALLS");
    int methods = cp_count_label(store, lp.project, "Method");
    if (calls < 1) cp_diag(store, lp.project, "enum_variant/rust_impl");
    rh_cleanup(&lp, store);
    ASSERT_TRUE(methods >= 1);  /* label + opposite must be Method nodes */
    ASSERT_TRUE(calls >= 1);
    PASS();
}

/* ── E1: Nested classes ──────────────────────────────────────────── */

/* E1c — C# nested class. */
TEST(cp_nested_class_csharp) {
    static const RFile f[] = {
        {"Outer.cs",
         "namespace App {\n    class Outer {\n        private int x;\n\n"
         "        class Inner {\n            private int y;\n"
         "            public int Value() { return y; }\n        }\n\n"
         "        public int Run() {\n            var i = new Inner();\n"
         "            return i.Value();\n        }\n    }\n}\n"}};
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, f, 1);
    int classes = cp_count_label(store, lp.project, "Class");
    if (classes < 1) cp_diag(store, lp.project, "nested_class/csharp");
    rh_cleanup(&lp, store);
    ASSERT_TRUE(classes >= 1);
    PASS();
}

/* ── E3: Top-level constants ─────────────────────────────────────── */

/* E3b — Rust const and static. */
TEST(cp_constant_rust_const_static) {
    static const RFile f[] = {
        {"limits.rs",
         "pub const MAX_RETRIES: u32 = 3;\npub const BASE_URL: &str = \"https://api.example.com\";\n"
         "pub static COUNTER: std::sync::atomic::AtomicU32 = "
         "std::sync::atomic::AtomicU32::new(0);\n\n"
         "pub fn should_retry(n: u32) -> bool { n < MAX_RETRIES }\n"}};
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, f, 1);
    int fn_count = cp_count_label(store, lp.project, "Function");
    int total    = store ? cbm_store_count_nodes(store, lp.project) : -1;
    if (fn_count < 1) cp_diag(store, lp.project, "constant/rust_const_static");
    rh_cleanup(&lp, store);
    ASSERT_TRUE(fn_count >= 1);  /* should_retry must be a Function node */
    ASSERT_TRUE(total >= 1);
    PASS();
}

/* ── E4: Macro-defined symbols ───────────────────────────────────── */

/* E4a — Rust macro_rules!. */
TEST(cp_macro_rust_macro_rules) {
    static const RFile f[] = {
        {"macros.rs",
         "macro_rules! add_two {\n    ($x:expr) => { $x + 2 };\n}\n\n"
         "macro_rules! log_error {\n    ($msg:expr) => { eprintln!(\"ERROR: {}\", $msg); };\n}\n\n"
         "pub fn run(x: i32) -> i32 {\n    add_two!(x)\n}\n"}};
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, f, 1);
    int fn_count = cp_count_label(store, lp.project, "Function");
    int total    = store ? cbm_store_count_nodes(store, lp.project) : -1;
    if (fn_count < 1) cp_diag(store, lp.project, "macro/rust_macro_rules");
    rh_cleanup(&lp, store);
    ASSERT_TRUE(fn_count >= 1);  /* run() must be a Function node */
    ASSERT_TRUE(total >= 1);
    PASS();
}

/* E4b — C function-like #define macro. */
TEST(cp_macro_c_define) {
    static const RFile f[] = {
        {"math.c",
         "#define SQUARE(x) ((x) * (x))\n"
         "#define MAX(a, b) ((a) > (b) ? (a) : (b))\n"
         "#define CLAMP(v, lo, hi) MAX(lo, MIN(v, hi))\n\n"
         "int run(int x) {\n    return SQUARE(x) + MAX(x, 0);\n}\n"}};
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, f, 1);
    int fn_count = cp_count_label(store, lp.project, "Function");
    int total    = store ? cbm_store_count_nodes(store, lp.project) : -1;
    if (fn_count < 1) cp_diag(store, lp.project, "macro/c_define");
    rh_cleanup(&lp, store);
    ASSERT_TRUE(fn_count >= 1);  /* run() must be a Function node */
    ASSERT_TRUE(total >= 1);
    PASS();
}

/* ── E5: Property getters/setters ────────────────────────────────── */

/* E5b — C# property with get/set accessors. */
TEST(cp_property_csharp) {
    static const RFile f[] = {
        {"Person.cs",
         "namespace App {\n    class Person {\n        private string _name;\n"
         "        private int _age;\n\n"
         "        public string Name {\n            get { return _name; }\n"
         "            set { _name = value ?? throw new ArgumentNullException(); }\n        }\n\n"
         "        public int Age {\n"
         "            get { return _age; }\n"
         "            set { _age = value >= 0 ? value : throw new ArgumentOutOfRangeException(); }\n"
         "        }\n\n"
         "        public string Describe() { return $\"{_name}, age {_age}\"; }\n    }\n}\n"}};
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, f, 1);
    int classes = cp_count_label(store, lp.project, "Class");
    int methods = cp_count_label(store, lp.project, "Method");
    if (classes < 1) cp_diag(store, lp.project, "property/csharp");
    rh_cleanup(&lp, store);
    ASSERT_TRUE(classes >= 1);
    ASSERT_TRUE(methods >= 1);  /* Describe() at minimum */
    PASS();
}

/* A body-level read or write of a file-scope variable. */
TEST(cp_reads_writes_c_global) {
    static const RFile f[] = {{"counter.c", "static int count;\n\n"
                                            "void increment(void) { count += 1; }\n"
                                            "int get(void) { return count; }\n"
                                            "void reset(void) { count = 0; }\n"}};
    ASSERT_TRUE(cp_edges_at_least(f, 1, "WRITES", 2));
    ASSERT_TRUE(cp_edges_at_least(f, 1, "READS", 1) || cp_edges_at_least(f, 1, "USAGE", 1));
    PASS();
}

/* A call inside a lambda or closure belongs to a caller of the graph. */
TEST(cp_closure_calls_named_function) {
    static const RFile cpp[] = {{"ops.cpp", "int square(int x) { return x * x; }\n"
                                            "int apply(int n) {\n"
                                            "    auto f = [](int v) { return square(v); };\n"
                                            "    return f(n);\n}\n"}};
    static const RFile cs[] = {{"Ops.cs", "using System;\nclass Ops {\n"
                                          "    static int Square(int x) { return x * x; }\n"
                                          "    static int Apply(int n) {\n"
                                          "        Func<int, int> f = v => Square(v);\n"
                                          "        return f(n);\n    }\n}\n"}};
    static const RFile rs[] = {{"ops.rs", "fn square(x: i32) -> i32 { x * x }\n"
                                          "pub fn apply(n: i32) -> i32 {\n"
                                          "    let f = |v| square(v);\n    f(n)\n}\n"}};
    ASSERT_TRUE(cp_edges_at_least(cpp, 1, "CALLS", 1));
    ASSERT_TRUE(cp_edges_at_least(cs, 1, "CALLS", 1));
    ASSERT_TRUE(cp_edges_at_least(rs, 1, "CALLS", 1));
    PASS();
}

/* A recursive function keeps its ordinary caller's edge. */
TEST(cp_recursive_c_and_csharp) {
    static const RFile c[] = {{"fib.c", "int fib(int n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }\n"
                                        "int run(void) { return fib(5); }\n"}};
    static const RFile cs[] = {
        {"Fib.cs", "class Fib {\n"
                   "    static int Calc(int n) { return n < 2 ? n : Calc(n - 1) + Calc(n - 2); }\n"
                   "    static int Run() { return Calc(5); }\n}\n"}};
    ASSERT_TRUE(cp_edges_at_least(c, 1, "CALLS", 1));
    ASSERT_TRUE(cp_edges_at_least(cs, 1, "CALLS", 1));
    PASS();
}

TEST(cp_nested_class_cpp) {
    static const RFile f[] = {{"graph.hpp", "class Graph {\npublic:\n"
                                            "    class Node {\n    public:\n"
                                            "        int id() const { return 1; }\n    };\n"
                                            "    int size() const { return 0; }\n};\n"}};
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, f, 1);
    int classes = cp_count_label(store, lp.project, "Class");
    int methods = cp_edges(store, lp.project, "DEFINES_METHOD");
    rh_cleanup(&lp, store);
    ASSERT_EQ(classes, 2);
    ASSERT_EQ(methods, 2);
    PASS();
}

SUITE(convergence_probe) {
    RUN_TEST(cp_reads_writes_cs_static_field);
    RUN_TEST(cp_recursive_rust);
    RUN_TEST(cp_async_csharp_task);
    RUN_TEST(cp_async_rust_await);
    RUN_TEST(cp_operator_rust_add);
    RUN_TEST(cp_interface_dispatch_rust_dyn);
    RUN_TEST(cp_enum_variant_rust_impl);
    RUN_TEST(cp_nested_class_csharp);
    RUN_TEST(cp_constant_rust_const_static);
    RUN_TEST(cp_macro_rust_macro_rules);
    RUN_TEST(cp_macro_c_define);
    RUN_TEST(cp_property_csharp);
    RUN_TEST(cp_reads_writes_c_global);
    RUN_TEST(cp_closure_calls_named_function);
    RUN_TEST(cp_recursive_c_and_csharp);
    RUN_TEST(cp_nested_class_cpp);
}
