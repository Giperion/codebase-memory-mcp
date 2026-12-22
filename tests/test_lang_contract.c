/*
 * test_lang_contract.c — What every language owes the graph, through the MCP
 * index_repository flow: calls attributed to the calling routine, types modelled as
 * nodes, imports and aliases followed, and each structural edge type present.
 */
#include "test_framework.h"
#include "repro/repro_harness.h"
#include "grammar_cases.h"

/* Count nodes of `label` with >=1 outbound edge. Returns -1 on query error. */
static int label_with_outbound(cbm_store_t *store, const char *project, const char *label) {
    cbm_search_params_t p = {0};
    p.project = project;
    p.label = label;
    p.min_degree = 1;
    p.max_degree = -1;
    p.limit = 50;
    cbm_search_output_t out = {0};
    int n = -1;
    if (cbm_store_search(store, &p, &out) == CBM_STORE_OK) {
        n = out.count;
    }
    cbm_store_search_free(&out);
    return n;
}

/* Callables (Function OR Method) that have >=1 outbound edge — the cross-language
 * "calls are attributed to the calling routine, not lumped on the file/Module
 * node" invariant (a mis-attributed call would leave the callable at degree 0). */
static int callables_with_outbound(cbm_store_t *store, const char *project) {
    int fn = label_with_outbound(store, project, "Function");
    int mt = label_with_outbound(store, project, "Method");
    return (fn < 0 ? 0 : fn) + (mt < 0 ? 0 : mt);
}

/* Count "type-like" nodes across the labels different languages use for a
 * user-defined type (class/struct/interface/enum/trait/type alias). Lets a
 * contract assert "the type was modeled" without hard-coding one label. */
static int type_like_nodes(cbm_store_t *store, const char *project) {
    static const char *labels[] = {"Class", "Struct", "Interface", "Enum", "Trait", "Type", NULL};
    int total = 0;
    for (int i = 0; labels[i]; i++) {
        int n = rh_count_label(store, project, labels[i]);
        if (n > 0) {
            total += n;
        }
    }
    return total;
}

/* C: a function that calls another must yield a CALLS edge attributed to the
 * CALLING FUNCTION (not lumped onto the file/Module node). */
static const char *C_SRC = "static int helper(int x) { return x + 1; }\n"
                           "int run(int y) {\n"
                           "    int a = helper(y);\n"
                           "    return helper(a);\n"
                           "}\n";

TEST(contract_c_calls_attributed_to_function) {
    RProj lp;
    cbm_store_t *store = rh_index(&lp, "a.c", C_SRC);
    int calls = store ? cbm_store_count_edges_by_type(store, lp.project, "CALLS") : -1;
    int fn_callers = store ? callables_with_outbound(store, lp.project) : -1;
    rh_cleanup(&lp, store);
    ASSERT_TRUE(calls >= 1);      /* run() -> helper() */
    ASSERT_TRUE(fn_callers >= 1); /* the CALLS must hang off a Function, not Module */
    PASS();
}

typedef struct {
    int ok; /* graph DB opened */
    int calls;
    int callers; /* callables (Function/Method) with an outbound edge */
    int types;   /* type-like nodes */
    int imports;
} LangMetrics;

static LangMetrics lang_metrics(const RFile *files, int nfiles) {
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, files, nfiles);
    LangMetrics m = {0};
    if (store) {
        m.ok = 1;
        m.calls = cbm_store_count_edges_by_type(store, lp.project, "CALLS");
        m.callers = callables_with_outbound(store, lp.project);
        m.types = type_like_nodes(store, lp.project);
        m.imports = cbm_store_count_edges_by_type(store, lp.project, "IMPORTS");
    }
    rh_cleanup(&lp, store);
    return m;
}

/* Rust: struct + impl methods + method call. */
TEST(contract_rust_methods) {
    static const RFile f[] = {
        {"calc.rs", "struct Calc {\n    base: i32,\n}\n\n"
                    "impl Calc {\n"
                    "    fn helper(&self, x: i32) -> i32 { self.base + x }\n"
                    "    fn run(&self, y: i32) -> i32 { self.helper(y) }\n}\n\n"
                    "fn main() {\n    let c = Calc { base: 1 };\n    let _ = c.run(2);\n}\n"}};
    LangMetrics m = lang_metrics(f, 1);
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.calls >= 1);
    ASSERT_TRUE(m.callers >= 1);
    ASSERT_TRUE(m.types >= 1); /* struct Calc */
    PASS();
}

