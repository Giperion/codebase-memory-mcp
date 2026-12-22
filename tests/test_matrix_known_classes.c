/*
 * test_matrix_known_classes.c — Constructors, operator overloads, attributes and
 * async calls: one small same-file project per language and construct.
 */
#include "test_framework.h"
#include "repro/repro_harness.h"

static const char *MKC_ALL_EDGE_TYPES[] = {
    "CALLS",      "CALL_REFERENCE", "CONTAINS_FILE", "CONTAINS_FOLDER", "DECORATES", "DEFINES",
    "IMPLEMENTS", "DEFINES_METHOD", "IMPORTS",       "INHERITS",        "OVERRIDE",  "READS",
    "RAISES",     "THROWS",         "USAGE",         "WRITES",          NULL};

static void mkc_diag(cbm_store_t *store, const char *project, const char *label) {
    if (!store) {
        fprintf(stderr, "    [MKC] %s: no graph DB\n", label);
        return;
    }
    char line[512] = {0};
    for (int i = 0; MKC_ALL_EDGE_TYPES[i]; i++) {
        int c = cbm_store_count_edges_by_type(store, project, MKC_ALL_EDGE_TYPES[i]);
        if (c > 0 && strlen(line) < sizeof(line) - 40) {
            char one[48];
            snprintf(one, sizeof(one), "%s=%d ", MKC_ALL_EDGE_TYPES[i], c);
            strncat(line, one, sizeof(line) - strlen(line) - 1);
        }
    }
    fprintf(stderr, "    [MKC] %s edges=[%s]\n", label, line[0] ? line : "(none)");
}

/* Index files, return whether edge_type appears >= floor times. */
static int mkc_edge(const RFile *files, int nfiles, const char *edge_type, int floor,
                    const char *label) {
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, files, nfiles);
    int got = store ? cbm_store_count_edges_by_type(store, lp.project, edge_type) : -1;
    if (got < floor) {
        fprintf(stderr, "  [MKC] %s FAIL %s=%d expected>=%d\n", label, edge_type, got, floor);
        mkc_diag(store, lp.project, label);
    }
    rh_cleanup(&lp, store);
    return got >= floor;
}

/* Nodes carrying `label` whose qualified name ends with `qn_suffix`. */
static int mkc_label_nodes_by_qn_suffix(cbm_store_t *store, const char *project, const char *label,
                                        const char *qn_suffix) {
    cbm_node_t *nodes = NULL;
    int count = 0;
    if (!store || cbm_store_find_nodes_by_qn_suffix(store, project, qn_suffix, &nodes, &count) !=
                      CBM_STORE_OK) {
        return -1;
    }
    int matches = 0;
    for (int i = 0; i < count; i++) {
        if (nodes[i].label && strcmp(nodes[i].label, label) == 0) {
            matches++;
        }
    }
    cbm_store_free_nodes(nodes, count);
    return matches;
}

/* Edges of `edge_type` from the one node ending in `source_suffix` to nodes named
 * `target_name`. -1 when the suffix names no node or more than one, so a missing
 * source node is told apart from a missing edge. A per-type total cannot see
 * WHICH scope a call was attributed to. The target is matched by name so a
 * constructor call counts whether it binds the type or its constructor. */
static int mkc_edges_from_suffix_to_name(cbm_store_t *store, const char *project,
                                         const char *edge_type, const char *source_suffix,
                                         const char *target_name) {
    cbm_node_t *sources = NULL;
    int source_count = 0;
    if (!store ||
        cbm_store_find_nodes_by_qn_suffix(store, project, source_suffix, &sources, &source_count) !=
            CBM_STORE_OK ||
        source_count != 1) {
        cbm_store_free_nodes(sources, source_count);
        return -1;
    }
    cbm_edge_t *edges = NULL;
    int edge_count = 0;
    int matches = -1;
    if (cbm_store_find_edges_by_source_type(store, sources[0].id, edge_type, &edges, &edge_count) ==
        CBM_STORE_OK) {
        matches = 0;
        for (int i = 0; i < edge_count; i++) {
            cbm_node_t target = {0};
            if (cbm_store_find_node_by_id(store, edges[i].target_id, &target) == CBM_STORE_OK &&
                target.name && strcmp(target.name, target_name) == 0) {
                matches++;
            }
            cbm_node_free_fields(&target);
        }
    }
    cbm_store_free_edges(edges, edge_count);
    cbm_store_free_nodes(sources, source_count);
    return matches;
}

