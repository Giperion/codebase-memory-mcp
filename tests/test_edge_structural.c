/*
 * test_edge_structural.c — Cross-file and same-file CALLS, INHERITS, IMPLEMENTS,
 * DECORATES and USAGE edges, through the whole pipeline.
 */
#include "test_framework.h"
#include "repro/repro_harness.h"

static const char *ES_ALL_EDGE_TYPES[] = {
    "CALLS",      "CALL_REFERENCE", "CONTAINS_FILE", "CONTAINS_FOLDER", "DECORATES", "DEFINES",
    "IMPLEMENTS", "DEFINES_METHOD", "IMPORTS",       "INHERITS",        "OVERRIDE",  "READS",
    "RAISES",     "THROWS",         "USAGE",         "WRITES",          NULL};

static void es_dump_edge_histogram(cbm_store_t *store, const char *project) {
    if (!store) {
        fprintf(stderr, "      └─ (no graph DB)\n");
        return;
    }
    char line[640] = {0};
    for (int i = 0; ES_ALL_EDGE_TYPES[i]; i++) {
        int c = cbm_store_count_edges_by_type(store, project, ES_ALL_EDGE_TYPES[i]);
        if (c > 0 && strlen(line) < sizeof(line) - 48) {
            char one[64];
            snprintf(one, sizeof(one), "%s=%d ", ES_ALL_EDGE_TYPES[i], c);
            strncat(line, one, sizeof(line) - strlen(line) - 1);
        }
    }
    fprintf(stderr, "      └─ edges: [%s]\n", line[0] ? line : "(none)");
}

/* Index `files`, assert `edge` appears at least `floor` times.
 * On failure, dump the full edge histogram. */
static int es_edge_present(const RFile *files, int nfiles, const char *edge, int floor) {
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, files, nfiles);
    int got = store ? cbm_store_count_edges_by_type(store, lp.project, edge) : -1;
    if (got < floor) {
        fprintf(stderr, "  [ES-EDGE] FAIL %-20s got=%d expected>=%d\n", edge, got, floor);
        es_dump_edge_histogram(store, lp.project);
    }
    rh_cleanup(&lp, store);
    return got >= floor;
}

static int es_exact_edge_by_name(const RFile *files, int nfiles, const char *edge_type,
                                 const char *source_name, const char *target_name) {
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, files, nfiles);
    cbm_node_t *sources = NULL;
    cbm_node_t *targets = NULL;
    int source_count = 0;
    int target_count = 0;
    int matches = -1;
    if (store &&
        cbm_store_find_nodes_by_name(store, lp.project, source_name, &sources, &source_count) ==
            CBM_STORE_OK &&
        cbm_store_find_nodes_by_name(store, lp.project, target_name, &targets, &target_count) ==
            CBM_STORE_OK &&
        source_count == 1 && target_count == 1) {
        cbm_edge_t *edges = NULL;
        int edge_count = 0;
        if (cbm_store_find_edges_by_source_type(store, sources[0].id, edge_type, &edges,
                                                &edge_count) == CBM_STORE_OK) {
            matches = 0;
            for (int i = 0; i < edge_count; i++) {
                if (edges[i].target_id == targets[0].id) {
                    matches++;
                }
            }
        }
        cbm_store_free_edges(edges, edge_count);
    }
    cbm_store_free_nodes(sources, source_count);
    cbm_store_free_nodes(targets, target_count);
    rh_cleanup(&lp, store);
    return matches;
}

/* C: caller in main.c, callee declared/defined in util.c. */
TEST(es_calls_crossfile_c) {
    static const RFile f[] = {
        {"util.c",
         "int add(int a, int b) {\n    return a + b;\n}\n"},
        {"main.c",
         "int add(int a, int b);\n\nint run(int x) {\n    return add(x, 1);\n}\n"}};
    ASSERT_TRUE(es_edge_present(f, 2, "CALLS", 1)); /* run -> add */
    PASS();
}

/* C++: caller in main.cpp, callee in util.cpp. */
TEST(es_calls_crossfile_cpp) {
    static const RFile f[] = {
        {"util.cpp",
         "int multiply(int a, int b) {\n    return a * b;\n}\n"},
        {"main.cpp",
         "int multiply(int a, int b);\n\nint run(int x) {\n    return multiply(x, 3);\n}\n"}};
    ASSERT_TRUE(es_edge_present(f, 2, "CALLS", 1)); /* run -> multiply */
    PASS();
}

/* Rust: caller in main.rs, callee in lib.rs (pub fn). */
TEST(es_calls_crossfile_rust) {
    static const RFile f[] = {
        {"lib.rs",
         "pub fn square(x: i32) -> i32 {\n    x * x\n}\n"},
        {"main.rs",
         "mod lib;\n\nfn run(n: i32) -> i32 {\n    lib::square(n)\n}\n"}};
    ASSERT_TRUE(es_edge_present(f, 2, "CALLS", 1)); /* run -> square */
    PASS();
}

/* C#: caller in Main.cs calls static method from Util.cs (same namespace). */
TEST(es_calls_crossfile_csharp) {
    static const RFile f[] = {
        {"Util.cs",
         "namespace App {\n    class Util {\n"
         "        public static int Square(int x) { return x * x; }\n    }\n}\n"},
        {"Main.cs",
         "namespace App {\n    class Main {\n"
         "        public int Run(int n) { return Util.Square(n); }\n    }\n}\n"}};
    ASSERT_TRUE(es_edge_present(f, 2, "CALLS", 1)); /* Run -> Square */
    PASS();
}