/* C#: class with methods + intra-class call. */
TEST(contract_csharp_methods) {
    static const RFile f[] = {{"Calc.cs", "namespace App {\n"
                                             "    class Calc {\n"
                                             "        public int Helper(int x) { return x + 1; }\n"
                                             "        public int Run(int y) { return Helper(y); }\n"
                                             "    }\n}\n"}};
    LangMetrics m = lang_metrics(f, 1);
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.calls >= 1);
    ASSERT_TRUE(m.callers >= 1);
    ASSERT_TRUE(m.types >= 1); /* class Calc */
    PASS();
}

/* C++: class with methods + intra-class call + call through a typed receiver. */
TEST(contract_cpp_methods) {
    static const RFile f[] = {{"calc.cpp", "class Calc {\npublic:\n"
                                           "    int helper(int x) { return x + 1; }\n"
                                           "    int run(int y) { return helper(y); }\n};\n"
                                           "int start() { Calc c; return c.run(2); }\n"}};
    LangMetrics m = lang_metrics(f, 1);
    ASSERT_TRUE(m.ok);
    ASSERT_TRUE(m.calls >= 2);
    ASSERT_TRUE(m.callers >= 2);
    ASSERT_TRUE(m.types >= 1); /* class Calc */
    PASS();
}

/* Outgoing CALLS of the only function named `caller`: *to_target counts those onto a
 * node named `target`; returns all of them, -1 when the caller is not unique. */
static int calls_from(cbm_store_t *store, const char *project, const char *caller,
                      const char *target, int *to_target) {
    *to_target = 0;
    cbm_node_t *nodes = NULL;
    int count = 0;
    if (!store || cbm_store_find_nodes_by_name(store, project, caller, &nodes, &count) != CBM_STORE_OK ||
        count != 1) {
        cbm_store_free_nodes(nodes, count);
        return -1;
    }
    int64_t id = nodes[0].id;
    cbm_store_free_nodes(nodes, count);
    cbm_edge_t *edges = NULL;
    int n = 0;
    if (cbm_store_find_edges_by_source_type(store, id, "CALLS", &edges, &n) != CBM_STORE_OK) {
        return -1;
    }
    for (int i = 0; i < n; i++) {
        cbm_node_t node = {0};
        if (cbm_store_find_node_by_id(store, edges[i].target_id, &node) == CBM_STORE_OK) {
            *to_target += node.name && strcmp(node.name, target) == 0;
            cbm_node_free_fields(&node);
        }
    }
    cbm_store_free_edges(edges, n);
    return n;
}

/* A call through an aliased import reaches the imported function; one through an
 * alias of an unknown module reaches nothing (no invented edge). */
TEST(contract_rust_aliased_use_calls) {
    static const RFile f[] = {
        {"gate.rs", "pub fn validate(x: i32) -> i32 { x }\n"},
        {"main.rs", "mod gate;\nuse crate::gate::validate as check;\n"
                    "use ghost_module::nope as ghost;\n\n"
                    "fn submit(y: i32) -> i32 { check(y) }\n"
                    "fn haunted(y: i32) -> i32 { ghost(y) }\n"}};
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, f, 2);
    int to_validate = 0;
    int unused = 0;
    int submit = calls_from(store, lp.project, "submit", "validate", &to_validate);
    int haunted = calls_from(store, lp.project, "haunted", "validate", &unused);
    rh_cleanup(&lp, store);
    ASSERT_EQ(submit, 1);
    ASSERT_EQ(to_validate, 1);
    ASSERT_EQ(haunted, 0);
    PASS();
}

enum { GRAMMAR_BREADTH_MAX = 300, GRAMMAR_PATH_BUF = 96 };

/* Non-structural node count for a file (excludes the File/Module/Folder/Package
 * wrappers the pipeline always creates) — i.e. how many defs reached the graph. */
static int def_nodes_for_file(cbm_store_t *store, const char *project, const char *rel) {
    cbm_node_t *nodes = NULL;
    int count = 0;
    if (cbm_store_find_nodes_by_file(store, project, rel, &nodes, &count) != CBM_STORE_OK) {
        return -1;
    }
    int defs = 0;
    for (int i = 0; i < count; i++) {
        const char *l = nodes[i].label;
        if (l && strcmp(l, "File") != 0 && strcmp(l, "Module") != 0 && strcmp(l, "Folder") != 0 &&
            strcmp(l, "Package") != 0 && strcmp(l, "Directory") != 0) {
            defs++;
        }
    }
    cbm_store_free_nodes(nodes, count);
    return count == 0 ? -1 : defs; /* -1 signals "file not indexed at all" */
}

