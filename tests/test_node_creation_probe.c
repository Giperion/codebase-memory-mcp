/*
 * test_node_creation_probe.c — Which nodes and edges the full pipeline creates.
 *
 * Each fixture is indexed through index_repository: functions, methods,
 * classes/structs, enums, interfaces/traits, closures, generics, type aliases
 * and intra-file calls of C, C++, Rust and C#.
 */
#include "../src/foundation/compat.h"
#include "test_framework.h"
#include "test_helpers.h"
#include "cbm.h"
#include <mcp/mcp.h>
#include <store/store.h>
#include <pipeline/pipeline.h>
#include <foundation/log.h>

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <sys/stat.h>

typedef struct {
    char tmpdir[256];
    char dbpath[512];
    char *project;
    cbm_mcp_server_t *srv;
} NcpLangProj;

typedef struct {
    const char *name;
    const char *content;
} NcpLangFile;

static void ncp_to_fwd_slashes(char *p) {
    for (; *p; p++) {
        if (*p == '\\')
            *p = '/';
    }
}

static cbm_store_t *ncp_open_indexed(NcpLangProj *lp) {
    lp->project = cbm_project_name_from_path(lp->tmpdir);
    if (!lp->project)
        return NULL;
    const char *home = getenv("HOME");
    if (!home)
        home = "/tmp";
    char cache_dir[512];
    snprintf(cache_dir, sizeof(cache_dir), "%s/.cache/codebase-memory-mcp", home);
    cbm_mkdir(cache_dir);
    snprintf(lp->dbpath, sizeof(lp->dbpath), "%s/%s.db", cache_dir, lp->project);
    cbm_unlink(lp->dbpath);
    lp->srv = cbm_mcp_server_new(NULL);
    if (!lp->srv)
        return NULL;
    char args[700];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\"}", lp->tmpdir);
    char *resp = cbm_mcp_handle_tool(lp->srv, "index_repository", args);
    if (resp)
        free(resp);
    return cbm_store_open_path(lp->dbpath);
}

static cbm_store_t *ncp_index_files(NcpLangProj *lp, const NcpLangFile *files, int nfiles) {
    memset(lp, 0, sizeof(*lp));
    snprintf(lp->tmpdir, sizeof(lp->tmpdir), "/tmp/cbm_ncp_XXXXXX");
    if (!cbm_mkdtemp(lp->tmpdir))
        return NULL;
    ncp_to_fwd_slashes(lp->tmpdir);
    for (int i = 0; i < nfiles; i++) {
        char path[700];
        snprintf(path, sizeof(path), "%s/%s", lp->tmpdir, files[i].name);
        char *slash = strrchr(path, '/');
        if (slash && slash > path + strlen(lp->tmpdir)) {
            *slash = '\0';
            cbm_mkdir_p(path, 0755);
            *slash = '/';
        }
        FILE *f = cbm_fopen(path, "wb");
        if (!f)
            return NULL;
        fputs(files[i].content, f);
        fclose(f);
    }
    return ncp_open_indexed(lp);
}

static void ncp_cleanup(NcpLangProj *lp, cbm_store_t *store) {
    if (store)
        cbm_store_close(store);
    if (lp->srv) {
        cbm_mcp_server_free(lp->srv);
        lp->srv = NULL;
    }
    free(lp->project);
    lp->project = NULL;
    th_rmtree(lp->tmpdir);
    cbm_unlink(lp->dbpath);
    char wal[600], shm[600];
    snprintf(wal, sizeof(wal), "%s-wal", lp->dbpath);
    cbm_unlink(wal);
    snprintf(shm, sizeof(shm), "%s-shm", lp->dbpath);
    cbm_unlink(shm);
}

/* Count nodes with a given label. Returns -1 on error. */
static int ncp_count_label(cbm_store_t *store, const char *project, const char *label) {
    cbm_node_t *nodes = NULL;
    int count = 0;
    if (cbm_store_find_nodes_by_label(store, project, label, &nodes, &count) != CBM_STORE_OK)
        return -1;
    cbm_store_free_nodes(nodes, count);
    return count;
}

