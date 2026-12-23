/*
 * test_edge_imports.c — IMPORTS edges of C++ #include, Rust `use` and C# `using`,
 * through the whole pipeline: which file or symbol they reach, that external ones
 * reach nothing, and that an incremental update keeps them.
 */
#include "test_framework.h"
#include "repro/repro_harness.h"
#include "pipeline/pipeline_internal.h"

/* ── Harness (mirrors test_lang_contract.c) ─────────────────────────────── */

typedef struct {
    const char *name; /* fixture filename relative to a checked-in fixture root */
} EIFixtureFile;

/* Rewrite one already-indexed fixture file and index the same repository
 * again, closing `store` first. One changed file and nothing new keeps the
 * second run on an incremental route. Returns the reopened store. */
static cbm_store_t *ei_rewrite_and_reindex(RProj *lp, cbm_store_t *store,
                                           const RFile *file) {
    cbm_store_close(store);
    char path[700];
    snprintf(path, sizeof(path), "%s/%s", lp->tmpdir, file->name);
    FILE *f = cbm_fopen(path, "wb");
    if (!f)
        return NULL;
    fputs(file->content, f);
    fclose(f);

    char args[700];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\"}", lp->tmpdir);
    const char *prior = getenv("CBM_CACHE_DIR");
    char *saved = prior ? cbm_strdup(prior) : NULL;
    cbm_setenv("CBM_CACHE_DIR", lp->cachedir, 1);
    char *resp = cbm_mcp_handle_tool(lp->srv, "index_repository", args);
    free(resp);
    if (saved) {
        cbm_setenv("CBM_CACHE_DIR", saved, 1);
        free(saved);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    return cbm_store_open_path_query(lp->dbpath);
}

static char *ei_slurp_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long size = ftell(f);
    if (size < 0) {
        fclose(f);
        return NULL;
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    char *buf = (char *)calloc((size_t)size + 1, 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t nread = fread(buf, 1, (size_t)size, f);
    fclose(f);
    buf[nread] = '\0';
    return buf;
}

static cbm_store_t *ei_index_fixture_files(RProj *lp, const char *fixture_root,
                                           const EIFixtureFile *files, int nfiles) {
    RFile *loaded = (RFile *)calloc((size_t)nfiles, sizeof(RFile));
    char **contents = (char **)calloc((size_t)nfiles, sizeof(char *));
    if (!loaded || !contents) {
        free(loaded);
        free(contents);
        return NULL;
    }

    cbm_store_t *store = NULL;
    for (int i = 0; i < nfiles; i++) {
        char path[512];
        snprintf(path, sizeof(path), "%s/%s", fixture_root, files[i].name);
        contents[i] = ei_slurp_file(path);
        if (!contents[i]) {
            goto done;
        }
        loaded[i].name = files[i].name;
        loaded[i].content = contents[i];
    }

    store = rh_index_files(lp, loaded, nfiles);

done:
    for (int i = 0; i < nfiles; i++) {
        free(contents[i]);
    }
    free(contents);
    free(loaded);
    return store;
}

static int64_t ei_node_id_for_file_label(cbm_store_t *store, const char *project,
                                         const char *file_path, const char *label) {
    cbm_node_t *nodes = NULL;
    int count = 0;
    if (cbm_store_find_nodes_by_file(store, project, file_path, &nodes, &count) != CBM_STORE_OK) {
        return 0;
    }
    int64_t id = 0;
    for (int i = 0; i < count; i++) {
        if (nodes[i].label && strcmp(nodes[i].label, label) == 0) {
            id = nodes[i].id;
            break;
        }
    }
    if (id == 0 && count > 0) {
        id = nodes[0].id;
    }
    cbm_store_free_nodes(nodes, count);
    return id;
}

static int ei_edge_present(const RFile *files, int nfiles, const char *edge_type, int floor) {
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, files, nfiles);
    int got = store ? cbm_store_count_edges_by_type(store, lp.project, edge_type) : -1;
    if (got < floor) {
        fprintf(stderr, "  [%s] FAIL count=%d expected>=%d\n", edge_type, got, floor);
    }
    rh_cleanup(&lp, store);
    return got >= floor;
}

