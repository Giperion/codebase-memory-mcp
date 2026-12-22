/*
 * test_edge_types_probe.c — THROWS, RAISES, WRITES, DEFINES_METHOD, OVERRIDE and
 * IMPLEMENTS edges, through the whole pipeline (some with enough files for the
 * parallel one).
 */
#include "test_framework.h"
#include "repro/repro_harness.h"

/* Assert edge_type count >= floor; dump diagnostic on failure. */
static int et_edge_present(const RFile *files, int nfiles, const char *edge, int floor) {
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, files, nfiles);
    int got = store ? cbm_store_count_edges_by_type(store, lp.project, edge) : -1;
    if (got < floor) {
        fprintf(stderr, "  [ET-EDGE] FAIL %-20s count=%d expected>=%d\n", edge, got, floor);
    }
    rh_cleanup(&lp, store);
    return got >= floor;
}

/* Index meaningful[] plus PARALLEL_PAD_FILES trivial pad files to force the
 * parallel pipeline path (MIN_FILES_FOR_PARALLEL = 50). */
enum { ET_PARALLEL_PAD = 52, ET_PAD_MAX = 68 /* 52 pad + 16 meaningful */ };

static cbm_store_t *et_index_parallel(RProj *lp, const RFile *meaningful, int n_mean) {
    static char pad_name[ET_PARALLEL_PAD][48];
    static char pad_body[ET_PARALLEL_PAD][64];
    RFile files[ET_PAD_MAX] = {0};
    int n = 0;
    for (int i = 0; i < n_mean; i++) files[n++] = meaningful[i];
    for (int i = 0; i < ET_PARALLEL_PAD; i++) {
        snprintf(pad_name[i], sizeof(pad_name[i]), "pad/pad_%02d.cpp", i);
        snprintf(pad_body[i], sizeof(pad_body[i]), "int pad_%02d() { return %d; }\n", i, i);
        files[n].name    = pad_name[i];
        files[n].content = pad_body[i];
        n++;
    }
    return rh_index_files(lp, files, n);
}

/* C# — `throw new NotFoundException(...)` — checked (no Error/Panic) */
TEST(throws_csharp) {
    static const RFile meaningful[] = {
        {"Services.cs",
         "using System;\n\n"
         "namespace App {\n"
         "    class NotFoundException : Exception {\n"
         "        public NotFoundException(string msg) : base(msg) {}\n    }\n\n"
         "    class UserService {\n"
         "        public string GetUser(int id) {\n"
         "            if (id <= 0) throw new NotFoundException($\"User {id} not found\");\n"
         "            return $\"user:{id}\";\n        }\n\n"
         "        public string DeleteUser(int id) {\n"
         "            if (id <= 0) throw new NotFoundException($\"Cannot delete {id}\");\n"
         "            return \"deleted\";\n        }\n    }\n}\n"}};
    RProj lp;
    cbm_store_t *store =
        et_index_parallel(&lp, meaningful, (int)(sizeof(meaningful) / sizeof(meaningful[0])));
    int throws = store ? cbm_store_count_edges_by_type(store, lp.project, "THROWS") : -1;
    if (throws < 1) {
        fprintf(stderr, "  [ET-THROWS] C#: THROWS=%d\n", throws);
    }
    rh_cleanup(&lp, store);
    ASSERT_TRUE(throws >= 1);
    PASS();
}