TEST(es_inherits_crossfile_csharp) {
    static const RFile f[] = {
        {"Base.cs",
         "namespace App {\n    class Base {\n        public int Value() { return 0; }\n    }\n}\n"},
        {"Derived.cs",
         "namespace App {\n    class Derived : Base {\n"
         "        public int Extra() { return 1; }\n    }\n}\n"}};
    ASSERT_TRUE(es_edge_present(f, 2, "INHERITS", 1)); /* Derived -> Base */
    PASS();
}

TEST(es_inherits_crossfile_cpp) {
    static const RFile f[] = {
        {"shape.cpp",
         "class Shape {\npublic:\n    virtual int area() { return 0; }\n};\n"},
        {"circle.cpp",
         "class Shape;\n\nclass Circle : public Shape {\npublic:\n"
         "    int area() { return 3; }\n};\n"}};
    ASSERT_TRUE(es_edge_present(f, 2, "INHERITS", 1)); /* Circle -> Shape */
    PASS();
}

/* Rust cross-file IMPLEMENTS: trait in trait.rs, impl in impl.rs. */
TEST(es_implements_crossfile_rust) {
    static const RFile f[] = {
        {"trait.rs",
         "pub trait Greet {\n    fn hello(&self) -> String;\n}\n"},
        {"impl.rs",
         "use crate::trait::Greet;\n\npub struct English;\n\n"
         "impl Greet for English {\n"
         "    fn hello(&self) -> String {\n        String::from(\"hi\")\n    }\n}\n"}};
    ASSERT_TRUE(es_edge_present(f, 2, "IMPLEMENTS", 1)); /* English implements Greet */
    PASS();
}

/* C# same-file class implements interface. */
TEST(es_implements_samefile_csharp) {
    static const RFile f[] = {
        {"Worker.cs",
         "namespace App {\n    interface IWorker {\n        void Work();\n    }\n\n"
         "    class Worker : IWorker {\n        public void Work() {}\n    }\n}\n"}};
    ASSERT_TRUE(es_edge_present(f, 1, "IMPLEMENTS", 1)); /* Worker implements IWorker */
    PASS();
}

/* C# attribute — same-file. */
TEST(es_decorates_attribute_csharp) {
    static const RFile f[] = {
        {"Service.cs",
         "using System;\n\n[AttributeUsage(AttributeTargets.Method)]\nclass LogAttribute : Attribute {}\n\n"
         "namespace App {\n    class Service {\n        [Log]\n"
         "        public int Process(int x) { return x * 2; }\n    }\n}\n"}};
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, f, 1);
    int got = store ? cbm_store_count_edges_by_type(store, lp.project, "DECORATES") : -1;
    fprintf(stderr, "  [ES-EDGE] C# attribute DECORATES got=%d\n", got);
    rh_cleanup(&lp, store);
    ASSERT_TRUE(got >= 1);
    PASS();
}

/* #1692: every bracket group above a C# declaration is an attribute_list of its own.
 * Only the first one was read. */
TEST(es_decorates_stacked_attributes_csharp) {
    static const RFile f[] = {
        {"StackedAttrs.cs",
         "using System;\n\nnamespace App {\n    public class Controller {\n"
         "        [Foo]\n        [Bar(\"x\")]\n        [Baz]\n"
         "        public void Method() { }\n    }\n}\n"}};
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, f, 1);
    int got = store ? cbm_store_count_edges_by_type(store, lp.project, "DECORATES") : -1;
    rh_cleanup(&lp, store);
    ASSERT_EQ(got, 3);
    PASS();
}

/* A type named only in a signature is a USAGE of the type in the other file. */
TEST(es_usage_crossfile_cpp_csharp_rust) {
    static const RFile cpp[] = {
        {"types.h", "struct Config { int timeout; };\n"},
        {"main.cpp", "#include \"types.h\"\nint create(Config *cfg) { return cfg->timeout; }\n"}};
    static const RFile cs[] = {
        {"Types.cs", "namespace App {\n    class Config { public int Timeout; }\n}\n"},
        {"Main.cs", "namespace App {\n    class Factory {\n"
                    "        int Create(Config cfg) { return cfg.Timeout; }\n    }\n}\n"}};
    static const RFile rs[] = {
        {"types.rs", "pub struct Config { pub timeout: i32 }\n"},
        {"main.rs", "mod types;\nuse crate::types::Config;\n"
                    "fn create(cfg: &Config) -> i32 { cfg.timeout }\n"}};
    ASSERT_EQ(es_exact_edge_by_name(cpp, 2, "USAGE", "create", "Config"), 1);
    ASSERT_EQ(es_exact_edge_by_name(cs, 2, "USAGE", "Create", "Config"), 1);
    ASSERT_EQ(es_exact_edge_by_name(rs, 2, "USAGE", "create", "Config"), 1);
    PASS();
}

SUITE(edge_structural) {
    RUN_TEST(es_calls_crossfile_c);
    RUN_TEST(es_calls_crossfile_cpp);
    RUN_TEST(es_calls_crossfile_rust);
    RUN_TEST(es_calls_crossfile_csharp);
    RUN_TEST(es_inherits_crossfile_csharp);
    RUN_TEST(es_inherits_crossfile_cpp);
    RUN_TEST(es_implements_crossfile_rust);
    RUN_TEST(es_implements_samefile_csharp);
    RUN_TEST(es_decorates_attribute_csharp);
    RUN_TEST(es_decorates_stacked_attributes_csharp);
    RUN_TEST(es_usage_crossfile_cpp_csharp_rust);
}