/* #2127 helper: inbound edges of `edge_type` onto the (single) node named
 * `name` with label `label`; -1 when that node is missing. */
static int ei_inbound_edges_on(cbm_store_t *store, const char *project, const char *name,
                               const char *label, const char *edge_type) {
    cbm_node_t *nodes = NULL;
    int count = 0;
    if (cbm_store_find_nodes_by_name(store, project, name, &nodes, &count) != CBM_STORE_OK) {
        return -1;
    }
    int64_t id = 0;
    for (int i = 0; i < count; i++) {
        if (nodes[i].label && strcmp(nodes[i].label, label) == 0) {
            id = nodes[i].id;
        }
    }
    cbm_store_free_nodes(nodes, count);
    if (id == 0) {
        return -1;
    }
    cbm_edge_t *edges = NULL;
    int n = 0;
    if (cbm_store_find_edges_by_target_type(store, id, edge_type, &edges, &n) != CBM_STORE_OK) {
        return -1;
    }
    cbm_store_free_edges(edges, n);
    return n;
}

/* #1934 / #2127: a `use` of an EXTERNAL crate names no symbol of the project. The
 * symbol-name fallback bound such an import to the only project definition of the
 * same name, so every call through it became an import_map CALLS edge at
 * confidence 0.95. The true project import (`use crate::util::helper`) keeps both
 * its IMPORTS and its CALLS edge. `pad` > MIN_FILES_FOR_PARALLEL (50) runs the same
 * fixture through the parallel pipeline. */
static int ei_rust_external_import_case(int pad) {
    enum { EI_BASE = 4, EI_MAX = EI_BASE + 64 };
    static char names[EI_MAX][32];
    RFile f[EI_MAX];
    int n = 0;
    f[n++] = (RFile){"Cargo.toml", "[package]\nname = \"acme\"\nversion = \"0.1.0\"\n\n"
                                   "[dependencies]\nserde_json = \"1\"\n"};
    f[n++] = (RFile){"src/view.rs", "pub struct View { n: i32 }\n"
                                    "impl View { pub fn to_string_pretty(&self) -> i32 { self.n } }\n"
                                    "pub fn from_slice(n: i32) -> i32 { n }\n"};
    f[n++] = (RFile){"src/util.rs", "pub fn helper() -> i32 { 1 }\n"};
    f[n++] = (RFile){"src/main.rs", "mod view;\nmod util;\n"
                                    "use serde_json::from_slice;\n"
                                    "use serde_json::to_string_pretty;\n"
                                    "use crate::util::helper;\n\n"
                                    "fn run(raw: &[u8]) -> i32 {\n"
                                    "    let v = from_slice(raw);\n"
                                    "    let _s = to_string_pretty(&v);\n"
                                    "    helper()\n}\n"};
    for (int i = 0; i < pad && n < EI_MAX; i++) {
        snprintf(names[n], sizeof(names[n]), "pad/mod_%02d.rs", i);
        f[n] = (RFile){names[n], "fn filler() -> i32 { 0 }\n"};
        n++;
    }
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, f, n);
    const char *p = lp.project;
    int fn_imports = store ? ei_inbound_edges_on(store, p, "from_slice", "Function", "IMPORTS") : -1;
    int fn_calls = store ? ei_inbound_edges_on(store, p, "from_slice", "Function", "CALLS") : -1;
    int m_imports =
        store ? ei_inbound_edges_on(store, p, "to_string_pretty", "Method", "IMPORTS") : -1;
    int m_calls = store ? ei_inbound_edges_on(store, p, "to_string_pretty", "Method", "CALLS") : -1;
    int good_imports = store ? ei_inbound_edges_on(store, p, "helper", "Function", "IMPORTS") : -1;
    int good_calls = store ? ei_inbound_edges_on(store, p, "helper", "Function", "CALLS") : -1;
    int ok = fn_imports == 0 && fn_calls == 0 && m_imports == 0 && m_calls == 0 &&
             good_imports >= 1 && good_calls >= 1;
    if (!ok) {
        fprintf(stderr,
                "  [ext-import pad=%d] from_slice IMPORTS=%d CALLS=%d, to_string_pretty IMPORTS=%d "
                "CALLS=%d (want 0); helper IMPORTS=%d CALLS=%d (want >=1)\n",
                pad, fn_imports, fn_calls, m_imports, m_calls, good_imports, good_calls);
    }
    rh_cleanup(&lp, store);
    return ok;
}