/* On a breadth failure, explain WHY: does direct extraction (no pipeline, no
 * timeout) yield defs, and what node labels did the pipeline actually create for
 * the file? Distinguishes "extraction itself broke" from "extraction works but
 * the def didn't reach the graph / got an unexpected label". */
static void breadth_diag(cbm_store_t *store, const char *project, const char *rel,
                         const GrammarCase *c) {
    CBMFileResult *dr =
        cbm_extract_file(c->src, (int)strlen(c->src), c->lang, "lc", c->path, 0, NULL, NULL);
    int direct = dr ? dr->defs.count : -1;
    const char *direct_label = (dr && dr->defs.count > 0) ? dr->defs.items[0].label : "-";
    char labels[256] = {0};
    cbm_node_t *nodes = NULL;
    int count = 0;
    if (cbm_store_find_nodes_by_file(store, project, rel, &nodes, &count) == CBM_STORE_OK) {
        for (int i = 0; i < count && strlen(labels) < sizeof(labels) - 40; i++) {
            char one[48];
            snprintf(one, sizeof(one), "%s ", nodes[i].label ? nodes[i].label : "?");
            strncat(labels, one, sizeof(labels) - strlen(labels) - 1);
        }
    }
    cbm_store_free_nodes(nodes, count);
    fprintf(stderr, "      └─ direct_extract_defs=%d (label0=%s)  graph_labels=[%s]\n", direct,
            direct_label ? direct_label : "(null)", labels);
    if (dr) {
        cbm_free_result(dr);
    }
}

TEST(contract_all_grammars_in_graph) {
    int n = (int)CBM_GRAMMAR_CASES_COUNT;
    if (n > GRAMMAR_BREADTH_MAX) {
        n = GRAMMAR_BREADTH_MAX;
    }
    static char names[GRAMMAR_BREADTH_MAX][GRAMMAR_PATH_BUF];
    RFile files[GRAMMAR_BREADTH_MAX] = {0};
    for (int i = 0; i < n; i++) {
        snprintf(names[i], sizeof(names[i]), "g%03d/%s", i, CBM_GRAMMAR_CASES[i].path);
        files[i].name = names[i];
        files[i].content = CBM_GRAMMAR_CASES[i].src;
    }

    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, files, n);
    int total_nodes = store ? cbm_store_count_nodes(store, lp.project) : -1;

    int not_indexed = 0;
    int below_min = 0;
    int checked = 0;
    for (int i = 0; i < n; i++) {
        const GrammarCase *c = &CBM_GRAMMAR_CASES[i];
        char rel[GRAMMAR_PATH_BUF];
        snprintf(rel, sizeof(rel), "g%03d/%s", i, c->path);
        int defs = store ? def_nodes_for_file(store, lp.project, rel) : -1;
        checked++;
        if (defs < 0) {
            fprintf(stderr, "  [GRAPH-BREADTH] %-14s NOT INDEXED (0 nodes for %s)\n", c->name, rel);
            breadth_diag(store, lp.project, rel, c);
            not_indexed++;
        } else if (defs < c->min_defs) {
            fprintf(stderr, "  [GRAPH-BREADTH] %-14s defs-in-graph=%d < min=%d\n", c->name, defs,
                    c->min_defs);
            breadth_diag(store, lp.project, rel, c);
            below_min++;
        }
    }
    fprintf(stderr,
            "  [GRAPH-BREADTH] checked=%d not_indexed=%d below_min=%d total_nodes=%d (of %d "
            "grammars)\n",
            checked, not_indexed, below_min, total_nodes, n);

    rh_cleanup(&lp, store);
    ASSERT_TRUE(total_nodes > 0);
    ASSERT_EQ(not_indexed, 0);
    ASSERT_EQ(below_min, 0);
    PASS();
}

/* Index `files`, assert the named edge type appears at least `floor` times. */
static int edge_present(const RFile *files, int nfiles, const char *edge, int floor) {
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, files, nfiles);
    int got = store ? cbm_store_count_edges_by_type(store, lp.project, edge) : -1;
    if (got < floor) {
        fprintf(stderr, "  [EDGE] FAIL %-20s count=%d expected>=%d\n", edge, got, floor);
    }
    rh_cleanup(&lp, store);
    return got >= floor;
}