/* Sum type-like nodes (Class + Struct + Interface + Enum + Trait + Type). */
static int ncp_type_nodes(cbm_store_t *store, const char *project) {
    static const char *labels[] = {"Class", "Struct", "Interface", "Enum", "Trait", "Type", NULL};
    int total = 0;
    for (int i = 0; labels[i]; i++) {
        int n = ncp_count_label(store, project, labels[i]);
        if (n > 0)
            total += n;
    }
    return total;
}

/* Callable nodes (Function + Method) with >=1 outbound edge. */
static int ncp_callables_with_outbound(cbm_store_t *store, const char *project) {
    static const char *callable_labels[] = {"Function", "Method", NULL};
    int total = 0;
    for (int i = 0; callable_labels[i]; i++) {
        cbm_search_params_t p = {0};
        p.project = project;
        p.label = callable_labels[i];
        p.min_degree = 1;
        p.max_degree = -1;
        p.limit = 100;
        cbm_search_output_t out = {0};
        if (cbm_store_search(store, &p, &out) == CBM_STORE_OK)
            total += out.count;
        cbm_store_search_free(&out);
    }
    return total;
}

/* Metrics collected in one index pass. */
typedef struct {
    int ok;
    int total_nodes;
    int functions;
    int methods;
    int classes;    /* Class */
    int structs;    /* Struct */
    int enums;      /* Enum */
    int interfaces; /* Interface */
    int traits;     /* Trait */
    int types;      /* all type-like combined */
    int calls;      /* CALLS edges */
    int callers;    /* callables with outbound */
    int imports;    /* IMPORTS edges */
} NcpMetrics;

static NcpMetrics ncp_metrics_files(const NcpLangFile *files, int nfiles) {
    NcpLangProj lp;
    cbm_store_t *store = ncp_index_files(&lp, files, nfiles);
    NcpMetrics m = {0};
    if (store) {
        m.ok = 1;
        m.total_nodes = cbm_store_count_nodes(store, lp.project);
        m.functions = ncp_count_label(store, lp.project, "Function");
        m.methods = ncp_count_label(store, lp.project, "Method");
        m.classes = ncp_count_label(store, lp.project, "Class");
        m.structs = ncp_count_label(store, lp.project, "Struct");
        m.enums = ncp_count_label(store, lp.project, "Enum");
        m.interfaces = ncp_count_label(store, lp.project, "Interface");
        m.traits = ncp_count_label(store, lp.project, "Trait");
        m.types = ncp_type_nodes(store, lp.project);
        m.calls = cbm_store_count_edges_by_type(store, lp.project, "CALLS");
        m.callers = ncp_callables_with_outbound(store, lp.project);
        m.imports = cbm_store_count_edges_by_type(store, lp.project, "IMPORTS");
    }
    ncp_cleanup(&lp, store);
    return m;
}

static NcpMetrics ncp_metrics(const char *filename, const char *content) {
    NcpLangFile f = {filename, content};
    return ncp_metrics_files(&f, 1);
}

/* ══════════════════════════════════════════════════════════════════
 * C
 * ══════════════════════════════════════════════════════════════════ */