TEST(ei_rust_external_import_never_binds_project_symbol) {
    /* Both legs run before asserting so a failure diagnoses both drivers. */
    int sequential_ok = ei_rust_external_import_case(0);
    int parallel_ok = ei_rust_external_import_case(60);
    ASSERT_TRUE(sequential_ok);
    ASSERT_TRUE(parallel_ok);
    PASS();
}

/* C++: header include should resolve to the header file node, not the same-stem
 * source node. Also exercises angle-bracket include resolution. */
TEST(ei_cpp_header_include_targets_header_file) {
    static const EIFixtureFile fixture_files[] = {
        {"main.cpp"},           {"NodeController.h"},     {"NodeController.cpp"},
        {"SystemController.h"}, {"SystemController.cpp"},
    };

    RProj lp;
    cbm_store_t *store =
        ei_index_fixture_files(&lp, "tests/fixtures/cpp_include", fixture_files,
                               (int)(sizeof(fixture_files) / sizeof(fixture_files[0])));
    ASSERT_NOT_NULL(store);

    int64_t main_id = ei_node_id_for_file_label(store, lp.project, "main.cpp", "File");
    int64_t node_source_id =
        ei_node_id_for_file_label(store, lp.project, "NodeController.cpp", "File");
    int64_t system_source_id =
        ei_node_id_for_file_label(store, lp.project, "SystemController.cpp", "File");

    ASSERT_GT(main_id, 0);
    ASSERT_GT(node_source_id, 0);
    ASSERT_GT(system_source_id, 0);

    cbm_edge_t *edges = NULL;
    int edge_count = 0;
    int rc = cbm_store_find_edges_by_source_type(store, main_id, "IMPORTS", &edges, &edge_count);
    ASSERT_EQ(rc, CBM_STORE_OK);
    ASSERT_TRUE(edge_count >= 2);

    bool saw_node_header = false;
    bool saw_system_header = false;
    for (int i = 0; i < edge_count; i++) {
        cbm_node_t *target = (cbm_node_t *)calloc(1, sizeof(cbm_node_t));

        /* Pass target directly (no &) because it is already a pointer */
        ASSERT_EQ(cbm_store_find_node_by_id(store, edges[i].target_id, target), CBM_STORE_OK);
        ASSERT_EQ(edges[i].source_id, main_id);
        ASSERT_NEQ(edges[i].target_id, node_source_id);
        ASSERT_NEQ(edges[i].target_id, system_source_id);

        /* Use -> instead of . to access fields on a pointer */
        if (target->file_path && strcmp(target->file_path, "NodeController.h") == 0) {
            saw_node_header = true;
        }
        if (target->file_path && strcmp(target->file_path, "SystemController.h") == 0) {
            saw_system_header = true;
        }

        /* Free the node inside the loop */
        cbm_store_free_nodes(target, 1);
    }
    cbm_store_free_edges(edges, edge_count);

    ASSERT_TRUE(saw_node_header);
    ASSERT_TRUE(saw_system_header);

    rh_cleanup(&lp, store);
    PASS();
}

/* IMPORTS out of Consumer.cs onto model files, and the Run -> Build CALLS edge the
 * import yields. */