/* C1-E: C++ — same-file constructor call (no cross-file complication). */
TEST(mkc_c1_cpp_constructor_samefile) {
    static const RFile f[] = {{"counter.cpp", "class Counter {\npublic:\n"
                                                 "    int n;\n"
                                                 "    Counter(int start) : n(start) {}\n"
                                                 "    int val() const { return n; }\n};\n\n"
                                                 "int run(int start) {\n"
                                                 "    Counter c(start);\n"
                                                 "    return c.val();\n"
                                                 "}\n"}};
    ASSERT_TRUE(mkc_edge(f, 1, "CALLS", 1, "c1/cpp/constructor_samefile"));
    PASS();
}

TEST(mkc_c1_rust_new_samefile) {
    static const RFile f[] = {
        {"point.rs",
         "pub struct Point { pub x: f64, pub y: f64 }\n\n"
         "impl Point {\n"
         "    pub fn new(x: f64, y: f64) -> Self { Point { x, y } }\n"
         "    pub fn dist(&self) -> f64 { (self.x * self.x + self.y * self.y).sqrt() }\n"
         "}\n\n"
         "pub fn run() -> f64 {\n"
         "    let p = Point::new(3.0, 4.0);\n"
         "    p.dist()\n"
         "}\n"}};
    ASSERT_TRUE(mkc_edge(f, 1, "CALLS", 1, "c1/rust/new_samefile"));
    PASS();
}

/* C2-A: C++ — operator+ overload. */
TEST(mkc_c2_cpp_operator_plus) {
    static const RFile f[] = {
        {"vec.cpp", "struct Vec2 {\n    float x, y;\n    Vec2(float x, float y): x(x), y(y){}\n"
                    "    Vec2 operator+(const Vec2 &o) const { return Vec2(x+o.x, y+o.y); }\n"
                    "    float dot(const Vec2 &o) const { return x*o.x + y*o.y; }\n};\n\n"
                    "float run(Vec2 a, Vec2 b) {\n"
                    "    Vec2 c = a + b;\n" /* operator+ call */
                    "    return c.dot(b);\n"
                    "}\n"}};
    ASSERT_TRUE(mkc_edge(f, 1, "CALLS", 2, "c2/cpp/operator_plus"));
    PASS();
}

/* C2-B: C++ — operator[] subscript overload. */
TEST(mkc_c2_cpp_operator_subscript) {
    static const RFile f[] = {{"arr.cpp", "struct IntArr {\n    int data[8];\n"
                                             "    int& operator[](int i) { return data[i]; }\n"
                                             "};\n\n"
                                             "int run(IntArr &a) {\n"
                                             "    return a[2];\n"
                                             "}\n"}};
    ASSERT_TRUE(mkc_edge(f, 1, "CALLS", 1, "c2/cpp/operator_subscript"));
    PASS();
}

/* C2-E: Rust — Add trait operator overload (a + b). */
TEST(mkc_c2_rust_add_trait) {
    static const RFile f[] = {{"vec.rs",
                                  "use std::ops::Add;\n\n"
                                  "#[derive(Clone, Copy)]\n"
                                  "pub struct Vec2 { pub x: f32, pub y: f32 }\n\n"
                                  "impl Add for Vec2 {\n"
                                  "    type Output = Self;\n"
                                  "    fn add(self, rhs: Self) -> Self {\n"
                                  "        Vec2 { x: self.x + rhs.x, y: self.y + rhs.y }\n"
                                  "    }\n"
                                  "}\n\n"
                                  "pub fn run(a: Vec2, b: Vec2) -> Vec2 {\n"
                                  "    a + b\n"
                                  "}\n"}};
    ASSERT_TRUE(mkc_edge(f, 1, "CALLS", 1, "c2/rust/add_trait"));
    PASS();
}

/* C2-G: C# — operator + overload.
 * green=guard: `operator+` is a Method of Vec2 with a node of its own, and the
 * constructor call in its body belongs to it. operator_declaration was no
 * function kind, so the operator had no node and `new Vec2(...)` was attributed
 * to the file. That misattributed edge plus Run->Dot made CALLS >= 2, so the
 * count this case asserted before passed without the operator ever existing. */