/* DEFINES — File -> definition, once per top-level def (purely structural). */
TEST(contract_edge_defines) {
    static const RFile f[] = {{"main.c", "static int greet(void) { return 1; }\n"
                                         "static int farewell(void) { return 2; }\n"
                                         "int main(void) { return greet() + farewell(); }\n"}};
    ASSERT_TRUE(edge_present(f, 1, "DEFINES", 3)); /* greet, farewell, main */
    PASS();
}

/* CONTAINS_FILE — Folder/Project -> File for each discovered file. */
TEST(contract_edge_contains_file) {
    static const RFile f[] = {{"pkg/util.c", "int add(int a, int b) { return a + b; }\n"},
                              {"pkg/helpers.cs", "class Greeter { public string Prefix; }\n"}};
    ASSERT_EQ(edge_present(f, 2, "CONTAINS_FILE", 2), 1);
    ASSERT_EQ(edge_present(f, 2, "CONTAINS_FOLDER", 1), 1);
    PASS();
}

/* INHERITS — subclass -> base in one file. */
TEST(contract_edge_inherits) {
    static const RFile cpp[] = {{"zoo.cpp", "class Base { public: int base() { return 0; } };\n"
                                            "class Animal : public Base { public: int speak(); };\n"
                                            "class Dog : public Animal { public: int speak(); };\n"}};
    static const RFile cs[] = {{"Zoo.cs", "class Base { int F() { return 0; } }\n"
                                          "class Animal : Base { int Speak() { return 1; } }\n"
                                          "class Dog : Animal { int Speak() { return 2; } }\n"}};
    ASSERT_TRUE(edge_present(cpp, 1, "INHERITS", 2)); /* Animal->Base, Dog->Animal */
    ASSERT_TRUE(edge_present(cs, 1, "INHERITS", 2));
    PASS();
}

/* IMPLEMENTS — Rust `impl Trait for Struct`. */
TEST(contract_edge_implements) {
    static const RFile f[] = {{"shapes.rs",
                                  "trait Greet {\n    fn hello(&self) -> String;\n}\n\n"
                                  "trait Area {\n    fn area(&self) -> f64;\n}\n\n"
                                  "struct English;\n\nstruct Square {\n    side: f64,\n}\n\n"
                                  "impl Greet for English {\n    fn hello(&self) -> String {\n"
                                  "        String::from(\"hi\")\n    }\n}\n\n"
                                  "impl Area for Square {\n    fn area(&self) -> f64 {\n"
                                  "        self.side * self.side\n    }\n}\n\n"
                                  "impl Greet for Square {\n    fn hello(&self) -> String {\n"
                                  "        String::from(\"square\")\n    }\n}\n"}};
    ASSERT_TRUE(edge_present(f, 1, "IMPLEMENTS", 2)); /* 3 impl-for blocks */
    PASS();
}

/* DECORATES — attributed def -> locally-defined attribute class. */
TEST(contract_edge_decorates) {
    static const RFile f[] = {{"Audit.cs", "using System;\n"
                                           "class AuditAttribute : Attribute {}\n"
                                           "class TraceAttribute : Attribute {}\n"
                                           "class Orders {\n"
                                           "    [Audit]\n    public int Process(int id) { return id; }\n"
                                           "    [Trace]\n    public int Cancel(int id) { return id; }\n"
                                           "    [Audit]\n    public int Refund(int id) { return id; }\n"
                                           "}\n"}};
    ASSERT_TRUE(edge_present(f, 1, "DECORATES", 3));
    PASS();
}

SUITE(lang_contract) {
    RUN_TEST(contract_c_calls_attributed_to_function);
    RUN_TEST(contract_rust_methods);
    RUN_TEST(contract_csharp_methods);
    RUN_TEST(contract_cpp_methods);
    RUN_TEST(contract_rust_aliased_use_calls);
    RUN_TEST(contract_all_grammars_in_graph);
    RUN_TEST(contract_edge_defines);
    RUN_TEST(contract_edge_contains_file);
    RUN_TEST(contract_edge_inherits);
    RUN_TEST(contract_edge_implements);
    RUN_TEST(contract_edge_decorates);
}