static int ei_consumer_edges_ok(cbm_store_t *store, const char *project, int want_calls) {
    int64_t source_id = ei_node_id_for_file_label(store, project, "client/Consumer.cs", "File");
    cbm_edge_t *edges = NULL;
    int edge_count = 0;
    if (source_id <= 0 || cbm_store_find_edges_by_source_type(store, source_id, "IMPORTS", &edges,
                                                              &edge_count) != CBM_STORE_OK) {
        return 0;
    }
    int into_model = 0;
    for (int i = 0; i < edge_count; i++) {
        cbm_node_t target = {0};
        if (cbm_store_find_node_by_id(store, edges[i].target_id, &target) == CBM_STORE_OK) {
            into_model += target.file_path && strncmp(target.file_path, "model/", 6) == 0;
            cbm_node_free_fields(&target);
        }
    }
    cbm_store_free_edges(edges, edge_count);
    int calls = ei_inbound_edges_on(store, project, "Build", "Method", "CALLS");
    if (into_model < 1 || calls != want_calls) {
        fprintf(stderr, "  Consumer.cs: IMPORTS into model=%d (want >=1), calls of Build=%d\n",
                into_model, calls);
    }
    return into_model >= 1 && calls == want_calls;
}

/* Graph content must not depend on whether the last index was full or
 * incremental. An incremental run hands the passes only the changed file, so the
 * namespace map must be completed from the declarations persisted for the unchanged
 * files; otherwise every import into an unchanged namespace, and the CALLS built on
 * it, is lost until the next full index. Exercised on both incremental routes
 * (closure repair, then the partial fallback), each proven by the route probe so a
 * silent fall-back to a full reindex cannot pass this. */
TEST(ei_csharp_incremental_reindex_keeps_imports_into_unchanged_namespaces) {
#define EI_CONSUMER(expr)                                                            \
    "using Acme.Model;\nnamespace Acme.Client {\n    public class Consumer {\n"      \
    "        public int Run() { return " expr "; }\n    }\n}\n"
    static const RFile f[] = {
        {"model/Target.cs", "namespace Acme.Model {\n    public class Target {\n"
                            "        public static int Build() { return 1; }\n    }\n}\n"},
        {"model/Extra.cs", "namespace Acme.Model {\n    public class Extra { public int Value; }\n}\n"},
        {"client/Consumer.cs", EI_CONSUMER("Target.Build()")}};
    /* Body-only edits: a new definition name makes the closure route decline. */
    static const RFile edit1 = {"client/Consumer.cs", EI_CONSUMER("Target.Build() + 1")};
    static const RFile edit2 = {"client/Consumer.cs", EI_CONSUMER("Target.Build() + 2")};
#undef EI_CONSUMER

    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, f, 3);
    ASSERT_NOT_NULL(store);
    ASSERT_TRUE(ei_consumer_edges_ok(store, lp.project, 1));

    store = ei_rewrite_and_reindex(&lp, store, &edit1);
    ASSERT_NOT_NULL(store);
    ASSERT_EQ(cbm_pipeline_incremental_test_last_route(), CBM_INCREMENTAL_ROUTE_CLOSURE_REPAIR);
    ASSERT_TRUE(ei_consumer_edges_ok(store, lp.project, 1));

    cbm_pipeline_incremental_test_force_legacy_partial_once();
    store = ei_rewrite_and_reindex(&lp, store, &edit2);
    ASSERT_NOT_NULL(store);
    ASSERT_EQ(cbm_pipeline_incremental_test_last_route(), CBM_INCREMENTAL_ROUTE_LEGACY_PARTIAL);
    /* That route, which only tests can force, has no declarations of the other
     * files, and without them a C# call is not guessed. */
    ASSERT_TRUE(ei_consumer_edges_ok(store, lp.project, 0));

    rh_cleanup(&lp, store);
    PASS();
}

/* Rust: `mod a;` file inclusion + `use crate::a::f` cross-module use. */
TEST(ei_rust_mod_plus_use) {
    static const RFile f[] = {
        {"a.rs", "pub fn f(x: i32) -> i32 { x + 1 }\n"},
        {"main.rs", "mod a;\nuse crate::a::f;\n\nfn main() { let _ = f(1); }\n"}};
    ASSERT_TRUE(ei_edge_present(f, 2, "IMPORTS", 1));
    PASS();
}