TEST(mkc_c2_csharp_operator_plus) {
    static const RFile f[] = {{"Vec.cs",
                                  "namespace App {\n"
                                  "    struct Vec2 {\n"
                                  "        public float X, Y;\n"
                                  "        public Vec2(float x, float y) { X = x; Y = y; }\n"
                                  "        public static Vec2 operator+(Vec2 a, Vec2 b) {\n"
                                  "            return new Vec2(a.X + b.X, a.Y + b.Y);\n"
                                  "        }\n"
                                  "        public float Dot(Vec2 o) { return X*o.X + Y*o.Y; }\n"
                                  "    }\n"
                                  "    class Math {\n"
                                  "        public static float Run(Vec2 a, Vec2 b) {\n"
                                  "            return (a + b).Dot(b);\n"
                                  "        }\n"
                                  "    }\n"
                                  "}\n"}};
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, f, 1);
    int op_nodes = mkc_label_nodes_by_qn_suffix(store, lp.project, "Method", "Vec2.operator+");
    int op_ctor =
        mkc_edges_from_suffix_to_name(store, lp.project, "CALLS", "Vec2.operator+", "Vec2");
    int run_dot = mkc_edges_from_suffix_to_name(store, lp.project, "CALLS", "Math.Run", "Dot");
    if (op_nodes != 1 || op_ctor != 1 || run_dot != 1) {
        fprintf(stderr,
                "  [MKC] c2/csharp/operator_plus FAIL operator_methods=%d operator_ctor_calls=%d "
                "run_dot_calls=%d\n",
                op_nodes, op_ctor, run_dot);
        mkc_diag(store, lp.project, "c2/csharp/operator_plus");
    }
    rh_cleanup(&lp, store);
    ASSERT_EQ(op_nodes, 1);
    ASSERT_EQ(op_ctor, 1);
    ASSERT_EQ(run_dot, 1);
    PASS();
}

/* C2-G2: C# — overloaded operators, and operators spelled with a space or a word.
 * The two `operator+` overloads merge into one Method node, as
 * other C# overloads do; `operator -` is spelled `operator-`, and `operator true`
 * keeps its space. Each operator owns the calls in its body. */
TEST(mkc_c2_csharp_operator_overloads) {
    static const RFile f[] = {
        {"Vec.cs",
         "namespace App {\n"
         "    struct Vec2 {\n"
         "        public float X;\n"
         "        public Vec2(float x) { X = x; }\n"
         "        public static Vec2 operator+(Vec2 a, Vec2 b) { return new Vec2(a.X + b.X); }\n"
         "        public static Vec2 operator+(Vec2 a, float b) { return new Vec2(a.X + b); }\n"
         "        public static Vec2 operator -(Vec2 a, Vec2 b) { return new Vec2(a.X - b.X); }\n"
         "        public static bool operator true(Vec2 a) { return Check(a); }\n"
         "        static bool Check(Vec2 a) { return true; }\n"
         "    }\n"
         "}\n"}};
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, f, 1);
    int plus_nodes = mkc_label_nodes_by_qn_suffix(store, lp.project, "Method", "Vec2.operator+");
    int plus_ctor =
        mkc_edges_from_suffix_to_name(store, lp.project, "CALLS", "Vec2.operator+", "Vec2");
    int minus_ctor =
        mkc_edges_from_suffix_to_name(store, lp.project, "CALLS", "Vec2.operator-", "Vec2");
    int true_check =
        mkc_edges_from_suffix_to_name(store, lp.project, "CALLS", "Vec2.operator true", "Check");
    if (plus_nodes != 1 || plus_ctor != 1 || minus_ctor != 1 || true_check != 1) {
        fprintf(stderr,
                "  [MKC] c2/csharp/operator_overloads FAIL plus_methods=%d plus_ctor=%d "
                "minus_ctor=%d true_check=%d\n",
                plus_nodes, plus_ctor, minus_ctor, true_check);
        mkc_diag(store, lp.project, "c2/csharp/operator_overloads");
    }
    rh_cleanup(&lp, store);
    ASSERT_EQ(plus_nodes, 1);
    ASSERT_EQ(plus_ctor, 1);
    ASSERT_EQ(minus_ctor, 1);
    ASSERT_EQ(true_check, 1);
    PASS();
}