/* C# — `throw new ArgumentError(...)` — runtime (name has "Error") */
TEST(raises_csharp) {
    static const RFile meaningful[] = {
        {"Guards.cs",
         "using System;\n\n"
         "namespace App {\n"
         "    class ArgumentError : Exception {\n"
         "        public ArgumentError(string msg) : base(msg) {}\n    }\n\n"
         "    static class Guard {\n"
         "        public static void NotNull(object obj, string name) {\n"
         "            if (obj == null) throw new ArgumentError($\"{name} must not be null\");\n"
         "        }\n"
         "        public static void Positive(int n, string name) {\n"
         "            if (n <= 0) throw new ArgumentError($\"{name} must be positive\");\n"
         "        }\n    }\n}\n"}};
    RProj lp;
    cbm_store_t *store =
        et_index_parallel(&lp, meaningful, (int)(sizeof(meaningful) / sizeof(meaningful[0])));
    int raises = store ? cbm_store_count_edges_by_type(store, lp.project, "RAISES") : -1;
    if (raises < 1) {
        fprintf(stderr, "  [ET-RAISES] C#: RAISES=%d\n", raises);
    }
    rh_cleanup(&lp, store);
    ASSERT_TRUE(raises >= 1);
    PASS();
}

/* Rust — local variable assignment (assignment_expression) */
TEST(writes_rust) {
    static const RFile meaningful[] = {
        {"accumulator.rs",
         "pub struct Accumulator {\n    pub total: i64,\n}\n\n"
         "impl Accumulator {\n"
         "    pub fn add(&mut self, n: i64) {\n"
         "        let total = self.total + n;\n"
         "        self.total = total;\n    }\n\n"
         "    pub fn clear(&mut self) {\n"
         "        self.total = 0;\n    }\n}\n"}};
    RProj lp;
    cbm_store_t *store =
        et_index_parallel(&lp, meaningful, (int)(sizeof(meaningful) / sizeof(meaningful[0])));
    int writes = store ? cbm_store_count_edges_by_type(store, lp.project, "WRITES") : -1;
    if (writes < 1) {
        fprintf(stderr, "  [ET-WRITES] Rust: WRITES=%d\n", writes);
    }
    rh_cleanup(&lp, store);
    ASSERT_TRUE(writes >= 1);
    PASS();
}

/* C# — property assignment inside methods */
TEST(writes_csharp) {
    static const RFile meaningful[] = {
        {"Config.cs",
         "namespace App {\n"
         "    class Config {\n"
         "        public string Host = \"localhost\";\n"
         "        public int Port = 8080;\n\n"
         "        public void SetHost(string host) {\n"
         "            Host = host;\n        }\n\n"
         "        public void SetPort(int port) {\n"
         "            Port = port;\n        }\n    }\n}\n"}};
    RProj lp;
    cbm_store_t *store =
        et_index_parallel(&lp, meaningful, (int)(sizeof(meaningful) / sizeof(meaningful[0])));
    int writes = store ? cbm_store_count_edges_by_type(store, lp.project, "WRITES") : -1;
    if (writes < 1) {
        fprintf(stderr, "  [ET-WRITES] C#: WRITES=%d\n", writes);
    }
    rh_cleanup(&lp, store);
    ASSERT_TRUE(writes >= 1);
    PASS();
}

/* Rust — struct impl methods */
TEST(defines_method_rust) {
    static const RFile f[] = {
        {"product.rs",
         "pub struct Product {\n    pub name: String,\n    pub price: f64,\n}\n\n"
         "impl Product {\n"
         "    pub fn new(name: &str, price: f64) -> Self {\n"
         "        Product { name: name.to_owned(), price }\n    }\n\n"
         "    pub fn discount(&self, pct: f64) -> f64 {\n"
         "        self.price * (1.0 - pct)\n    }\n\n"
         "    pub fn is_free(&self) -> bool {\n        self.price == 0.0\n    }\n}\n"}};
    ASSERT_TRUE(et_edge_present(f, 1, "DEFINES_METHOD", 1));
    PASS();
}

/* C# — class with multiple methods */
TEST(defines_method_csharp) {
    static const RFile f[] = {
        {"Queue.cs",
         "using System.Collections.Generic;\n\n"
         "namespace Collections {\n"
         "    public class Queue<T> {\n"
         "        private List<T> items = new List<T>();\n\n"
         "        public void Enqueue(T item) { items.Add(item); }\n"
         "        public T Dequeue() {\n"
         "            T item = items[0];\n"
         "            items.RemoveAt(0);\n"
         "            return item;\n        }\n"
         "        public int Count() { return items.Count; }\n    }\n}\n"}};
    ASSERT_TRUE(et_edge_present(f, 1, "DEFINES_METHOD", 1));
    PASS();
}