/* Rust: `use crate::util::helper` — top-level function in a sibling module. */
TEST(ei_rust_use_crate_path) {
    static const RFile f[] = {
        {"util.rs", "pub fn helper(x: i32) -> i32 { x * 2 }\n"},
        {"main.rs", "mod util;\nuse crate::util::helper;\n\nfn main() { let _ = helper(3); }\n"}};
    ASSERT_TRUE(ei_edge_present(f, 2, "IMPORTS", 1));
    PASS();
}

/* Rust: grouped use `use crate::ops::{add, mul}`. */
TEST(ei_rust_grouped_use) {
    static const RFile f[] = {{"ops.rs", "pub fn add(a: i32, b: i32) -> i32 { a + b }\n"
                                              "pub fn mul(a: i32, b: i32) -> i32 { a * b }\n"},
                                   {"main.rs", "mod ops;\nuse crate::ops::{add, mul};\n\n"
                                               "fn main() { let _ = add(mul(2, 3), 1); }\n"}};
    ASSERT_TRUE(ei_edge_present(f, 2, "IMPORTS", 1));
    PASS();
}

/* Rust: aliased use `use crate::util::helper as h`. */
TEST(ei_rust_aliased_use) {
    static const RFile f[] = {
        {"util.rs", "pub fn helper(x: i32) -> i32 { x + 1 }\n"},
        {"main.rs", "mod util;\nuse crate::util::helper as h;\n\nfn run() -> i32 { h(5) }\n"}};
    ASSERT_TRUE(ei_edge_present(f, 2, "IMPORTS", 1));
    PASS();
}

/* Rust: pub re-export `pub use crate::util::helper`. */
TEST(ei_rust_pub_re_export) {
    static const RFile f[] = {{"util.rs", "pub fn helper(x: i32) -> i32 { x + 1 }\n"},
                                   {"lib.rs", "mod util;\npub use crate::util::helper;\n"}};
    ASSERT_TRUE(ei_edge_present(f, 2, "IMPORTS", 1));
    PASS();
}

/* Rust: struct import `use crate::models::Config`. */
TEST(ei_rust_struct_use) {
    static const RFile f[] = {{"models.rs", "pub struct Config { pub value: i32 }\n"},
                                   {"main.rs", "mod models;\nuse crate::models::Config;\n\n"
                                               "fn make() -> Config { Config { value: 1 } }\n"}};
    ASSERT_TRUE(ei_edge_present(f, 2, "IMPORTS", 1));
    PASS();
}

/* Rust: glob use `use crate::ops::*`. */
TEST(ei_rust_glob_use) {
    static const RFile f[] = {
        {"ops.rs", "pub fn add(a: i32, b: i32) -> i32 { a + b }\n"
                   "pub fn sub(a: i32, b: i32) -> i32 { a - b }\n"},
        {"main.rs", "mod ops;\nuse crate::ops::*;\n\nfn run() -> i32 { add(sub(5, 1), 2) }\n"}};
    ASSERT_TRUE(ei_edge_present(f, 2, "IMPORTS", 1));
    PASS();
}

/* Rust: trait import `use crate::traits::Compute`. */
TEST(ei_rust_trait_use) {
    static const RFile f[] = {
        {"traits.rs", "pub trait Compute { fn run(&self) -> i32; }\n"},
        {"main.rs", "mod traits;\nuse crate::traits::Compute;\n\n"
                    "struct Impl;\nimpl Compute for Impl { fn run(&self) -> i32 { 42 } }\n"}};
    ASSERT_TRUE(ei_edge_present(f, 2, "IMPORTS", 1));
    PASS();
}

/* C#: `using App.Utils` — basic namespace import. */
TEST(ei_csharp_basic_using) {
    static const RFile f[] = {
        {"Utils.cs", "namespace App.Utils {\n"
                     "    public class Helper {\n"
                     "        public int Compute(int x) { return x + 1; }\n    }\n}\n"},
        {"Main.cs", "using App.Utils;\nnamespace App {\n"
                    "    class Main {\n"
                    "        void Run() { var h = new Helper(); _ = h.Compute(1); }\n    }\n}\n"}};
    ASSERT_TRUE(ei_edge_present(f, 2, "IMPORTS", 1));
    PASS();
}