/* C3-A: Rust — #[derive(...)] attribute macro. */
TEST(mkc_c3_rust_derive_attribute) {
    static const RFile f[] = {{"model.rs", "fn debug_marker() {}\n\n"
                                              "#[derive(Debug, Clone)]\n"
                                              "pub struct Point {\n"
                                              "    pub x: f64,\n"
                                              "    pub y: f64,\n"
                                              "}\n\n"
                                              "#[derive(Debug)]\n"
                                              "pub struct Color(pub u8, pub u8, pub u8);\n"}};
    ASSERT_TRUE(mkc_edge(f, 1, "DECORATES", 1, "c3/rust/derive_attribute"));
    PASS();
}

/* C3-B: Rust — custom function attribute (locally defined proc-macro simulation). */
TEST(mkc_c3_rust_fn_attribute) {
    static const RFile f[] = {
        {"service.rs", "/* hypothetical local marker — real proc-macros live in separate crates,\n"
                       " * but we just want to check if ANY attribute is modeled as DECORATES */\n"
                       "pub fn log_call() {}\n\n"
                       "#[allow(dead_code)]\n"
                       "pub fn helper(x: i32) -> i32 { x + 1 }\n\n"
                       "#[allow(dead_code)]\n"
                       "pub fn run(y: i32) -> i32 { helper(y) }\n"}};
    ASSERT_TRUE(mkc_edge(f, 1, "DECORATES", 1, "c3/rust/fn_attribute"));
    PASS();
}

/* C4-C: C# — async Task + await call. */
TEST(mkc_c4_csharp_async_await) {
    static const RFile f[] = {
        {"Client.cs", "using System.Threading.Tasks;\n\n"
                      "namespace App {\n"
                      "    class Client {\n"
                      "        public async Task<string> FetchAsync(string url) {\n"
                      "            return url;\n"
                      "        }\n\n"
                      "        public async Task<string> GetDataAsync(string url) {\n"
                      "            return await FetchAsync(url);\n"
                      "        }\n\n"
                      "        public async Task RunAsync() {\n"
                      "            string data = await GetDataAsync(\"http://example.com\");\n"
                      "        }\n"
                      "    }\n"
                      "}\n"}};
    ASSERT_TRUE(mkc_edge(f, 1, "CALLS", 1, "c4/csharp/async_await"));
    PASS();
}

/* C4-D: Rust — .await expression. */
TEST(mkc_c4_rust_await) {
    static const RFile f[] = {{"client.rs", "async fn fetch(url: &str) -> String {\n"
                                               "    url.to_string()\n"
                                               "}\n\n"
                                               "async fn get_data(url: &str) -> String {\n"
                                               "    fetch(url).await\n"
                                               "}\n\n"
                                               "async fn run(urls: &[&str]) {\n"
                                               "    for url in urls {\n"
                                               "        let _data = get_data(url).await;\n"
                                               "    }\n"
                                               "}\n"}};
    ASSERT_TRUE(mkc_edge(f, 1, "CALLS", 1, "c4/rust/await"));
    PASS();
}

/* C8-B: C# — same-file constructor call (new T()). */
TEST(mkc_c8_csharp_constructor_samefile) {
    static const RFile f[] = {
        {"Service.cs", "namespace App {\n"
                       "    class Widget {\n"
                       "        public string Name;\n"
                       "        public Widget(string name) { Name = name; }\n"
                       "        public string Label() { return Name; }\n"
                       "    }\n\n"
                       "    class Service {\n"
                       "        public Widget Make(string name) { return new Widget(name); }\n"
                       "        public string Run(string name) { return Make(name).Label(); }\n"
                       "    }\n"
                       "}\n"}};
    ASSERT_TRUE(mkc_edge(f, 1, "CALLS", 2, "c8/csharp/constructor_samefile"));
    PASS();
}

SUITE(matrix_known_classes) {
    RUN_TEST(mkc_c1_cpp_constructor_samefile);
    RUN_TEST(mkc_c1_rust_new_samefile);
    RUN_TEST(mkc_c2_cpp_operator_plus);
    RUN_TEST(mkc_c2_cpp_operator_subscript);
    RUN_TEST(mkc_c2_rust_add_trait);
    RUN_TEST(mkc_c2_csharp_operator_plus);
    RUN_TEST(mkc_c2_csharp_operator_overloads);
    RUN_TEST(mkc_c3_rust_derive_attribute);
    RUN_TEST(mkc_c3_rust_fn_attribute);
    RUN_TEST(mkc_c4_csharp_async_await);
    RUN_TEST(mkc_c4_rust_await);
    RUN_TEST(mkc_c8_csharp_constructor_samefile);
}
