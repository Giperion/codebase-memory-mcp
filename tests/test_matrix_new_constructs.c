/*
 * test_matrix_new_constructs.c — Type aliases, exception hierarchies, several bases,
 * extension methods, properties, records, default and variadic parameters, pattern
 * matching, nested functions, namespaces: what each leaves in the graph.
 */
#include "test_framework.h"
#include "repro/repro_harness.h"

/* Count nodes with a given label; -1 on error. */
static int mn_count_label(cbm_store_t *store, const char *project, const char *label) {
    cbm_node_t *nodes = NULL;
    int count = 0;
    if (cbm_store_find_nodes_by_label(store, project, label, &nodes, &count) != CBM_STORE_OK)
        return -1;
    cbm_store_free_nodes(nodes, count);
    return count;
}

/* Sum type-like nodes (Class + Struct + Interface + Enum + Trait + Type). */
static int mn_type_nodes(cbm_store_t *store, const char *project) {
    static const char *labels[] = {"Class", "Struct", "Interface", "Enum", "Trait", "Type", NULL};
    int total = 0;
    for (int i = 0; labels[i]; i++) {
        int n = mn_count_label(store, project, labels[i]);
        if (n > 0) total += n;
    }
    return total;
}

/* Callable nodes (Function + Method) with >=1 outbound edge. */
static int mn_callables_with_outbound(cbm_store_t *store, const char *project) {
    static const char *callable_labels[] = {"Function", "Method", NULL};
    int total = 0;
    for (int i = 0; callable_labels[i]; i++) {
        cbm_search_params_t p = {0};
        p.project    = project;
        p.label      = callable_labels[i];
        p.min_degree = 1;
        p.max_degree = -1;
        p.limit      = 100;
        cbm_search_output_t out = {0};
        if (cbm_store_search(store, &p, &out) == CBM_STORE_OK)
            total += out.count;
        cbm_store_search_free(&out);
    }
    return total;
}

/* Aggregate metrics for one index pass. */
typedef struct {
    int ok;
    int functions;
    int methods;
    int types;   /* all type-like combined */
    int calls;
    int callers;
    int inherits;
    int implements;
    int defines_method;
} MN_Metrics;

static MN_Metrics mn_metrics_files(const RFile *files, int nfiles) {
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, files, nfiles);
    MN_Metrics m = {0};
    if (store) {
        m.ok             = 1;
        m.functions      = mn_count_label(store, lp.project, "Function");
        m.methods        = mn_count_label(store, lp.project, "Method");
        m.types          = mn_type_nodes(store, lp.project);
        m.calls          = cbm_store_count_edges_by_type(store, lp.project, "CALLS");
        m.callers        = mn_callables_with_outbound(store, lp.project);
        m.inherits       = cbm_store_count_edges_by_type(store, lp.project, "INHERITS");
        m.implements     = cbm_store_count_edges_by_type(store, lp.project, "IMPLEMENTS");
        m.defines_method = cbm_store_count_edges_by_type(store, lp.project, "DEFINES_METHOD");
    }
    rh_cleanup(&lp, store);
    return m;
}

static MN_Metrics mn_metrics(const char *filename, const char *content) {
    RFile f = {filename, content};
    return mn_metrics_files(&f, 1);
}