/* C#: aliased using `using H = App.Utils.Helper`. */
TEST(ei_csharp_aliased_using) {
    static const RFile f[] = {
        {"Utils.cs",
         "namespace App.Utils {\n"
         "    public class Helper { public int Compute(int x) { return x + 1; } }\n}\n"},
        {"Main.cs", "using H = App.Utils.Helper;\nnamespace App {\n"
                    "    class Main { void Run() { var h = new H(); } }\n}\n"}};
    ASSERT_TRUE(ei_edge_present(f, 2, "IMPORTS", 1));
    PASS();
}

/* C#: `using static App.MathOps` — static member access. */
TEST(ei_csharp_using_static) {
    static const RFile f[] = {
        {"MathOps.cs", "namespace App {\n"
                       "    public static class MathOps {\n"
                       "        public static int Add(int a, int b) { return a + b; }\n    }\n}\n"},
        {"Main.cs", "using static App.MathOps;\nnamespace App {\n"
                    "    class Main { void Run() { int x = Add(1, 2); } }\n}\n"}};
    ASSERT_TRUE(ei_edge_present(f, 2, "IMPORTS", 1));
    PASS();
}

/* C#: multiple using directives in one file. */
TEST(ei_csharp_multiple_usings) {
    static const RFile f[] = {
        {"A.cs", "namespace Com.X { public class A { public int a() { return 1; } } }\n"},
        {"B.cs", "namespace Com.X { public class B { public int b() { return 2; } } }\n"},
        {"Main.cs", "using Com.X;\nnamespace Com.X {\n"
                    "    class Main { void Run() { new A().a(); new B().b(); } }\n}\n"}};
    ASSERT_TRUE(ei_edge_present(f, 3, "IMPORTS", 1));
    PASS();
}

/* C#: interface in a separate namespace imported via using. */
TEST(ei_csharp_interface_using) {
    static const RFile f[] = {
        {"Interfaces.cs", "namespace App.Contracts {\n"
                          "    public interface ICompute { int Run(int x); }\n}\n"},
        {"Impl.cs", "using App.Contracts;\nnamespace App {\n"
                    "    public class Impl : ICompute {\n"
                    "        public int Run(int x) { return x + 1; }\n    }\n}\n"}};
    ASSERT_TRUE(ei_edge_present(f, 2, "IMPORTS", 1));
    PASS();
}

/* C#: sub-namespace import `using App.Models.Domain`. */
TEST(ei_csharp_subnamespace_using) {
    static const RFile f[] = {
        {"models/User.cs", "namespace App.Models.Domain {\n"
                           "    public class User { public string Name { get; set; } }\n}\n"},
        {"service/Svc.cs", "using App.Models.Domain;\nnamespace App.Service {\n"
                           "    public class UserService {\n"
                           "        public string Greet(User u) { return \"Hello \" + u.Name; }\n"
                           "    }\n}\n"}};
    ASSERT_TRUE(ei_edge_present(f, 2, "IMPORTS", 1));
    PASS();
}

/* C#: file-scoped namespace + using (C# 10 style). */
TEST(ei_csharp_file_scoped_namespace) {
    static const RFile f[] = {
        {"Ops.cs", "namespace App.Ops;\npublic static class Ops {\n"
                   "    public static int Add(int a, int b) => a + b;\n}\n"},
        {"Main.cs", "using App.Ops;\nnamespace App.Main;\npublic class Main {\n"
                    "    public void Run() { int x = Ops.Add(1, 2); }\n}\n"}};
    ASSERT_TRUE(ei_edge_present(f, 2, "IMPORTS", 1));
    PASS();
}

/* Two manifests can declare the same package name: a repository's own Cargo.toml
 * and a test fixture's copy of it. Which extraction worker parses which manifest
 * is thread scheduling, so the package map must not depend on it. The manifest
 * nearest the repository root wins, and an equal depth is settled by path. */