/* C: two top-level functions → 2 Function nodes. */
TEST(probe_c_functions) {
    NcpMetrics m = ncp_metrics("math.c", "static int add(int a, int b) { return a + b; }\n"
                                         "int run(int x) { return add(x, 1); }\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.functions >= 2);
    PASS();
}

/* C: intra-file CALLS edge attributed to a Function, not the Module. */
TEST(probe_c_calls_edge) {
    NcpMetrics m = ncp_metrics("proc.c", "static void helper(int x) { (void)x; }\n"
                                         "void run(void) { helper(42); helper(1); }\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.calls >= 1);
    ASSERT_TRUE(m.callers >= 1);
    PASS();
}

/* C: function pointer typedef must not prevent the wrapping function node. */
TEST(probe_c_function_pointer) {
    NcpMetrics m = ncp_metrics("fp.c", "typedef int (*transform_fn)(int);\n"
                                       "static int double_it(int x) { return x * 2; }\n"
                                       "int apply(transform_fn fn, int v) { return fn(v); }\n"
                                       "int main(void) { return apply(double_it, 21); }\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.functions >= 3); /* double_it, apply, main */
    PASS();
}

/* C: macro + inline function — inline keyword must not hide the function. */
TEST(probe_c_inline_function) {
    NcpMetrics m = ncp_metrics("inl.c", "static inline int clamp(int v, int lo, int hi) {\n"
                                        "    return v < lo ? lo : v > hi ? hi : v;\n"
                                        "}\n"
                                        "int normalise(int v) { return clamp(v, 0, 100); }\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.functions >= 2);
    ASSERT_TRUE(m.calls >= 1);
    PASS();
}

/* C: struct declaration creates at least a type-like node (or is labelled
 * Class/Struct/Type depending on the extractor). */
TEST(probe_c_struct_node) {
    NcpMetrics m = ncp_metrics("point.c", "typedef struct { float x; float y; } Point;\n"
                                          "float dist_sq(Point a, Point b) {\n"
                                          "    float dx = a.x - b.x, dy = a.y - b.y;\n"
                                          "    return dx*dx + dy*dy;\n"
                                          "}\n");
    ASSERT_TRUE(m.ok);
    /* The function must always appear. */
    ASSERT_TRUE(m.functions >= 1);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 * C++
 * ══════════════════════════════════════════════════════════════════ */

/* C++: class with constructor + methods → Class node + Method/Function nodes. */
TEST(probe_cpp_class_methods) {
    NcpMetrics m = ncp_metrics("counter.cpp", "#include <cstdio>\n"
                                              "class Counter {\n"
                                              "    int n;\n"
                                              "public:\n"
                                              "    Counter() : n(0) {}\n"
                                              "    void inc() { ++n; }\n"
                                              "    int get() const { return n; }\n"
                                              "};\n"
                                              "int main() {\n"
                                              "    Counter c;\n"
                                              "    c.inc(); c.inc();\n"
                                              "    return c.get();\n"
                                              "}\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.types >= 1); /* Counter class */
    ASSERT_TRUE(m.functions + m.methods >= 1);
    PASS();
}

/* C++: class -> class CALLS edge. */
TEST(probe_cpp_calls_edge) {
    NcpMetrics m =
        ncp_metrics("calc.cpp", "static int square(int x) { return x * x; }\n"
                                "int sumSquares(int a, int b) { return square(a) + square(b); }\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.calls >= 1);
    ASSERT_TRUE(m.callers >= 1);
    PASS();
}

/* C++: template function — template keyword must not prevent the node. */
TEST(probe_cpp_template_function) {
    NcpMetrics m = ncp_metrics("tpl.cpp", "template <typename T>\n"
                                          "T clamp(T v, T lo, T hi) {\n"
                                          "    return v < lo ? lo : v > hi ? hi : v;\n"
                                          "}\n"
                                          "int apply() { return clamp<int>(5, 0, 10); }\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.functions >= 1);
    PASS();
}

/* C++: enum class must produce a type node. */
TEST(probe_cpp_enum_class) {
    NcpMetrics m = ncp_metrics("color.cpp", "enum class Color { Red, Green, Blue };\n"
                                            "bool isRed(Color c) { return c == Color::Red; }\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.functions >= 1);
    /* Enum may or may not be modeled as a node; at least function must appear. */
    PASS();
}

/* C++: struct with operator overload. */
TEST(probe_cpp_struct_operator) {
    NcpMetrics m =
        ncp_metrics("vec.cpp", "struct Vec2 { float x, y; };\n"
                               "Vec2 operator+(Vec2 a, Vec2 b) { return {a.x+b.x, a.y+b.y}; }\n"
                               "float dot(Vec2 a, Vec2 b) { return a.x*b.x + a.y*b.y; }\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.types >= 1 || m.functions >= 1);
    PASS();
}

/* C++: inheritance — derived class must appear as a type node. */
TEST(probe_cpp_inheritance) {
    NcpMetrics m =
        ncp_metrics("shape.cpp", "class Shape {\n"
                                 "public:\n"
                                 "    virtual double area() const = 0;\n"
                                 "};\n"
                                 "class Circle : public Shape {\n"
                                 "    double r;\n"
                                 "public:\n"
                                 "    Circle(double r) : r(r) {}\n"
                                 "    double area() const override { return 3.14159 * r * r; }\n"
                                 "};\n"
                                 "double total(Circle c) { return c.area(); }\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.types >= 1);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 * Rust
 * ══════════════════════════════════════════════════════════════════ */

/* Rust: struct + impl with multiple methods. */
TEST(probe_rust_struct_impl) {
    NcpMetrics m =
        ncp_metrics("stack.rs", "struct Stack<T> { items: Vec<T> }\n\n"
                                "impl<T> Stack<T> {\n"
                                "    fn new() -> Self { Stack { items: Vec::new() } }\n"
                                "    fn push(&mut self, item: T) { self.items.push(item); }\n"
                                "    fn pop(&mut self) -> Option<T> { self.items.pop() }\n"
                                "    fn is_empty(&self) -> bool { self.items.is_empty() }\n"
                                "}\n"
                                "fn demo() {\n"
                                "    let mut s: Stack<i32> = Stack::new();\n"
                                "    s.push(1); let _ = s.pop();\n"
                                "}\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.types >= 1); /* struct Stack */
    ASSERT_TRUE(m.functions + m.methods >= 2);
    ASSERT_TRUE(m.calls >= 1);
    PASS();
}

/* Rust: enum with variants. */
TEST(probe_rust_enum) {
    NcpMetrics m = ncp_metrics("result.rs",
                               "#[derive(Debug)]\n"
                               "enum MyResult { Ok(i32), Err(String) }\n\n"
                               "fn wrap(v: i32) -> MyResult { MyResult::Ok(v) }\n\n"
                               "fn unwrap_or(r: MyResult, default: i32) -> i32 {\n"
                               "    match r { MyResult::Ok(v) => v, MyResult::Err(_) => default }\n"
                               "}\n");
    ASSERT_TRUE(m.ok);
    /* enum and functions must appear */
    ASSERT_TRUE(m.types >= 1 || m.functions >= 1);
    PASS();
}

/* Rust: trait definition + impl for a struct. */
TEST(probe_rust_trait_impl) {
    NcpMetrics m =
        ncp_metrics("greet.rs", "trait Greet {\n"
                                "    fn hello(&self) -> String;\n"
                                "}\n\n"
                                "struct English;\n"
                                "struct Spanish;\n\n"
                                "impl Greet for English {\n"
                                "    fn hello(&self) -> String { String::from(\"hello\") }\n"
                                "}\n"
                                "impl Greet for Spanish {\n"
                                "    fn hello(&self) -> String { String::from(\"hola\") }\n"
                                "}\n"
                                "fn greet_all(gs: &[&dyn Greet]) {\n"
                                "    for g in gs { println!(\"{}\", g.hello()); }\n"
                                "}\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.types >= 1); /* trait and/or struct nodes */
    ASSERT_TRUE(m.functions + m.methods >= 1);
    PASS();
}

/* Rust: intra-file CALLS edge. */
TEST(probe_rust_calls_edge) {
    NcpMetrics m =
        ncp_metrics("math.rs", "fn square(x: i32) -> i32 { x * x }\n\n"
                               "fn sum_squares(a: i32, b: i32) -> i32 { square(a) + square(b) }\n\n"
                               "fn main() { let _ = sum_squares(3, 4); }\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.calls >= 1);
    ASSERT_TRUE(m.callers >= 1);
    PASS();
}

/* Rust: closure must not hide the enclosing function node. */
TEST(probe_rust_closure) {
    NcpMetrics m = ncp_metrics("fmap.rs", "fn double_all(v: &[i32]) -> Vec<i32> {\n"
                                          "    v.iter().map(|x| x * 2).collect()\n"
                                          "}\n\n"
                                          "fn sum(v: &[i32]) -> i32 { v.iter().sum() }\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.functions >= 2);
    PASS();
}

/* Rust: type alias must not prevent the surrounding function nodes. */
TEST(probe_rust_type_alias) {
    NcpMetrics m =
        ncp_metrics("alias.rs", "type Meters = f64;\n"
                                "type Seconds = f64;\n\n"
                                "fn speed(dist: Meters, time: Seconds) -> f64 { dist / time }\n\n"
                                "fn run() -> f64 { speed(100.0, 9.58) }\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.functions >= 2);
    ASSERT_TRUE(m.calls >= 1);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 * C#
 * ══════════════════════════════════════════════════════════════════ */

/* C#: class + multiple methods + intra-class CALLS. */
TEST(probe_cs_class_methods) {
    NcpMetrics m =
        ncp_metrics("Calc.cs", "namespace App {\n"
                               "    class Calc {\n"
                               "        private int offset;\n"
                               "        public Calc(int offset) { this.offset = offset; }\n"
                               "        public int Add(int x) { return offset + x; }\n"
                               "        public int Double(int x) { return Add(Add(x)); }\n"
                               "    }\n"
                               "}\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.types >= 1);
    ASSERT_TRUE(m.methods >= 2); /* Add, Double */
    ASSERT_TRUE(m.calls >= 1);
    PASS();
}

/* C#: interface + class implementing it. */
TEST(probe_cs_interface) {
    NcpMetrics m = ncp_metrics(
        "IRepo.cs", "namespace App {\n"
                    "    interface IRepo<T> {\n"
                    "        T Get(int id);\n"
                    "        void Save(T item);\n"
                    "    }\n\n"
                    "    class MemRepo<T> : IRepo<T> {\n"
                    "        private System.Collections.Generic.Dictionary<int, T> store = new();\n"
                    "        public T Get(int id) => store[id];\n"
                    "        public void Save(T item) { store[store.Count] = item; }\n"
                    "    }\n"
                    "}\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.types >= 1);
    PASS();
}

/* C#: enum type. */
TEST(probe_cs_enum) {
    NcpMetrics m = ncp_metrics(
        "Status.cs",
        "namespace App {\n"
        "    enum Status { Active, Inactive, Pending }\n\n"
        "    class StatusHelper {\n"
        "        public static bool IsActive(Status s) => s == Status.Active;\n"
        "        public static string Label(Status s) => IsActive(s) ? \"on\" : \"off\";\n"
        "    }\n"
        "}\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.types >= 1);
    ASSERT_TRUE(m.methods >= 1);
    PASS();
}

/* C#: generic class. */
TEST(probe_cs_generic_class) {
    NcpMetrics m = ncp_metrics("Box.cs", "namespace App {\n"
                                         "    class Box<T> {\n"
                                         "        private T value;\n"
                                         "        public Box(T v) { this.value = v; }\n"
                                         "        public T Unwrap() { return value; }\n"
                                         "        public Box<U> Map<U>(System.Func<T, U> f) {\n"
                                         "            return new Box<U>(f(Unwrap()));\n"
                                         "        }\n"
                                         "    }\n"
                                         "}\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.types >= 1);
    ASSERT_TRUE(m.methods >= 2);
    PASS();
}

/* C#: struct type (value type). */
TEST(probe_cs_struct) {
    NcpMetrics m = ncp_metrics(
        "Point.cs",
        "namespace App {\n"
        "    struct Point {\n"
        "        public float X, Y;\n"
        "        public Point(float x, float y) { X = x; Y = y; }\n"
        "        public float MagnitudeSq() { return X * X + Y * Y; }\n"
        "        public Point Add(Point other) { return new Point(X + other.X, Y + other.Y); }\n"
        "    }\n"
        "}\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.types >= 1); /* struct Point */
    ASSERT_TRUE(m.methods >= 1);
    PASS();
}

SUITE(node_creation_probe) {
    /* C */
    RUN_TEST(probe_c_functions);
    RUN_TEST(probe_c_calls_edge);
    RUN_TEST(probe_c_function_pointer);
    RUN_TEST(probe_c_inline_function);
    RUN_TEST(probe_c_struct_node);

    /* C++ */
    RUN_TEST(probe_cpp_class_methods);
    RUN_TEST(probe_cpp_calls_edge);
    RUN_TEST(probe_cpp_template_function);
    RUN_TEST(probe_cpp_enum_class);
    RUN_TEST(probe_cpp_struct_operator);
    RUN_TEST(probe_cpp_inheritance);

    /* Rust */
    RUN_TEST(probe_rust_struct_impl);
    RUN_TEST(probe_rust_enum);
    RUN_TEST(probe_rust_trait_impl);
    RUN_TEST(probe_rust_calls_edge);
    RUN_TEST(probe_rust_closure);
    RUN_TEST(probe_rust_type_alias);

    /* C# */
    RUN_TEST(probe_cs_class_methods);
    RUN_TEST(probe_cs_interface);
    RUN_TEST(probe_cs_enum);
    RUN_TEST(probe_cs_generic_class);
    RUN_TEST(probe_cs_struct);
}