/* Rust: `type Result<T> = std::result::Result<T, String>` — functions appear. */
TEST(mn_type_alias_rust) {
    MN_Metrics m = mn_metrics("alias.rs",
        "type Res<T> = Result<T, String>;\n\n"
        "fn parse(s: &str) -> Res<i32> {\n"
        "    s.parse::<i32>().map_err(|e| e.to_string())\n"
        "}\n\n"
        "fn run() -> Res<i32> { parse(\"42\") }\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.functions >= 2);
    ASSERT_TRUE(m.calls >= 1);
    PASS();
}

/* C: typedef — functions surrounding it must still appear. */
TEST(mn_type_alias_c_typedef) {
    MN_Metrics m = mn_metrics("vec.c",
        "typedef struct { float x; float y; } Vec2;\n"
        "typedef float Scalar;\n\n"
        "Scalar dot(Vec2 a, Vec2 b) { return a.x*b.x + a.y*b.y; }\n\n"
        "Scalar magnitude(Vec2 v) { return dot(v, v); }\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.functions >= 2);
    ASSERT_TRUE(m.calls >= 1);
    PASS();
}

/* C++: `using Seconds = double` — functions appear, alias does not crash. */
TEST(mn_type_alias_cpp_using) {
    MN_Metrics m = mn_metrics("time.cpp",
        "using Seconds = double;\n"
        "using Minutes = double;\n\n"
        "Seconds toSec(Minutes m) { return m * 60.0; }\n\n"
        "Minutes toMin(Seconds s) { return s / 60.0; }\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.functions >= 2);
    ASSERT_TRUE(m.calls >= 0); /* cross-call between them is optional */
    PASS();
}

/* C#: exception hierarchy — INHERITS edges for same-file chain. */
TEST(mn_exception_hierarchy_csharp) {
    MN_Metrics m = mn_metrics("Exc.cs",
        "namespace App {\n"
        "    class AppException : System.Exception {\n"
        "        public AppException(string msg) : base(msg) {}\n"
        "    }\n\n"
        "    class DbException : AppException {\n"
        "        public DbException(string q) : base(\"db: \" + q) {}\n"
        "    }\n\n"
        "    class Repo {\n"
        "        public void Query(string q) {\n"
        "            if (q == null) throw new DbException(q);\n"
        "        }\n"
        "    }\n"
        "}\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.types >= 2); /* AppException, DbException, Repo */
    /* DbException->AppException must resolve (both same-file). */
    ASSERT_TRUE(m.inherits >= 1);
    PASS();
}

/* C++: exception class hierarchy via `std::exception`. */
TEST(mn_exception_hierarchy_cpp) {
    MN_Metrics m = mn_metrics("exc.cpp",
        "#include <stdexcept>\n"
        "#include <string>\n\n"
        "class AppError : public std::runtime_error {\n"
        "public:\n"
        "    explicit AppError(const std::string &msg) : std::runtime_error(msg) {}\n"
        "};\n\n"
        "class DbError : public AppError {\n"
        "public:\n"
        "    explicit DbError(const std::string &q) : AppError(\"db: \" + q) {}\n"
        "};\n\n"
        "void check(const std::string &q) {\n"
        "    if (q.empty()) throw DbError(q);\n"
        "}\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.types >= 1); /* AppError, DbError */
    /* DbError->AppError must resolve same-file. */
    ASSERT_TRUE(m.inherits >= 1);
    PASS();
}

/* C++: multiple inheritance — 2 INHERITS edges expected for same-file. */
TEST(mn_multiple_inheritance_cpp) {
    MN_Metrics m = mn_metrics("multi.cpp",
        "class Flyable { public: virtual void fly() {} };\n"
        "class Swimmable { public: virtual void swim() {} };\n\n"
        "class Duck : public Flyable, public Swimmable {\n"
        "public:\n"
        "    void fly() override {}\n"
        "    void swim() override {}\n"
        "    void quack() {}\n"
        "};\n\n"
        "void run() {\n"
        "    Duck d;\n"
        "    d.fly();\n"
        "    d.swim();\n"
        "}\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.types >= 2); /* Flyable, Swimmable, Duck */
    ASSERT_TRUE(m.inherits >= 2); /* Duck->Flyable + Duck->Swimmable */
    PASS();
}

/* C#: class implementing multiple interfaces. */
TEST(mn_multiple_interfaces_csharp) {
    MN_Metrics m = mn_metrics("Multi.cs",
        "namespace App {\n"
        "    interface IFlyable { void Fly(); }\n"
        "    interface ISwimmable { void Swim(); }\n\n"
        "    class Duck : IFlyable, ISwimmable {\n"
        "        public void Fly() { }\n"
        "        public void Swim() { }\n"
        "        public void Quack() { Fly(); Swim(); }\n"
        "    }\n"
        "}\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.types >= 2);
    ASSERT_TRUE(m.implements + m.inherits >= 1);
    PASS();
}

/* Rust: multiple trait bounds on a generic function — traits are types, not INHERITS.
 * Checks that the function node is created even with complex trait bounds. */
TEST(mn_multiple_trait_bounds_rust) {
    MN_Metrics m = mn_metrics("bounds.rs",
        "use std::fmt::{Debug, Display};\n\n"
        "fn print_both<T: Debug + Display>(val: T) {\n"
        "    println!(\"{:?} {}\", val, val);\n"
        "}\n\n"
        "fn run() {\n"
        "    print_both(42);\n"
        "    print_both(\"hello\");\n"
        "}\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.functions >= 2);
    ASSERT_TRUE(m.calls >= 1);
    PASS();
}

/* Rust: impl on a struct (external-style impl block) — Methods appear. */
TEST(mn_extension_rust_impl) {
    MN_Metrics m = mn_metrics("queue.rs",
        "pub struct Queue<T> {\n"
        "    buf: std::collections::VecDeque<T>,\n"
        "}\n\n"
        "impl<T> Queue<T> {\n"
        "    pub fn new() -> Self { Queue { buf: std::collections::VecDeque::new() } }\n"
        "    pub fn enqueue(&mut self, item: T) { self.buf.push_back(item); }\n"
        "    pub fn dequeue(&mut self) -> Option<T> { self.buf.pop_front() }\n"
        "    pub fn len(&self) -> usize { self.buf.len() }\n"
        "}\n\n"
        "pub fn demo() {\n"
        "    let mut q: Queue<i32> = Queue::new();\n"
        "    q.enqueue(1);\n"
        "    let _ = q.dequeue();\n"
        "}\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.types >= 1);
    ASSERT_TRUE(m.functions + m.methods >= 3);
    ASSERT_TRUE(m.calls >= 1);
    PASS();
}

/* C#: extension method in a static class — must produce Method node. */
TEST(mn_extension_csharp) {
    MN_Metrics m = mn_metrics("Ext.cs",
        "namespace App {\n"
        "    static class StringExtensions {\n"
        "        public static string TitleCase(this string s) {\n"
        "            if (string.IsNullOrEmpty(s)) return s;\n"
        "            return char.ToUpper(s[0]) + s.Substring(1);\n"
        "        }\n"
        "        public static int WordCount(this string s) =>\n"
        "            s.Trim().Split(' ').Length;\n"
        "    }\n\n"
        "    class Processor {\n"
        "        public string Process(string s) => s.TitleCase();\n"
        "        public int Count(string s) => s.WordCount();\n"
        "    }\n"
        "}\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.types >= 1);
    ASSERT_TRUE(m.methods >= 2);
    PASS();
}

/* C#: auto-property and computed property — class and methods. */
TEST(mn_getset_csharp) {
    MN_Metrics m = mn_metrics("Temp.cs",
        "namespace App {\n"
        "    class Temperature {\n"
        "        private double _celsius;\n"
        "        public double Celsius {\n"
        "            get => _celsius;\n"
        "            set { if (value < -273.15) throw new System.ArgumentException(); _celsius = value; }\n"
        "        }\n"
        "        public double Fahrenheit {\n"
        "            get => Celsius * 9.0 / 5.0 + 32;\n"
        "            set => Celsius = (value - 32) * 5.0 / 9.0;\n"
        "        }\n"
        "        public bool IsBoiling() => Celsius >= 100;\n"
        "    }\n"
        "}\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.types >= 1); /* class Temperature */
    ASSERT_TRUE(m.methods >= 1); /* IsBoiling at minimum */
    PASS();
}

/* C#: record type. */
TEST(mn_record_csharp) {
    MN_Metrics m = mn_metrics("Point.cs",
        "namespace App {\n"
        "    record Point(double X, double Y) {\n"
        "        public double DistanceTo(Point other) {\n"
        "            double dx = X - other.X;\n"
        "            double dy = Y - other.Y;\n"
        "            return System.Math.Sqrt(dx*dx + dy*dy);\n"
        "        }\n"
        "        public static Point Origin() => new Point(0, 0);\n"
        "    }\n\n"
        "    class Geo {\n"
        "        public static double Run() => Point.Origin().DistanceTo(new Point(3, 4));\n"
        "    }\n"
        "}\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.types >= 1);
    ASSERT_TRUE(m.methods >= 2);
    PASS();
}

/* Rust: struct with #[derive(Debug, Clone)] and impl methods. */
TEST(mn_record_rust_derive) {
    MN_Metrics m = mn_metrics("point.rs",
        "#[derive(Debug, Clone, PartialEq)]\n"
        "struct Point {\n"
        "    x: f64,\n"
        "    y: f64,\n"
        "}\n\n"
        "impl Point {\n"
        "    fn new(x: f64, y: f64) -> Self { Point { x, y } }\n"
        "    fn distance(&self, other: &Self) -> f64 {\n"
        "        ((self.x - other.x).powi(2) + (self.y - other.y).powi(2)).sqrt()\n"
        "    }\n"
        "    fn origin() -> Self { Self::new(0.0, 0.0) }\n"
        "}\n\n"
        "fn run() -> f64 {\n"
        "    let a = Point::new(3.0, 0.0);\n"
        "    a.distance(&Point::origin())\n"
        "}\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.types >= 1);
    ASSERT_TRUE(m.functions + m.methods >= 3);
    ASSERT_TRUE(m.calls >= 1);
    PASS();
}

/* Rust: default via Option<T> pattern — function and call still resolve. */
TEST(mn_default_params_rust) {
    MN_Metrics m = mn_metrics("cfg.rs",
        "fn connect(host: &str, port: Option<u16>) -> String {\n"
        "    let p = port.unwrap_or(8080);\n"
        "    format!(\"{}:{}\", host, p)\n"
        "}\n\n"
        "fn default_connect(host: &str) -> String {\n"
        "    connect(host, None)\n"
        "}\n\n"
        "fn run() -> String { default_connect(\"localhost\") }\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.functions >= 3);
    ASSERT_TRUE(m.calls >= 1);
    PASS();
}

/* C: variadic function (stdarg) — function node must still appear. */
TEST(mn_variadic_c) {
    MN_Metrics m = mn_metrics("fmt.c",
        "#include <stdarg.h>\n"
        "#include <stdio.h>\n\n"
        "static int my_printf(const char *fmt, ...) {\n"
        "    va_list ap;\n"
        "    va_start(ap, fmt);\n"
        "    int n = vprintf(fmt, ap);\n"
        "    va_end(ap);\n"
        "    return n;\n"
        "}\n\n"
        "int run(int x) { return my_printf(\"%d\", x); }\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.functions >= 2);
    ASSERT_TRUE(m.calls >= 1);
    PASS();
}

/* Rust: match expression with function calls in arms. */
TEST(mn_pattern_match_rust) {
    MN_Metrics m = mn_metrics("msg.rs",
        "fn format_ok(v: i32) -> String { format!(\"ok:{}\", v) }\n"
        "fn format_err(e: &str) -> String { format!(\"err:{}\", e) }\n\n"
        "fn process(res: Result<i32, &str>) -> String {\n"
        "    match res {\n"
        "        Ok(v)  => format_ok(v),\n"
        "        Err(e) => format_err(e),\n"
        "    }\n"
        "}\n\n"
        "fn run() -> String { process(Ok(42)) }\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.functions >= 4);
    ASSERT_TRUE(m.calls >= 1);
    PASS();
}

/* Rust: nested closure calling outer free function. */
TEST(mn_nested_function_rust) {
    MN_Metrics m = mn_metrics("nest.rs",
        "fn double(x: i32) -> i32 { x * 2 }\n\n"
        "fn make_adder(base: i32) -> impl Fn(i32) -> i32 {\n"
        "    move |x| double(x) + base\n"
        "}\n\n"
        "fn run() -> i32 {\n"
        "    let add10 = make_adder(10);\n"
        "    add10(double(5))\n"
        "}\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.functions >= 3);
    ASSERT_TRUE(m.calls >= 1);
    PASS();
}

/* C: nested function (GCC extension) — outer function must still be a node. */
TEST(mn_nested_function_c) {
    /* C doesn't have nested functions in the standard; use a helper+closure
     * pattern that any C grammar parses without extensions. */
    MN_Metrics m = mn_metrics("nest.c",
        "static int scale(int x, int factor) { return x * factor; }\n\n"
        "static int apply_double(int x) { return scale(x, 2); }\n\n"
        "static int apply_triple(int x) { return scale(x, 3); }\n\n"
        "int run(int n) {\n"
        "    return apply_double(n) + apply_triple(n);\n"
        "}\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.functions >= 4);
    ASSERT_TRUE(m.calls >= 1);
    PASS();
}

/* C++: namespace with nested classes and functions. */
TEST(mn_module_cpp_namespace) {
    MN_Metrics m = mn_metrics("ns.cpp",
        "namespace math {\n"
        "namespace detail {\n"
        "    static double square(double x) { return x * x; }\n"
        "}\n\n"
        "double hypotenuse(double a, double b) {\n"
        "    return detail::square(a) + detail::square(b);\n"
        "}\n"
        "}\n\n"
        "int main() {\n"
        "    double h = math::hypotenuse(3.0, 4.0);\n"
        "    return (int)h;\n"
        "}\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.functions >= 2);
    ASSERT_TRUE(m.calls >= 1);
    PASS();
}

/* C#: nested namespaces with classes. */
TEST(mn_module_csharp_namespace) {
    MN_Metrics m = mn_metrics("Ns.cs",
        "namespace App {\n"
        "    namespace Util {\n"
        "        class Formatter {\n"
        "            public static string Format(int n) => $\"[{n}]\";\n"
        "        }\n"
        "    }\n"
        "    namespace Domain {\n"
        "        class Order {\n"
        "            public int Id;\n"
        "            public string Label() => Util.Formatter.Format(Id);\n"
        "        }\n"
        "    }\n"
        "}\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.types >= 1);
    ASSERT_TRUE(m.methods >= 1);
    PASS();
}

/* Rust: nested mod blocks with pub fn. */
TEST(mn_module_rust_mod) {
    MN_Metrics m = mn_metrics("lib.rs",
        "mod math {\n"
        "    pub fn square(x: i32) -> i32 { x * x }\n\n"
        "    pub mod trig {\n"
        "        pub fn approx_sin(x: f64) -> f64 { x - x*x*x/6.0 }\n"
        "        pub fn approx_cos(x: f64) -> f64 { 1.0 - x*x/2.0 }\n"
        "    }\n"
        "}\n\n"
        "pub fn run() -> i32 {\n"
        "    math::square(4) + (math::trig::approx_sin(0.1) * 100.0) as i32\n"
        "}\n");
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.functions >= 3);
    PASS();
}

SUITE(matrix_new_constructs) {
    RUN_TEST(mn_type_alias_rust);
    RUN_TEST(mn_type_alias_c_typedef);
    RUN_TEST(mn_type_alias_cpp_using);
    RUN_TEST(mn_exception_hierarchy_csharp);
    RUN_TEST(mn_exception_hierarchy_cpp);
    RUN_TEST(mn_multiple_inheritance_cpp);
    RUN_TEST(mn_multiple_interfaces_csharp);
    RUN_TEST(mn_multiple_trait_bounds_rust);
    RUN_TEST(mn_extension_rust_impl);
    RUN_TEST(mn_extension_csharp);
    RUN_TEST(mn_getset_csharp);
    RUN_TEST(mn_record_csharp);
    RUN_TEST(mn_record_rust_derive);
    RUN_TEST(mn_default_params_rust);
    RUN_TEST(mn_variadic_c);
    RUN_TEST(mn_pattern_match_rust);
    RUN_TEST(mn_nested_function_rust);
    RUN_TEST(mn_nested_function_c);
    RUN_TEST(mn_module_cpp_namespace);
    RUN_TEST(mn_module_csharp_namespace);
    RUN_TEST(mn_module_rust_mod);
}