TEST(throws_cpp) {
    static const RFile f[] = {{"users.cpp", "class NotFoundException {\npublic:\n"
                                            "    explicit NotFoundException(int id) {}\n};\n"
                                            "int get_user(int id) {\n"
                                            "    if (id <= 0) throw NotFoundException(id);\n"
                                            "    return id;\n}\n"}};
    ASSERT_TRUE(et_edge_present(f, 1, "THROWS", 1));
    PASS();
}

TEST(writes_c_and_cpp) {
    static const RFile c[] = {
        {"cache.c", "static int size;\nvoid put(int n) { size = n; }\nvoid clear(void) { size = 0; }\n"}};
    static const RFile cpp[] = {
        {"counter.cpp", "class Counter {\npublic:\n    void set(int n) { total = n; }\n"
                        "    void clear() { total = 0; }\nprivate:\n    int total;\n};\n"}};
    ASSERT_TRUE(et_edge_present(c, 1, "WRITES", 1));
    ASSERT_TRUE(et_edge_present(cpp, 1, "WRITES", 1));
    PASS();
}

/* Both IMPLEMENTS (class to interface) and OVERRIDE (method to interface method),
 * from the parallel resolver. */
TEST(override_csharp_interface) {
    static const RFile f[] = {
        {"Shapes.cs", "namespace App {\n"
                      "    interface IShape { double Area(); double Perimeter(); }\n"
                      "    class Circle : IShape {\n        public double R;\n"
                      "        public double Area() { return 3.14 * R * R; }\n"
                      "        public double Perimeter() { return 6.28 * R; }\n    }\n"
                      "    class Square : IShape {\n        public double A;\n"
                      "        public double Area() { return A * A; }\n"
                      "        public double Perimeter() { return 4 * A; }\n    }\n}\n"}};
    RProj lp;
    cbm_store_t *store = et_index_parallel(&lp, f, 1);
    int overrides = store ? cbm_store_count_edges_by_type(store, lp.project, "OVERRIDE") : -1;
    int implements = store ? cbm_store_count_edges_by_type(store, lp.project, "IMPLEMENTS") : -1;
    rh_cleanup(&lp, store);
    ASSERT_EQ(overrides, 4);
    ASSERT_EQ(implements, 2);
    PASS();
}

TEST(override_cpp_virtual) {
    static const RFile f[] = {{"shapes.cpp", "class Shape {\npublic:\n"
                                             "    virtual double area() const { return 0; }\n};\n"
                                             "class Circle : public Shape {\npublic:\n"
                                             "    double area() const override { return 3; }\n};\n"}};
    ASSERT_TRUE(et_edge_present(f, 1, "OVERRIDE", 1));
    PASS();
}

TEST(defines_method_cpp) {
    static const RFile f[] = {{"stack.hpp", "class Stack {\npublic:\n"
                                            "    void push(int x) { top = x; }\n"
                                            "    int pop() { return top; }\nprivate:\n    int top;\n};\n"}};
    ASSERT_TRUE(et_edge_present(f, 1, "DEFINES_METHOD", 2));
    PASS();
}

SUITE(edge_types_probe) {
    RUN_TEST(throws_csharp);
    RUN_TEST(raises_csharp);
    RUN_TEST(writes_rust);
    RUN_TEST(writes_csharp);
    RUN_TEST(defines_method_rust);
    RUN_TEST(defines_method_csharp);
    RUN_TEST(throws_cpp);
    RUN_TEST(writes_c_and_cpp);
    RUN_TEST(override_csharp_interface);
    RUN_TEST(override_cpp_virtual);
    RUN_TEST(defines_method_cpp);
}