static char *ei_pkgmap_winner(const char *first_worker_manifest,
                              const char *second_worker_manifest) {
    static const char cargo[] = "[package]\nname = \"acme-tool\"\nversion = \"0.1.0\"\n";
    cbm_pkg_entries_t workers[2];
    cbm_pkg_entries_init(&workers[0]);
    cbm_pkg_entries_init(&workers[1]);
    bool parsed = cbm_pkgmap_try_parse("Cargo.toml", first_worker_manifest, cargo, (int)strlen(cargo),
                                       &workers[0]) &&
                  cbm_pkgmap_try_parse("Cargo.toml", second_worker_manifest, cargo,
                                       (int)strlen(cargo), &workers[1]);
    CBMHashTable *map = parsed ? cbm_pkgmap_build(workers, 2, "proj") : NULL;
    const char *qn = map ? (const char *)cbm_ht_get(map, "acme-tool") : NULL;
    char *winner = qn ? strdup(qn) : NULL;
    if (map) {
        cbm_pkgmap_free(map);
    }
    cbm_pkg_entries_free(&workers[0]);
    cbm_pkg_entries_free(&workers[1]);
    return winner;
}

TEST(ei_pkgmap_duplicate_package_name_prefers_root_manifest_in_any_worker_order) {
    char *want = cbm_pipeline_fqn_module("proj", "src/lib");
    char *root_first = ei_pkgmap_winner("Cargo.toml", ".github/codeql/tests/fixture/Cargo.toml");
    char *fixture_first = ei_pkgmap_winner(".github/codeql/tests/fixture/Cargo.toml", "Cargo.toml");
    bool root_first_ok = want && root_first && strcmp(root_first, want) == 0;
    bool fixture_first_ok = want && fixture_first && strcmp(fixture_first, want) == 0;
    free(want);
    free(root_first);
    free(fixture_first);
    ASSERT_TRUE(root_first_ok);
    ASSERT_TRUE(fixture_first_ok);
    PASS();
}

TEST(ei_pkgmap_duplicate_package_name_at_equal_depth_is_settled_by_path) {
    char *want = cbm_pipeline_fqn_module("proj", "examples/alpha/src/lib");
    char *alpha_first = ei_pkgmap_winner("examples/alpha/Cargo.toml", "examples/beta/Cargo.toml");
    char *beta_first = ei_pkgmap_winner("examples/beta/Cargo.toml", "examples/alpha/Cargo.toml");
    bool alpha_first_ok = want && alpha_first && strcmp(alpha_first, want) == 0;
    bool beta_first_ok = want && beta_first && strcmp(beta_first, want) == 0;
    free(want);
    free(alpha_first);
    free(beta_first);
    ASSERT_TRUE(alpha_first_ok);
    ASSERT_TRUE(beta_first_ok);
    PASS();
}

SUITE(edge_imports) {
    RUN_TEST(ei_rust_external_import_never_binds_project_symbol);
    RUN_TEST(ei_cpp_header_include_targets_header_file);
    RUN_TEST(ei_csharp_incremental_reindex_keeps_imports_into_unchanged_namespaces);
    RUN_TEST(ei_rust_mod_plus_use);
    RUN_TEST(ei_rust_use_crate_path);
    RUN_TEST(ei_rust_grouped_use);
    RUN_TEST(ei_rust_aliased_use);
    RUN_TEST(ei_rust_pub_re_export);
    RUN_TEST(ei_rust_struct_use);
    RUN_TEST(ei_rust_glob_use);
    RUN_TEST(ei_rust_trait_use);
    RUN_TEST(ei_csharp_basic_using);
    RUN_TEST(ei_csharp_aliased_using);
    RUN_TEST(ei_csharp_using_static);
    RUN_TEST(ei_csharp_multiple_usings);
    RUN_TEST(ei_csharp_interface_using);
    RUN_TEST(ei_csharp_subnamespace_using);
    RUN_TEST(ei_csharp_file_scoped_namespace);
    RUN_TEST(ei_pkgmap_duplicate_package_name_prefers_root_manifest_in_any_worker_order);
    RUN_TEST(ei_pkgmap_duplicate_package_name_at_equal_depth_is_settled_by_path);
}
