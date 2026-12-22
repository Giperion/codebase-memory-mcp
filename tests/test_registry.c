/*
 * test_registry.c — Tests for function registry and FQN helpers.
 *
 * RED phase: Define expected behavior for symbol registration,
 * resolution strategies, and qualified name computation.
 */
#include "test_framework.h"
#include "test_helpers.h"
#include "pipeline/pipeline.h"
#include "pipeline/pipeline_internal.h"
#include "cbm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── FQN computation ──────────────────────────────────────────────── */

TEST(fqn_simple) {
    char *qn = cbm_pipeline_fqn_compute("myproj", "cmd/server/main.cpp", "HandleRequest");
    ASSERT_NOT_NULL(qn);
    ASSERT_STR_EQ(qn, "myproj.cmd.server.main.HandleRequest");
    free(qn);
    PASS();
}

TEST(fqn_no_name) {
    char *qn = cbm_pipeline_fqn_compute("myproj", "pkg/service.cpp", NULL);
    ASSERT_NOT_NULL(qn);
    ASSERT_STR_EQ(qn, "myproj.pkg.service");
    free(qn);
    PASS();
}

TEST(fqn_index_file) {
    /* index.cpp should be stripped */
    char *qn = cbm_pipeline_fqn_compute("myproj", "src/index.cpp", "App");
    ASSERT_NOT_NULL(qn);
    ASSERT_STR_EQ(qn, "myproj.src.App");
    free(qn);
    PASS();
}

TEST(fqn_module) {
    char *qn = cbm_pipeline_fqn_module("myproj", "cmd/server/main.cpp");
    ASSERT_NOT_NULL(qn);
    ASSERT_STR_EQ(qn, "myproj.cmd.server.main");
    free(qn);
    PASS();
}

TEST(fqn_folder) {
    char *qn = cbm_pipeline_fqn_folder("myproj", "cmd/server");
    ASSERT_NOT_NULL(qn);
    ASSERT_STR_EQ(qn, "myproj.cmd.server");
    free(qn);
    PASS();
}

TEST(fqn_root_file) {
    char *qn = cbm_pipeline_fqn_compute("proj", "main.cpp", "main");
    ASSERT_NOT_NULL(qn);
    ASSERT_STR_EQ(qn, "proj.main.main");
    free(qn);
    PASS();
}

/* ── FQN collision regression tests ──────────────────────────────── */
/* Bug: the Module QN of an index file collided with the Folder QN, causing Folder
 * nodes to be overwritten during extraction. Symbols inside the file must still
 * get clean QNs (no `index` in their QN). */

TEST(fqn_index_nested_module_distinct) {
    /* Same collision test for a deeply nested index file */
    char *mod_qn =
        cbm_pipeline_fqn_module("proj", "docker-images/cloud-runs/bq-sync-api/index.cpp");
    char *folder_qn = cbm_pipeline_fqn_folder("proj", "docker-images/cloud-runs/bq-sync-api");
    ASSERT_NOT_NULL(mod_qn);
    ASSERT_NOT_NULL(folder_qn);
    ASSERT_STR_NEQ(mod_qn, folder_qn);
    free(mod_qn);
    free(folder_qn);
    PASS();
}

TEST(fqn_index_module_distinct_from_folder) {
    /* A module QN for an index file must differ from the Folder QN of its directory;
     * the module keeps `index` as the disambiguator. */
    char *mod_qn = cbm_pipeline_fqn_module("proj", "src/components/index.cpp");
    char *folder_qn = cbm_pipeline_fqn_folder("proj", "src/components");
    ASSERT_STR_EQ(mod_qn, "proj.src.components.index");
    ASSERT_STR_EQ(folder_qn, "proj.src.components");
    free(mod_qn);
    free(folder_qn);
    PASS();
}

TEST(fqn_index_symbols_get_clean_qn) {
    /* Symbols inside index.cpp must NOT have index in their QN */
    char *sym_qn = cbm_pipeline_fqn_compute("proj", "src/index.cpp", "App");
    ASSERT_NOT_NULL(sym_qn);
    ASSERT_STR_EQ(sym_qn, "proj.src.App");
    free(sym_qn);
    PASS();
}

TEST(fqn_index_file_node_distinct) {
    /* File node QN (name="__file__") for index.cpp must be distinct from Folder */
    char *file_qn = cbm_pipeline_fqn_compute("proj", "pkg/index.cpp", "__file__");
    char *folder_qn = cbm_pipeline_fqn_folder("proj", "pkg");
    ASSERT_NOT_NULL(file_qn);
    ASSERT_NOT_NULL(folder_qn);
    ASSERT_STR_NEQ(file_qn, folder_qn);
    free(file_qn);
    free(folder_qn);
    PASS();
}

TEST(fqn_regular_module_unchanged) {
    /* Non-init modules should be unaffected by the fix */
    char *qn = cbm_pipeline_fqn_module("proj", "pkg/utils.cpp");
    ASSERT_NOT_NULL(qn);
    ASSERT_STR_EQ(qn, "proj.pkg.utils");
    free(qn);
    PASS();
}

TEST(project_name_from_path) {
    char *name = cbm_project_name_from_path("/Users/dev/project");
    ASSERT_NOT_NULL(name);
    ASSERT_STR_EQ(name, "Users-dev-project");
    free(name);
    PASS();
}

TEST(project_name_from_root) {
    char *name = cbm_project_name_from_path("/");
    ASSERT_NOT_NULL(name);
    ASSERT_STR_EQ(name, "root");
    free(name);
    PASS();
}

/* ── Registry lifecycle ───────────────────────────────────────────── */

TEST(registry_create_free) {
    cbm_registry_t *r = cbm_registry_new();
    ASSERT_NOT_NULL(r);
    ASSERT_EQ(cbm_registry_size(r), 0);
    cbm_registry_free(r);
    PASS();
}

TEST(registry_free_null) {
    cbm_registry_free(NULL); /* should not crash */
    PASS();
}

TEST(registry_add_and_exists) {
    cbm_registry_t *r = cbm_registry_new();
    cbm_registry_add(r, "main", "proj.cmd.main", "Function", false);
    ASSERT_EQ(cbm_registry_size(r), 1);
    ASSERT_TRUE(cbm_registry_exists(r, "proj.cmd.main"));
    ASSERT_FALSE(cbm_registry_exists(r, "proj.cmd.other"));
    cbm_registry_free(r);
    PASS();
}

/* REG_TEST_PENALTY had no direct coverage. Of the registry call sites in this
 * suite, none registered a symbol the scorer would treat as a test, so the
 * layer that keeps production code ahead of test code was never exercised.
 * These three pin it, and pin where the verdict comes from. */
TEST(registry_prefers_non_test_over_test_candidate) {
    cbm_registry_t *r = cbm_registry_new();
    cbm_registry_add(r, "helper", "proj.app.helper", "Function", false);
    cbm_registry_add(r, "helper", "proj.harness.helper", "Function", true);

    cbm_resolution_t res = cbm_registry_resolve(r, "helper", "proj.other", NULL, NULL, 0);
    ASSERT_STR_EQ(res.qualified_name, "proj.app.helper");
    cbm_registry_free(r);
    PASS();
}

/* The verdict is the caller's, not the QN's spelling. "latest" contains "test",
 * so the scan this replaces read ordinary production code as a test and pushed
 * it below a real one; "harness" spells nothing, so the same scan read a test
 * as production. Both verdicts here are the extractor's, and both are right. */
TEST(registry_test_verdict_comes_from_the_caller_not_the_qn) {
    cbm_registry_t *r = cbm_registry_new();
    cbm_registry_add(r, "parse", "proj.latest.parse", "Function", false);
    cbm_registry_add(r, "parse", "proj.harness.parse", "Function", true);

    cbm_resolution_t res = cbm_registry_resolve(r, "parse", "proj.other", NULL, NULL, 0);
    ASSERT_STR_EQ(res.qualified_name, "proj.latest.parse");
    cbm_registry_free(r);
    PASS();
}

/* A bucket of one is returned whatever its verdict: the penalty orders
 * candidates, it does not veto them. */
TEST(registry_sole_test_candidate_still_resolves) {
    cbm_registry_t *r = cbm_registry_new();
    cbm_registry_add(r, "only", "proj.harness.only", "Function", true);

    cbm_resolution_t res = cbm_registry_resolve(r, "only", "proj.other", NULL, NULL, 0);
    ASSERT_STR_EQ(res.qualified_name, "proj.harness.only");
    cbm_registry_free(r);
    PASS();
}

/* The test-double path rule: whole directory segments named fake, mock, mocks,
 * testing or testutil. Anchored, so the
 * substrings the old QN scan tripped on (inspect, latest, contest) and
 * near-miss names (fakeroot, mockery, testingutil) stay ordinary code. */
TEST(registry_test_double_path_table) {
    static const char *const doubles[] = {
        "pkg/client/fake/clientset.cpp",
        "fake/x.cpp",
        "internal/mocks/store.cpp",
        "pkg/mock/store.cpp",
        "pkg/testing/fixtures.cpp",
        "internal/testutil/helpers.cpp",
        "src/fake/deep/nested/util.rs",
    };
    static const char *const ordinary[] = {
        "pkg/inspect/x.cpp",      "pkg/latest/x.cpp",      "pkg/contest/x.cpp", "pkg/fakeroot/x.cpp",
        "pkg/mockery/x.cpp",      "pkg/testingutil/x.cpp", "pkg/mocking.cpp",   "pkg/mock_store.cpp",
        "pkg/fake_clock.cpp", "pkg/fake.cpp",          "pkg/x/fake",       "pkg/Fake/x.cpp",
        "pkg/myfake/x.cpp",       "pkg/fake-client/x.cpp", "testing.cpp",       "",
    };
    char why[256];
    for (size_t i = 0; i < sizeof(doubles) / sizeof(doubles[0]); i++) {
        if (!cbm_registry_test_double_path(doubles[i])) {
            snprintf(why, sizeof(why), "expected a test-double path: %s", doubles[i]);
            FAIL(why);
        }
    }
    for (size_t i = 0; i < sizeof(ordinary) / sizeof(ordinary[0]); i++) {
        if (cbm_registry_test_double_path(ordinary[i])) {
            snprintf(why, sizeof(why), "expected an ordinary path: %s", ordinary[i]);
            FAIL(why);
        }
    }
    ASSERT_FALSE(cbm_registry_test_double_path(NULL));
    PASS();
}

TEST(registry_label_of) {
    cbm_registry_t *r = cbm_registry_new();
    cbm_registry_add(r, "Foo", "proj.pkg.Foo", "Class", false);
    cbm_registry_add(r, "bar", "proj.pkg.bar", "Function", false);

    ASSERT_STR_EQ(cbm_registry_label_of(r, "proj.pkg.Foo"), "Class");
    ASSERT_STR_EQ(cbm_registry_label_of(r, "proj.pkg.bar"), "Function");
    ASSERT_NULL(cbm_registry_label_of(r, "proj.pkg.baz"));

    cbm_registry_free(r);
    PASS();
}

/* A read, write or value reference that resolved to a Method goes to the
 * method's fenced `#field` twin when the class has one; nothing else moves. */
TEST(registry_value_target_field_twin) {
    cbm_registry_t *r = cbm_registry_new();
    cbm_registry_add(r, "count", "p.C.count", "Method", false);
    cbm_registry_add(r, "count", "p.C.count#field", "Field", false);
    cbm_registry_add(r, "size", "p.C.size", "Method", false);
    cbm_registry_add(r, "name", "p.C.name", "Field", false);
    ASSERT_STR_EQ(cbm_registry_value_target(r, "p.C.count"), "p.C.count#field");
    ASSERT_STR_EQ(cbm_registry_value_target(r, "p.C.size"), "p.C.size");
    ASSERT_STR_EQ(cbm_registry_value_target(r, "p.C.name"), "p.C.name");
    ASSERT_STR_EQ(cbm_registry_value_target(r, "p.C.none"), "p.C.none");
    /* the fenced field is still found by its plain name */
    const char **qns = NULL;
    int n = 0;
    ASSERT_EQ(cbm_registry_find_by_name(r, "count", &qns, &n), 0);
    ASSERT_EQ(n, 2);
    cbm_registry_free(r);
    PASS();
}

TEST(registry_find_by_name) {
    cbm_registry_t *r = cbm_registry_new();
    cbm_registry_add(r, "main", "proj.cmd.main", "Function", false);
    cbm_registry_add(r, "main", "proj.srv.main", "Function", false);
    cbm_registry_add(r, "helper", "proj.util.helper", "Function", false);

    const char **out = NULL;
    int count = 0;
    cbm_registry_find_by_name(r, "main", &out, &count);
    ASSERT_EQ(count, 2);

    cbm_registry_find_by_name(r, "helper", &out, &count);
    ASSERT_EQ(count, 1);

    cbm_registry_find_by_name(r, "nonexistent", &out, &count);
    ASSERT_EQ(count, 0);

    cbm_registry_free(r);
    PASS();
}

TEST(registry_no_duplicates) {
    cbm_registry_t *r = cbm_registry_new();
    cbm_registry_add(r, "main", "proj.cmd.main", "Function", false);
    cbm_registry_add(r, "main", "proj.cmd.main", "Function", false); /* duplicate */
    ASSERT_EQ(cbm_registry_size(r), 1);

    const char **out = NULL;
    int count = 0;
    cbm_registry_find_by_name(r, "main", &out, &count);
    ASSERT_EQ(count, 1); /* no duplicate in byName list */

    cbm_registry_free(r);
    PASS();
}

/* ── Resolution strategies ────────────────────────────────────────── */

TEST(resolve_same_module) {
    cbm_registry_t *r = cbm_registry_new();
    cbm_registry_add(r, "helper", "proj.pkg.service.helper", "Function", false);

    /* Call "helper" from the same module → should resolve */
    cbm_resolution_t res = cbm_registry_resolve(r, "helper", "proj.pkg.service", NULL, NULL, 0);
    ASSERT_STR_EQ(res.qualified_name, "proj.pkg.service.helper");
    ASSERT_STR_EQ(res.strategy, "same_module");
    ASSERT_TRUE(res.confidence >= 0.85);

    cbm_registry_free(r);
    PASS();
}

/* #1128: the strategy chain binds a member call to the caller's own module by its
 * member name, whatever the receiver looks like. */
TEST(resolve_same_module_for_every_receiver_shape) {
    cbm_registry_t *r = cbm_registry_new();
    cbm_registry_add(r, "get", "proj.pkg.service.get", "Function", false);
    static const char *const callees[] = {"axios.get", "_get_store().get", "this.get",
                                          "service.get"};
    for (size_t i = 0; i < sizeof(callees) / sizeof(callees[0]); i++) {
        cbm_resolution_t res =
            cbm_registry_resolve(r, callees[i], "proj.pkg.service", NULL, NULL, 0);
        ASSERT_STR_EQ(res.qualified_name, "proj.pkg.service.get");
        ASSERT_STR_EQ(res.strategy, "same_module");
    }
    /* The whole callee names the target. */
    cbm_resolution_t whole =
        cbm_registry_resolve(r, "proj.pkg.service.get", "proj.pkg.service", NULL, NULL, 0);
    ASSERT_STR_EQ(whole.qualified_name, "proj.pkg.service.get");
    cbm_registry_free(r);
    PASS();
}

/* #1128: a member call whose receiver names something else reaches the candidate
 * only through a name-only strategy; one whose receiver names the owner is
 * resolved through that evidence. */
TEST(resolve_qualified_receiver_awareness) {
    cbm_registry_t *r = cbm_registry_new();

    /* 1. Register a Method candidate under Class Service: proj.pkg.Service.get */
    cbm_registry_add(r, "Service", "proj.pkg.Service", "Class", false);
    cbm_registry_add(r, "get", "proj.pkg.Service.get", "Method", false);

    /* 2. Register a Module axios */
    cbm_registry_add(r, "axios", "proj.axios", "Module", false);

    /* Test Case A: Unrelated receiver that is a known module/type -> name-only
     * guess */
    /* axios.get called, axios is a known Module */
    {
        cbm_resolution_t res = cbm_registry_resolve(r, "axios.get", "proj.app", NULL, NULL, 0);
        ASSERT_STR_EQ(res.strategy, "unique_name");
    }

    /* Test Case B: Unrelated receiver that is an imported receiver -> name-only
     * guess */
    /* other_service.get called, other_service is an imported alias/key mapping to OtherService */
    {
        const char *keys[] = {"other_service"};
        const char *vals[] = {"proj.pkg.OtherService"};
        cbm_resolution_t res =
            cbm_registry_resolve(r, "other_service.get", "proj.app", keys, vals, 1);
        ASSERT_STR_EQ(res.strategy, "unique_name");
    }

    /* Test Case B2: Related receiver that is an imported receiver -> should resolve */
    /* my_service.get called, my_service is an imported alias/key mapping to Service */
    {
        const char *keys[] = {"my_service"};
        const char *vals[] = {"proj.pkg.Service"};
        cbm_resolution_t res = cbm_registry_resolve(r, "my_service.get", "proj.app", keys, vals, 1);
        ASSERT_STR_EQ(res.qualified_name, "proj.pkg.Service.get");
        ASSERT_STR_NEQ(res.strategy, "unique_name");
    }

    /* Test Case D: Fully qualified receiver matching the candidate's parent path -> should resolve
     */
    {
        cbm_resolution_t res = cbm_registry_resolve(r, "Service.get", "proj.app", NULL, NULL, 0);
        ASSERT_STR_EQ(res.qualified_name, "proj.pkg.Service.get");
    }

    /* Test Case E: Double colon C++ style qualification (e.g. Service::get) -> should resolve
     */
    {
        cbm_resolution_t res = cbm_registry_resolve(r, "Service::get", "proj.app", NULL, NULL, 0);
        ASSERT_STR_EQ(res.qualified_name, "proj.pkg.Service.get");
    }

    /* Test Case F: Function candidate behind an unrelated receiver -> name-only
     * guess */
    /* Register unique Function helper.compute */
    cbm_registry_add(r, "compute", "proj.pkg.helper.compute", "Function", false);
    {
        cbm_resolution_t res =
            cbm_registry_resolve(r, "unrelated.compute", "proj.app", NULL, NULL, 0);
        ASSERT_STR_EQ(res.strategy, "unique_name");
    }

    cbm_registry_free(r);
    PASS();
}

/* A package/namespace-qualified callee whose bare name is defined in several
 * places must resolve to the package named in the call — not collapse onto a
 * single winner. Regression for qualified cross-file calls (e.g.
 * Foo::Bar::sub()) where the same sub name exists in multiple packages. */
TEST(resolve_qualified_disambiguates_same_name) {
    cbm_registry_t *r = cbm_registry_new();
    cbm_registry_add(r, "save", "proj.lib.App.Alpha.save", "Function", false);
    cbm_registry_add(r, "save", "proj.lib.App.Beta.save", "Function", false);
    cbm_registry_add(r, "save", "proj.lib.App.Gamma.save", "Function", false);

    /* Each fully-qualified call routes to its own package. */
    cbm_resolution_t a =
        cbm_registry_resolve(r, "App::Alpha::save", "proj.lib.App.Caller", NULL, NULL, 0);
    ASSERT_STR_EQ(a.qualified_name, "proj.lib.App.Alpha.save");
    ASSERT_STR_EQ(a.strategy, "qualified_suffix");

    cbm_resolution_t b =
        cbm_registry_resolve(r, "App::Beta::save", "proj.lib.App.Caller", NULL, NULL, 0);
    ASSERT_STR_EQ(b.qualified_name, "proj.lib.App.Beta.save");

    cbm_resolution_t g =
        cbm_registry_resolve(r, "App::Gamma::save", "proj.lib.App.Caller", NULL, NULL, 0);
    ASSERT_STR_EQ(g.qualified_name, "proj.lib.App.Gamma.save");

    /* The dotted callee form (C#) disambiguates identically. */
    cbm_resolution_t dotted =
        cbm_registry_resolve(r, "App.Beta.save", "proj.lib.App.Caller", NULL, NULL, 0);
    ASSERT_STR_EQ(dotted.qualified_name, "proj.lib.App.Beta.save");
    ASSERT_STR_EQ(dotted.strategy, "qualified_suffix");

    /* A qualified callee whose tail matches NO candidate falls through to the
     * existing bare-name scoring (never a qualified_suffix result). */
    cbm_resolution_t nomatch =
        cbm_registry_resolve(r, "Other::Pkg::save", "proj.lib.App.Caller", NULL, NULL, 0);
    ASSERT_TRUE(!nomatch.strategy || strcmp(nomatch.strategy, "qualified_suffix") != 0);

    /* A bare call stays ambiguous (no qualifier → no disambiguation signal). */
    cbm_resolution_t bare = cbm_registry_resolve(r, "save", "proj.lib.App.Caller", NULL, NULL, 0);
    ASSERT_TRUE(!bare.strategy || strcmp(bare.strategy, "qualified_suffix") != 0);

    cbm_registry_free(r);
    PASS();
}

/* When two candidates share the same qualified tail, a qualified callee is
 * genuinely ambiguous and must fall through to bare-name scoring rather than
 * pick arbitrarily under the high-confidence qualified_suffix strategy. */
TEST(resolve_qualified_ambiguous_tail_falls_through) {
    cbm_registry_t *r = cbm_registry_new();
    cbm_registry_add(r, "run", "proj.svcA.Foo.Bar.run", "Function", false);
    cbm_registry_add(r, "run", "proj.svcB.Foo.Bar.run", "Function", false);

    /* "Foo::Bar::run" tail matches BOTH candidates → not unique → fall through. */
    cbm_resolution_t res =
        cbm_registry_resolve(r, "Foo::Bar::run", "proj.svcA.Caller", NULL, NULL, 0);
    ASSERT_TRUE(!res.strategy || strcmp(res.strategy, "qualified_suffix") != 0);

    cbm_registry_free(r);
    PASS();
}

/* cbm_registry_add used to discard its `name` argument and re-derive the
 * lookup key from the QN's last dot segment. That made the QN's tail load
 * bearing for the bare-name index every language shares: a Rust cfg twin,
 * minted as "add#cfg(test)", was indexed under that literal string and no bare
 * `add` callee could ever reach it. */
TEST(registry_indexes_by_passed_name_not_qn_tail) {
    cbm_registry_t *r = cbm_registry_new();
    cbm_registry_add(r, "add", "proj.lib.add#cfg(test)", "Function", false);

    cbm_resolution_t res = cbm_registry_resolve(r, "add", "proj.lib.caller", NULL, NULL, 0);
    ASSERT_STR_EQ(res.qualified_name, "proj.lib.add#cfg(test)");

    cbm_registry_free(r);
    PASS();
}

/* The derived key stays unconditional, and this pins that.
 *
 * A name may carry segments the QN's tail drops, and then the tail is the key
 * callers actually spell. An HCL block is named "resource.aws_instance.web" by
 * find_hcl_block_name while its QN tail is bare "web", which is how an
 * `aws_instance.web.id` reference reaches it. Re-keying the index on the passed
 * name would lose that lookup outright, so the fence gate above leaves these
 * shapes exactly as they were.
 *
 * The Module row registers a shape production cannot produce: every caller of
 * cbm_registry_add gates on cbm_label_is_registry_symbol, which does not admit
 * "Module". It is here because the registry's own contract is per-label-string,
 * not per-caller, and a future label change should not silently drop the stem
 * lookup a bare module reference needs. */
TEST(registry_indexes_a_dotted_name_under_its_tail_too) {
    cbm_registry_t *r = cbm_registry_new();
    cbm_registry_add(r, "resource.aws_instance.web", "proj.main.resource.aws_instance.web", "Class",
                     false);
    cbm_registry_add(r, "helper.py", "proj.pkg.helper", "Module", false);

    cbm_resolution_t tail = cbm_registry_resolve(r, "web", "proj.main", NULL, NULL, 0);
    ASSERT_STR_EQ(tail.qualified_name, "proj.main.resource.aws_instance.web");

    cbm_resolution_t whole =
        cbm_registry_resolve(r, "resource.aws_instance.web", "proj.main", NULL, NULL, 0);
    ASSERT_STR_EQ(whole.qualified_name, "proj.main.resource.aws_instance.web");

    cbm_resolution_t stem = cbm_registry_resolve(r, "helper", "proj.pkg.caller", NULL, NULL, 0);
    ASSERT_STR_EQ(stem.qualified_name, "proj.pkg.helper");

    cbm_registry_free(r);
    PASS();
}

TEST(resolve_import_map) {
    cbm_registry_t *r = cbm_registry_new();
    cbm_registry_add(r, "Process", "proj.pkg.worker.Process", "Function", false);

    /* Import map: "worker" → "proj.pkg.worker" */
    const char *keys[] = {"worker"};
    const char *vals[] = {"proj.pkg.worker"};

    /* Call "worker.Process" → should resolve via import map */
    cbm_resolution_t res =
        cbm_registry_resolve(r, "worker.Process", "proj.cmd.main", keys, vals, 1);
    ASSERT_STR_EQ(res.qualified_name, "proj.pkg.worker.Process");
    ASSERT_STR_EQ(res.strategy, "import_map");
    ASSERT_TRUE(res.confidence >= 0.90);

    cbm_registry_free(r);
    PASS();
}

/* Bare function call (no dot) routed through import_map. The candidate QN
 * must be module_qn.callee, not module_qn — otherwise lookups fall through
 * to name-based resolution and pick a same-named function from a different
 * file. Regression for the @/lib/auth-style import case. */
TEST(resolve_import_map_bare_function) {
    cbm_registry_t *r = cbm_registry_new();
    cbm_registry_add(r, "requireAdmin", "proj.lib.authorization.requireAdmin", "Function", false);
    /* Same name in another module — without the fix this is what gets picked. */
    cbm_registry_add(r, "requireAdmin", "proj.lib.users.requireAdmin", "Function", false);

    const char *keys[] = {"requireAdmin"};
    const char *vals[] = {"proj.lib.authorization"};

    cbm_resolution_t res =
        cbm_registry_resolve(r, "requireAdmin", "proj.actions.settings", keys, vals, 1);
    ASSERT_STR_EQ(res.qualified_name, "proj.lib.authorization.requireAdmin");
    ASSERT_STR_EQ(res.strategy, "import_map");

    cbm_registry_free(r);
    PASS();
}

/* Aliased bare import (`from m import f as g`, called as g()). The import-map
 * value is the full symbol QN (IMPORTS edge targets the function node), and
 * the callee at the site is the alias g — NOT f. Resolution must return the
 * symbol directly instead of appending the alias (which yields m.f.g → miss).
 * Regression for #875. */
TEST(resolve_import_map_bare_alias) {
    cbm_registry_t *r = cbm_registry_new();
    cbm_registry_add(r, "scan_bash", "proj.security_scan.scan_bash", "Function", false);
    /* Import map: alias "_scan_bash" → FULL SYMBOL QN (not the module). */
    const char *keys[] = {"_scan_bash"};
    const char *vals[] = {"proj.security_scan.scan_bash"};
    cbm_resolution_t res =
        cbm_registry_resolve(r, "_scan_bash", "proj.hooks.pre_tool", keys, vals, 1);
    ASSERT_STR_EQ(res.qualified_name, "proj.security_scan.scan_bash");
    ASSERT_STR_EQ(res.strategy, "import_map");
    cbm_registry_free(r);
    PASS();
}

/* Adversarial pin: when import_map already stores the def QN under the alias
 * key, bare alias call must CALLS→def (not invent …M.bridge_execute). Behavior
 * already on main via #875/#979; this locks the Yui G1 shape. */
TEST(resolve_import_map_aliased_from_import) {
    cbm_registry_t *r = cbm_registry_new();
    cbm_registry_add(r, "execute", "proj.services.satori_bridge.gate.execute", "Function", false);
    /* Alias ghost must not win if somehow registered. */
    cbm_registry_add(r, "bridge_execute", "proj.services.satori_bridge.gate.bridge_execute",
                     "Function", false);

    const char *keys[] = {"bridge_execute"};
    const char *vals[] = {"proj.services.satori_bridge.gate.execute"};

    cbm_resolution_t res =
        cbm_registry_resolve(r, "bridge_execute", "proj.services.yui_core.router", keys, vals, 1);
    ASSERT_STR_EQ(res.qualified_name, "proj.services.satori_bridge.gate.execute");
    ASSERT_STR_EQ(res.strategy, "import_map");

    cbm_registry_free(r);
    PASS();
}

TEST(resolve_unique_name) {
    cbm_registry_t *r = cbm_registry_new();
    cbm_registry_add(r, "UniqueFunc", "proj.deep.path.UniqueFunc", "Function", false);

    /* Call "UniqueFunc" — only one candidate project-wide */
    cbm_resolution_t res =
        cbm_registry_resolve(r, "UniqueFunc", "proj.other.module", NULL, NULL, 0);
    ASSERT_STR_EQ(res.qualified_name, "proj.deep.path.UniqueFunc");
    ASSERT_STR_EQ(res.strategy, "unique_name");

    cbm_registry_free(r);
    PASS();
}

TEST(resolve_unresolved) {
    cbm_registry_t *r = cbm_registry_new();
    cbm_registry_add(r, "foo", "proj.pkg.foo", "Function", false);

    /* Call "nonexistent" — not in registry */
    cbm_resolution_t res = cbm_registry_resolve(r, "nonexistent", "proj.other", NULL, NULL, 0);
    ASSERT_TRUE(res.qualified_name == NULL || res.qualified_name[0] == '\0');

    cbm_registry_free(r);
    PASS();
}

TEST(resolve_many_nodes) {
    cbm_registry_t *r = cbm_registry_new();
    /* Add 500 functions */
    for (int i = 0; i < 500; i++) {
        char name[32], qn[64];
        snprintf(name, sizeof(name), "func_%d", i);
        snprintf(qn, sizeof(qn), "proj.pkg.func_%d", i);
        cbm_registry_add(r, name, qn, "Function", false);
    }
    ASSERT_EQ(cbm_registry_size(r), 500);

    /* Resolve one */
    cbm_resolution_t res = cbm_registry_resolve(r, "func_250", "proj.pkg", NULL, NULL, 0);
    ASSERT_STR_EQ(res.qualified_name, "proj.pkg.func_250");

    cbm_registry_free(r);
    PASS();
}

/* ── Suffix match resolution ──────────────────────────────────── */

TEST(resolve_suffix_match) {
    cbm_registry_t *r = cbm_registry_new();
    cbm_registry_add(r, "Process", "proj.svcA.Process", "Function", false);
    cbm_registry_add(r, "Process", "proj.svcB.Process", "Function", false);

    /* Caller in svcA — should prefer svcA via import distance */
    cbm_resolution_t res = cbm_registry_resolve(r, "Process", "proj.svcA.caller", NULL, NULL, 0);
    ASSERT_STR_EQ(res.qualified_name, "proj.svcA.Process");
    ASSERT_STR_EQ(res.strategy, "suffix_match");
    ASSERT_TRUE(res.confidence >= 0.50 && res.confidence <= 0.60);

    cbm_registry_free(r);
    PASS();
}

/* A name with more than REG_MAX_CANDIDATES (256) registered definitions is
 * unresolvable by name alone: the candidate penalty floors its confidence to
 * ~3/count (noise), while walking the candidate array per file dominated
 * usage-resolution CPU on the Linux kernel ("flags"/"dev"/"list_head" have
 * 4-7k definitions each). resolve must bail out with an empty result instead
 * of scanning and emitting a near-zero-confidence edge. */
TEST(resolve_caps_unresolvably_ambiguous_names) {
    cbm_registry_t *r = cbm_registry_new();
    for (int i = 0; i < 300; i++) {
        char qn[64];
        snprintf(qn, sizeof(qn), "proj.mod%d.flags", i);
        cbm_registry_add(r, "flags", qn, "Variable", false);
    }
    cbm_resolution_t res = cbm_registry_resolve(r, "flags", "proj.other.caller", NULL, NULL, 0);
    ASSERT_TRUE(res.qualified_name == NULL || res.qualified_name[0] == '\0');

    /* Same-module resolution still wins regardless of candidate count. */
    res = cbm_registry_resolve(r, "flags", "proj.mod7", NULL, NULL, 0);
    ASSERT_STR_EQ(res.qualified_name, "proj.mod7.flags");
    ASSERT_STR_EQ(res.strategy, "same_module");

    cbm_registry_free(r);
    PASS();
}

/* #2924: the candidate cap is for names that would have to be weighed. A
 * qualified callee whose whole tail names exactly one candidate needs none,
 * so it resolves however crowded the bare name is. */
TEST(resolve_qualified_callee_past_candidate_cap_issue2924) {
    cbm_registry_t *r = cbm_registry_new();
    for (int i = 0; i < 300; i++) {
        char qn[64];
        snprintf(qn, sizeof(qn), "proj.mod%d.S.new", i);
        cbm_registry_add(r, "new", qn, "Method", false);
    }
    cbm_registry_add(r, "new", "proj.other.Other.new", "Method", false);

    cbm_resolution_t res =
        cbm_registry_resolve(r, "other::Other::new", "proj.app.run", NULL, NULL, 0);
    ASSERT_NOT_NULL(res.qualified_name);
    ASSERT_STR_EQ(res.qualified_name, "proj.other.Other.new");
    ASSERT_STR_EQ(res.strategy, "qualified_suffix");

    /* A tail several candidates share, one none has, and the bare name all
     * stay unresolved. */
    res = cbm_registry_resolve(r, "S::new", "proj.app.run", NULL, NULL, 0);
    ASSERT_TRUE(res.qualified_name == NULL || res.qualified_name[0] == '\0');
    res = cbm_registry_resolve(r, "Missing::new", "proj.app.run", NULL, NULL, 0);
    ASSERT_TRUE(res.qualified_name == NULL || res.qualified_name[0] == '\0');
    res = cbm_registry_resolve(r, "new", "proj.app.run", NULL, NULL, 0);
    ASSERT_TRUE(res.qualified_name == NULL || res.qualified_name[0] == '\0');

    cbm_registry_free(r);
    PASS();
}

/* Past the cap, the tail answers only for a qualifier that names this
 * project's own namespace: a dependency's name that ends like a project
 * definition abstains, as it did before the cap was lifted for tails. */
static cbm_registry_t *crowded_registry(const char *name, const char *label) {
    cbm_registry_t *r = cbm_registry_new();
    for (int i = 0; i < 300; i++) {
        char qn[64];
        snprintf(qn, sizeof(qn), "proj.pad%d.S.%s", i, name);
        cbm_registry_add(r, name, qn, label, false);
    }
    return r;
}

static bool resolves_to(cbm_resolution_t res, const char *qn) {
    return res.qualified_name && strcmp(res.qualified_name, qn) == 0 &&
           strcmp(res.strategy, "qualified_suffix") == 0;
}

static bool unresolved(cbm_resolution_t res) {
    return res.qualified_name == NULL || res.qualified_name[0] == '\0';
}

TEST(resolve_past_cap_rust_dependency_root_abstains_issue2924) {
    /* tokio: `use std::sync::atomic::AtomicUsize;` then `AtomicUsize::new(0)`
     * must not land on the project's own loom shim. */
    cbm_registry_t *r = crowded_registry("new", "Method");
    cbm_registry_add(r, "new", "proj.loom.shim.AtomicUsize.new", "Method", false);
    cbm_registry_add(r, "new", "proj.shapes.Square.new", "Method", false);
    /* The project's own namespaces, as the caller reaches them. */
    ASSERT_TRUE(unresolved(
        cbm_registry_resolve_lang(r, "AtomicUsize::new", "proj.sync.x", NULL, NULL, 0, CBM_LANG_RUST)));
    ASSERT_TRUE(unresolved(cbm_registry_resolve_lang(r, "atomic::AtomicUsize::new", "proj.sync.x",
                                                     NULL, NULL, 0, CBM_LANG_RUST)));
    ASSERT_TRUE(resolves_to(cbm_registry_resolve_lang(r, "shapes::Square::new", "proj.app.run",
                                                      NULL, NULL, 0, CBM_LANG_RUST),
                            "proj.shapes.Square.new"));
    cbm_registry_free(r);
    PASS();
}

TEST(resolve_past_cap_rust_sibling_namespace_and_import_resolve_issue2924) {
    cbm_registry_t *r = crowded_registry("new", "Method");
    cbm_registry_add(r, "new", "proj.loom.shim.AtomicUsize.new", "Method", false);
    /* The same tail needs the caller beside it, or an import that bound its root. */
    ASSERT_TRUE(unresolved(cbm_registry_resolve_lang(r, "shim::AtomicUsize::new", "proj.sync.x",
                                                     NULL, NULL, 0, CBM_LANG_RUST)));
    ASSERT_TRUE(resolves_to(cbm_registry_resolve_lang(r, "shim::AtomicUsize::new", "proj.loom.x",
                                                      NULL, NULL, 0, CBM_LANG_RUST),
                            "proj.loom.shim.AtomicUsize.new"));
    const char *keys[] = {"shim"};
    const char *vals[] = {"proj.elsewhere.unrelated"};
    ASSERT_TRUE(resolves_to(cbm_registry_resolve_lang(r, "shim::AtomicUsize::new", "proj.sync.x",
                                                      keys, vals, 1, CBM_LANG_RUST),
                            "proj.loom.shim.AtomicUsize.new"));
    cbm_registry_free(r);
    PASS();
}

TEST(resolve_past_cap_rust_project_import_name_resolves_issue2924) {
    /* `use crate::loom::cell::UnsafeCell;` through a re-export: the import does
     * not resolve, but its path starts in the project. */
    cbm_registry_t *r = crowded_registry("new", "Method");
    cbm_registry_add(r, "new", "proj.mocks.UnsafeCell.new", "Method", false);
    const char *names[] = {"UnsafeCell"};
    cbm_registry_project_names_begin(names, 1);
    cbm_resolution_t res = cbm_registry_resolve_lang(r, "UnsafeCell::new", "proj.sync.x", NULL,
                                                     NULL, 0, CBM_LANG_RUST);
    cbm_registry_project_names_end();
    ASSERT_TRUE(resolves_to(res, "proj.mocks.UnsafeCell.new"));
    /* The names end with their file. */
    ASSERT_TRUE(unresolved(cbm_registry_resolve_lang(r, "UnsafeCell::new", "proj.sync.x", NULL,
                                                     NULL, 0, CBM_LANG_RUST)));
    cbm_registry_free(r);
    PASS();
}

TEST(resolve_past_cap_rust_method_call_abstains_issue2924) {
    /* `server.index()` is a method call on a value, not a path into the module
     * `server` that happens to sit beside the caller. */
    cbm_registry_t *r = crowded_registry("index", "Method");
    cbm_registry_add(r, "index", "proj.src.server.index", "Function", false);
    ASSERT_TRUE(unresolved(cbm_registry_resolve_call_lang(r, "server.index", "proj.src.sync", NULL,
                                                          NULL, 0, CBM_LANG_RUST)));
    ASSERT_TRUE(resolves_to(cbm_registry_resolve_call_lang(r, "server::index", "proj.src.sync",
                                                           NULL, NULL, 0, CBM_LANG_RUST),
                            "proj.src.server.index"));
    cbm_registry_free(r);
    PASS();
}

TEST(resolve_past_cap_csharp_external_namespace_abstains_issue2924) {
    /* `http.Get` on an external library, with a project namespace of the same name. */
    cbm_registry_t *r = crowded_registry("Get", "Function");
    cbm_registry_add(r, "Get", "proj.internal.http.Get", "Function", false);
    ASSERT_TRUE(unresolved(cbm_registry_resolve_lang(r, "http.Get", "proj.cmd.main", NULL, NULL, 0,
                                                     CBM_LANG_CSHARP)));
    /* From inside that namespace's own tree it is the project's. */
    ASSERT_TRUE(resolves_to(cbm_registry_resolve_lang(r, "http.Get", "proj.internal.http.client",
                                                      NULL, NULL, 0, CBM_LANG_CSHARP),
                            "proj.internal.http.Get"));
    cbm_registry_free(r);
    PASS();
}

TEST(resolve_past_cap_base_name_leaves_members_out_issue2924) {
    /* A qualified base-class name past the cap: a Method whose QN ends alike
     * competes for it unless members are left out, as for a base elsewhere. */
    cbm_registry_t *r = crowded_registry("Base", "Method");
    cbm_registry_add(r, "Base", "proj.ns.Base", "Class", false);
    cbm_registry_add(r, "Base", "proj.other.ns.Base", "Method", false);
    ASSERT_TRUE(resolves_to(
        cbm_registry_resolve_base(r, "ns::Base", "proj.app.run", NULL, NULL, 0, CBM_LANG_RUST),
        "proj.ns.Base"));
    /* An ordinary reference still counts the Method, so the tail is shared. */
    ASSERT_TRUE(unresolved(
        cbm_registry_resolve_lang(r, "ns::Base", "proj.app.run", NULL, NULL, 0, CBM_LANG_RUST)));
    cbm_registry_free(r);
    PASS();
}

/* ── Import map suffix resolution ─────────────────────────────── */

TEST(resolve_import_map_suffix) {
    cbm_registry_t *r = cbm_registry_new();
    cbm_registry_add(r, "Foo", "proj.other.sub.Foo", "Function", false);

    const char *keys[] = {"other"};
    const char *vals[] = {"proj.other"};

    /* "other.Foo" → exact "proj.other.Foo" not found →
     * suffix scan finds "proj.other.sub.Foo" */
    cbm_resolution_t res = cbm_registry_resolve(r, "other.Foo", "proj.pkg", keys, vals, 1);
    ASSERT_STR_EQ(res.qualified_name, "proj.other.sub.Foo");
    ASSERT_STR_EQ(res.strategy, "import_map_suffix");
    ASSERT_TRUE(res.confidence >= 0.80 && res.confidence <= 0.90);

    cbm_registry_free(r);
    PASS();
}

/* ── Import reachability tests ────────────────────────────────── */

TEST(resolve_is_import_reachable) {
    /* Test import reachability through unique_name confidence penalty.
     * is_import_reachable is static, so we test it indirectly. */
    cbm_registry_t *r = cbm_registry_new();
    cbm_registry_add(r, "Helper", "proj.shared.utils.Helper", "Function", false);

    /* With import covering the module → full confidence */
    const char *keys1[] = {"utils"};
    const char *vals1[] = {"proj.shared.utils"};
    cbm_resolution_t res = cbm_registry_resolve(r, "Helper", "proj.caller", keys1, vals1, 1);
    ASSERT_STR_EQ(res.strategy, "unique_name");
    ASSERT_TRUE(res.confidence >= 0.70); /* 0.75, not halved */

    /* With import NOT covering the module → halved */
    const char *keys2[] = {"other"};
    const char *vals2[] = {"proj.other"};
    res = cbm_registry_resolve(r, "Helper", "proj.caller", keys2, vals2, 1);
    ASSERT_STR_EQ(res.strategy, "unique_name");
    ASSERT_TRUE(res.confidence <= 0.40); /* 0.75 * 0.5 = 0.375 */

    cbm_registry_free(r);
    PASS();
}

TEST(resolve_import_reachable_prefix) {
    /* "proj.handler.sub.Process" should be reachable via import "proj.handler" */
    cbm_registry_t *r = cbm_registry_new();
    cbm_registry_add(r, "Process", "proj.handler.sub.Process", "Function", false);

    const char *keys[] = {"handler"};
    const char *vals[] = {"proj.handler"};
    cbm_resolution_t res = cbm_registry_resolve(r, "Process", "proj.caller", keys, vals, 1);
    ASSERT_STR_EQ(res.strategy, "unique_name");
    ASSERT_TRUE(res.confidence >= 0.70); /* reachable → no penalty */

    cbm_registry_free(r);
    PASS();
}

/* The per-file reachability memo answers exactly what the uncached check
 * answers, file after file: its key arena opens on the first memoized key and
 * is destroyed with the file, and one key is longer than the arena's first
 * block. The two files import different packages, so a memo leaking between
 * files would flip an answer. Read through the confidence of a unique_name
 * answer, which is halved for an unreachable candidate. */
TEST(reach_cache_memo_matches_uncached_across_files) {
    static char long_qn[6000];
    memset(long_qn, 'a', sizeof(long_qn) - 1);
    long_qn[sizeof(long_qn) - 1] = '\0';
    memcpy(long_qn, "pkg.io.", 7);
    long_qn[5000] = '.';
    memcpy(long_qn + sizeof(long_qn) - 1 - strlen(".Longest"), ".Longest", strlen(".Longest"));
    const char *names[] = {"Reader", "Dial", "Println", "Longest"};
    const char *cands[] = {"pkg.io.Reader", "pkg.net.Dial", "other.fmt.Println", long_qn};
    enum { NCANDS = 4 };
    cbm_registry_t *r = cbm_registry_new();
    for (int i = 0; i < NCANDS; i++) {
        cbm_registry_add(r, names[i], cands[i], "Function", false);
    }
    const char *keys[] = {"alias_a", "alias_b"};
    const char *imports_io[] = {"pkg.io"};
    const char *imports_net[] = {"pkg.net", "other.fmt"};
    for (int file = 0; file < 4; file++) {
        bool io = (file % 2) == 0;
        const char **imports = io ? imports_io : imports_net;
        int nimports = io ? 1 : 2;
        double expect[NCANDS];
        for (int i = 0; i < NCANDS; i++) {
            cbm_resolution_t res =
                cbm_registry_resolve(r, names[i], "far.caller", keys, imports, nimports);
            ASSERT_STR_EQ(res.strategy, "unique_name");
            expect[i] = res.confidence;
        }
        /* the uncached answers really differ between the files */
        ASSERT_EQ(expect[0] >= 0.70, io);
        ASSERT_EQ(expect[1] >= 0.70, !io);
        ASSERT_EQ(expect[3] >= 0.70, io);
        cbm_registry_reach_cache_begin(8);
        for (int pass = 0; pass < 2; pass++) { /* the second pass is served by the memo */
            for (int i = 0; i < NCANDS; i++) {
                cbm_resolution_t res =
                    cbm_registry_resolve(r, names[i], "far.caller", keys, imports, nimports);
                ASSERT_FLOAT_EQ(res.confidence, expect[i], 1e-9);
            }
        }
        cbm_registry_reach_cache_end();
    }
    cbm_registry_free(r);
    PASS();
}

/* ── Negative import evidence ─────────────────────────────────── */

TEST(negative_import_rejects_unimported) {
    cbm_registry_t *r = cbm_registry_new();
    cbm_registry_add(r, "Process", "proj.billing.Process", "Function", false);
    cbm_registry_add(r, "Process", "proj.handler.Process", "Function", false);

    /* Import only handler's module — suffix_match should prefer handler */
    const char *keys[] = {"handler"};
    const char *vals[] = {"proj.handler"};
    cbm_resolution_t res = cbm_registry_resolve(r, "Process", "proj.caller", keys, vals, 1);
    ASSERT_STR_EQ(res.qualified_name, "proj.handler.Process");

    cbm_registry_free(r);
    PASS();
}

/* ── Ties and cross-language guesses ─────────────────────────────── */

/* Same-named candidates that tie on test-status and namespace proximity used
 * to be settled by bucket position, i.e. by the order files were registered:
 * two indexes of one kernel tree differed by 632 CALLS edges, `dev_name`
 * landing on any of twenty same-named struct fields or on nothing at all.
 * The tie is now a function of the candidate set: the more plainly callable
 * candidate (the function over the fields), then the smaller QN, whichever
 * order the registry was built in (O9). */
TEST(registry_tie_break_is_independent_of_registration_order) {
    const char *cands[] = {
        "proj.drivers.media.cec.i2c.ch7322.ch7322_conn_match.dev_name", /* struct field */
        "proj.sound.soc.codecs.tas2783-sdw.tas2783_prv.dev_name",       /* struct field */
        "proj.include.linux.device.dev_name",                           /* the function */
        "proj.arch.um.drivers.pty.pty_chan.dev_name",                   /* struct field */
    };
    const char *labels[] = {"Field", "Field", "Function", "Field"};
    const int n = 4;

    cbm_registry_t *forward = cbm_registry_new();
    cbm_registry_t *backward = cbm_registry_new();
    for (int i = 0; i < n; i++) {
        cbm_registry_add(forward, "dev_name", cands[i], labels[i], false);
        cbm_registry_add(backward, "dev_name", cands[n - 1 - i], labels[n - 1 - i], false);
    }

    /* A far-away caller with no imports: every candidate scores the same. */
    cbm_resolution_t f =
        cbm_registry_resolve(forward, "dev_name", "proj.kernel.irq.msi", NULL, NULL, 0);
    cbm_resolution_t b =
        cbm_registry_resolve(backward, "dev_name", "proj.kernel.irq.msi", NULL, NULL, 0);
    ASSERT_NOT_NULL(f.qualified_name);
    ASSERT_NOT_NULL(b.qualified_name);
    ASSERT_STR_EQ(f.qualified_name, "proj.include.linux.device.dev_name");
    ASSERT_STR_EQ(b.qualified_name, "proj.include.linux.device.dev_name");
    ASSERT_STR_EQ(f.strategy, "suffix_match");
    ASSERT_STR_EQ(b.strategy, "suffix_match");

    /* Equal kind: the smaller QN, from either order. */
    cbm_registry_t *lex_a = cbm_registry_new();
    cbm_registry_t *lex_b = cbm_registry_new();
    cbm_registry_add(lex_a, "sg_next", "proj.tools.virtio.scatterlist.sg_next", "Function", false);
    cbm_registry_add(lex_a, "sg_next", "proj.include.linux.scatterlist.sg_next", "Function", false);
    cbm_registry_add(lex_b, "sg_next", "proj.include.linux.scatterlist.sg_next", "Function", false);
    cbm_registry_add(lex_b, "sg_next", "proj.tools.virtio.scatterlist.sg_next", "Function", false);
    cbm_resolution_t la =
        cbm_registry_resolve(lex_a, "sg_next", "proj.drivers.scsi.arm_scsi", NULL, NULL, 0);
    cbm_resolution_t lb =
        cbm_registry_resolve(lex_b, "sg_next", "proj.drivers.scsi.arm_scsi", NULL, NULL, 0);
    ASSERT_STR_EQ(la.qualified_name, "proj.include.linux.scatterlist.sg_next");
    ASSERT_STR_EQ(lb.qualified_name, "proj.include.linux.scatterlist.sg_next");

    /* Proximity outranks the tie order: the sibling wins over a shallower stranger. */
    cbm_registry_t *proximity = cbm_registry_new();
    cbm_registry_add(proximity, "vnic_rq_free", "proj.lib.vnic_rq_free", "Function", false);
    cbm_registry_add(proximity, "vnic_rq_free", "proj.drivers.scsi.fnic.vnic_rq.vnic_rq_free",
                     "Function", false);
    cbm_resolution_t nr = cbm_registry_resolve(proximity, "vnic_rq_free",
                                               "proj.drivers.scsi.fnic.fnic_res", NULL, NULL, 0);
    ASSERT_STR_EQ(nr.qualified_name, "proj.drivers.scsi.fnic.vnic_rq.vnic_rq_free");

    cbm_registry_free(forward);
    cbm_registry_free(backward);
    cbm_registry_free(lex_a);
    cbm_registry_free(lex_b);
    cbm_registry_free(proximity);
    PASS();
}

/* A call names something callable. When same-named candidates tie, a method
 * must not lose to a property or field that merely shares its name. The
 * two QNs here have the same depth and "exposed-core" sorts first. */
TEST(registry_tie_prefers_callable_over_property) {
    cbm_registry_t *r = cbm_registry_new();
    cbm_registry_add(
        r, "where",
        "proj.exposed-core.src.main.kotlin.org.jetbrains.exposed.v1.core.AbstractQuery.where",
        "Variable", false);
    cbm_registry_add(r, "where",
                     "proj.exposed-jdbc.src.main.kotlin.org.jetbrains.exposed.v1.jdbc.Query.where",
                     "Method", false);
    /* A deeper method still beats a shallower field: kind decides before order. */
    cbm_registry_add(r, "limit", "proj.exposed-core.Table.limit", "Field", false);
    cbm_registry_add(r, "limit", "proj.exposed-jdbc.src.main.kotlin.jdbc.Query.limit", "Method",
                     false);

    const char *caller =
        "proj.exposed-tests.src.test.kotlin.org.jetbrains.exposed.v1.tests.SelectTests";
    cbm_resolution_t w = cbm_registry_resolve(r, "where", caller, NULL, NULL, 0);
    cbm_resolution_t l = cbm_registry_resolve(r, "limit", caller, NULL, NULL, 0);
    ASSERT_STR_EQ(w.qualified_name,
                  "proj.exposed-jdbc.src.main.kotlin.org.jetbrains.exposed.v1.jdbc.Query.where");
    ASSERT_STR_EQ(l.qualified_name, "proj.exposed-jdbc.src.main.kotlin.jdbc.Query.limit");
    cbm_registry_free(r);
    PASS();
}

/* Nesting depth says nothing about which same-named method a call means.
 * django: `Model.objects.filter(...)` from tests/ tied between
 * `QuerySet.filter` and the template `Library.filter`; "least nested wins"
 * picked Library (one segment shallower) for most of the ~5,600 `objects.X`
 * calls (QuerySet share 57 % -> 24 %). Equal-kind ties now fall to the QN
 * order alone, which is still a pure function of the candidate set (O9). */
TEST(registry_tie_ignores_nesting_depth) {
    cbm_registry_t *r = cbm_registry_new();
    cbm_registry_add(r, "filter", "proj.django.template.library.Library.filter", "Method", false);
    cbm_registry_add(r, "filter", "proj.django.db.models.query.QuerySet.filter", "Method", false);
    cbm_resolution_t f =
        cbm_registry_resolve(r, "filter", "proj.tests.lookup.tests", NULL, NULL, 0);
    ASSERT_STR_EQ(f.qualified_name, "proj.django.db.models.query.QuerySet.filter");
    ASSERT_STR_EQ(f.strategy, "suffix_match");
    cbm_registry_free(r);
    PASS();
}

/* .NET reference assemblies (`src/libraries/<Asm>/ref/<Asm>.cs`) declare every
 * public member of an assembly with a `throw null` body in one shallow file.
 * A call that ties between such a stub and the implementation must reach the
 * implementation: dotnet/runtime had 14.1 % of its CALLS on ref/ stubs (4.9 %
 * in v0.11.0) once ties preferred the shallower, then the smaller ("ref" <
 * "src") QN. The preference is C#'s alone: elsewhere a `ref` directory is an
 * ordinary name. */
TEST(registry_tie_prefers_csharp_implementation_over_ref_stub) {
    cbm_registry_t *r = cbm_registry_new();
    /* Shallower stub vs deeper implementation (MemoryStream). */
    cbm_registry_add_lang(
        r, "MemoryStream",
        "proj.src.libraries.System.Runtime.ref.System.Runtime.MemoryStream.MemoryStream", "Method",
        CBM_LANG_CSHARP, false);
    cbm_registry_add_lang(
        r, "MemoryStream",
        "proj.src.libraries.System.Private.CoreLib.src.System.IO.MemoryStream.MemoryStream",
        "Method", CBM_LANG_CSHARP, false);
    /* Equal depth, "ref" sorts before "src" (WithCancellation). */
    cbm_registry_add_lang(r, "WithCancellation",
                          "proj.src.libraries.System.Linq.Parallel.ref.System.Linq."
                          "ParallelEnumerable.WithCancellation",
                          "Method", CBM_LANG_CSHARP, false);
    cbm_registry_add_lang(r, "WithCancellation",
                          "proj.src.libraries.System.Linq.Parallel.src.System.Linq."
                          "ParallelEnumerable.WithCancellation",
                          "Method", CBM_LANG_CSHARP, false);
    /* Not C#: a `ref` directory gets no special treatment. */
    cbm_registry_add_lang(r, "resolve", "proj.lib.ref.Resolver.resolve", "Method", CBM_LANG_CPP,
                          false);
    cbm_registry_add_lang(r, "resolve", "proj.lib.src.Resolver.resolve", "Method", CBM_LANG_CPP,
                          false);

    const char *caller = "proj.src.libraries.System.Security.Cryptography.src.CapiHelper";
    cbm_resolution_t ms = cbm_registry_resolve(r, "MemoryStream", caller, NULL, NULL, 0);
    cbm_resolution_t wc = cbm_registry_resolve(r, "WithCancellation", caller, NULL, NULL, 0);
    cbm_resolution_t cpp = cbm_registry_resolve(r, "resolve", "proj.app.main", NULL, NULL, 0);
    ASSERT_STR_EQ(
        ms.qualified_name,
        "proj.src.libraries.System.Private.CoreLib.src.System.IO.MemoryStream.MemoryStream");
    ASSERT_STR_EQ(wc.qualified_name, "proj.src.libraries.System.Linq.Parallel.src.System.Linq."
                                     "ParallelEnumerable.WithCancellation");
    ASSERT_STR_EQ(cpp.qualified_name, "proj.lib.ref.Resolver.resolve");
    cbm_registry_free(r);
    PASS();
}

TEST(lang_resolution_compatible_families) {
    static const CBMLanguage langs[] = {CBM_LANG_C, CBM_LANG_CPP, CBM_LANG_CSHARP, CBM_LANG_RUST};
    for (int a = 0; a < 4; a++) {
        for (int b = 0; b < 4; b++) {
            /* Same language, and C with C++; across families never by name alone. */
            ASSERT_EQ(cbm_lang_resolution_compatible(langs[a], langs[b]), a == b || (a < 2 && b < 2));
        }
        /* Unknown on either side: no evidence, no filter. */
        ASSERT_TRUE(cbm_lang_resolution_compatible(CBM_LANG_COUNT, langs[a]));
        ASSERT_TRUE(cbm_lang_resolution_compatible(langs[a], CBM_LANG_COUNT));
    }
    PASS();
}

/* Resolve with the unfiltered chain, then apply the cross-language veto the
 * way pass_calls.c / pass_parallel.c do. */
static cbm_resolution_t xl_resolve(const cbm_registry_t *r, CBMLanguage lang, const char *callee,
                                   const char *module_qn) {
    cbm_resolution_t res = cbm_registry_resolve(r, callee, module_qn, NULL, NULL, 0);
    if (cbm_registry_name_guess_vetoed(r, lang, &res)) {
        res = (cbm_resolution_t){0};
    }
    return res;
}

TEST(name_guess_vetoed_across_languages) {
    cbm_registry_t *r = cbm_registry_new();
    cbm_registry_add_lang(r, "get", "proj.store.Map.get", "Method", CBM_LANG_CSHARP, false);
    cbm_registry_add_lang(r, "patch", "proj.web.Panel.patch", "Function", CBM_LANG_CPP, false);
    cbm_registry_add_lang(r, "patch", "proj.api.client.patch", "Function", CBM_LANG_CSHARP, false);
    cbm_registry_add(r, "legacy", "proj.x.legacy", "Function", false); /* unknown language */

    /* Rust `app.get`: the only "get" is C#'s -> EMPTY, not unique_name. */
    cbm_resolution_t res = xl_resolve(r, CBM_LANG_RUST, "app.get", "proj.app");
    ASSERT_TRUE(res.qualified_name == NULL || res.qualified_name[0] == '\0');
    /* C# keeps its own method. */
    res = xl_resolve(r, CBM_LANG_CSHARP, "d.get", "proj.tool");
    ASSERT_STR_EQ(res.qualified_name, "proj.store.Map.get");
    ASSERT_STR_EQ(res.strategy, "unique_name");
    /* Two same-named candidates: the chain still picks by import distance;
     * the answer stands only for a caller that can call the winner. */
    res = xl_resolve(r, CBM_LANG_CSHARP, "patch", "proj.api.x");
    ASSERT_STR_EQ(res.qualified_name, "proj.api.client.patch");
    ASSERT_STR_EQ(res.strategy, "suffix_match");
    res = xl_resolve(r, CBM_LANG_C, "patch", "proj.api.x");
    ASSERT_TRUE(res.qualified_name == NULL || res.qualified_name[0] == '\0');
    res = xl_resolve(r, CBM_LANG_C, "patch", "proj.web.ui"); /* C may call C++ */
    ASSERT_STR_EQ(res.qualified_name, "proj.web.Panel.patch");
    /* Unknown-language entries and an unknown caller are never vetoed. */
    res = xl_resolve(r, CBM_LANG_RUST, "legacy", "proj.rs");
    ASSERT_STR_EQ(res.qualified_name, "proj.x.legacy");
    res = xl_resolve(r, CBM_LANG_COUNT, "app.get", "proj.app");
    ASSERT_STR_EQ(res.qualified_name, "proj.store.Map.get");

    /* Evidence-backed strategies are never vetoed, whatever the language. */
    cbm_resolution_t imp = {.qualified_name = "proj.store.Map.get",
                            .strategy = "import_map",
                            .confidence = 0.95,
                            .candidate_count = 1};
    ASSERT_FALSE(cbm_registry_name_guess_vetoed(r, CBM_LANG_RUST, &imp));
    imp.strategy = "lsp_generic_method";
    ASSERT_FALSE(cbm_registry_name_guess_vetoed(r, CBM_LANG_RUST, &imp));
    /* The parallel field-type hint re-picks language-blind: vetoed too. */
    imp.strategy = "field_type_hint";
    ASSERT_TRUE(cbm_registry_name_guess_vetoed(r, CBM_LANG_RUST, &imp));
    ASSERT_FALSE(cbm_registry_name_guess_vetoed(r, CBM_LANG_CSHARP, &imp));
    cbm_registry_free(r);
    PASS();
}

/* tests/cov.c and tests/cov.rs share the module QN proj.tests.cov (module QNs
 * drop the extension): a same_module answer across languages is that
 * collision, not evidence. Within the caller's language it stands. */
TEST(same_module_vetoed_across_languages) {
    cbm_registry_t *r = cbm_registry_new();
    cbm_registry_add_lang(r, "reducer_worker", "proj.tests.cov.reducer_worker", "Function",
                          CBM_LANG_RUST, false);
    cbm_registry_add_lang(r, "reducer_worker", "proj.other.reducer_worker", "Function",
                          CBM_LANG_RUST, false);
    cbm_registry_add_lang(r, "stat_child", "proj.tests.cov.stat_child", "Function", CBM_LANG_C,
                          false);

    cbm_resolution_t res =
        cbm_registry_resolve(r, "reducer_worker", "proj.tests.cov", NULL, NULL, 0);
    ASSERT_STR_EQ(res.strategy, "same_module");
    ASSERT_TRUE(cbm_registry_name_guess_vetoed(r, CBM_LANG_C, &res));
    ASSERT_FALSE(cbm_registry_name_guess_vetoed(r, CBM_LANG_RUST, &res));

    res = cbm_registry_resolve(r, "stat_child", "proj.tests.cov", NULL, NULL, 0);
    ASSERT_STR_EQ(res.qualified_name, "proj.tests.cov.stat_child");
    ASSERT_FALSE(cbm_registry_name_guess_vetoed(r, CBM_LANG_C, &res));
    cbm_registry_free(r);
    PASS();
}

TEST(cross_language_suffix_match_drops_rust_vs_csharp) {
    /* #725: two same-named symbols in different languages. suffix_match is the
     * strategy that collapses them; unique_name is #1572 and must stay. */
    static const char *const cs = "web/src/pages/Editor.cs";
    ASSERT_TRUE(cbm_suppress_cross_language_suffix_match(CBM_LANG_RUST, cs, "suffix_match"));
    ASSERT_TRUE(
        cbm_suppress_cross_language_suffix_match(CBM_LANG_CSHARP, "store.rs", "suffix_match"));
    ASSERT_TRUE(cbm_suppress_cross_language_suffix_match(CBM_LANG_C, "cli/main.rs", "suffix_match"));
    ASSERT_FALSE(cbm_suppress_cross_language_suffix_match(CBM_LANG_RUST, "store.rs", "suffix_match"));
    ASSERT_FALSE(cbm_suppress_cross_language_suffix_match(CBM_LANG_RUST, cs, "unique_name"));
    ASSERT_FALSE(cbm_suppress_cross_language_suffix_match(CBM_LANG_RUST, cs, "same_module"));
    ASSERT_FALSE(cbm_suppress_cross_language_suffix_match(CBM_LANG_RUST, cs, "import_map"));
    ASSERT_FALSE(cbm_suppress_cross_language_suffix_match(CBM_LANG_RUST, NULL, "suffix_match"));
    ASSERT_FALSE(
        cbm_suppress_cross_language_suffix_match(CBM_LANG_COUNT, "store.rs", "suffix_match"));
    PASS();
}

TEST(cross_language_ref_drops_rust_vs_c) {
    /* #1928: the USAGE/WRITES/READS analog of #725. Reference edges carry no
     * import-closure evidence, so EVERY registry strategy is a bare-name
     * guess and no strategy-level carve-out applies — the predicate takes no
     * strategy at all. */
    ASSERT_TRUE(cbm_suppress_cross_language_ref(CBM_LANG_RUST, "bpf/probe.c"));
    ASSERT_TRUE(cbm_suppress_cross_language_ref(CBM_LANG_RUST, "driver/mock.hpp"));
    ASSERT_TRUE(cbm_suppress_cross_language_ref(CBM_LANG_C, "pkg/events/event.rs"));
    ASSERT_TRUE(cbm_suppress_cross_language_ref(CBM_LANG_CSHARP, "web/src/pages/editor.rs"));
    /* Same language → keep. */
    ASSERT_FALSE(cbm_suppress_cross_language_ref(CBM_LANG_RUST, "pkg/state/state.rs"));
    /* C and C++ are one family: .h maps to CBM_LANG_CPP, and a .c file
     * referencing its own header's declarations is not a boundary. */
    ASSERT_FALSE(cbm_suppress_cross_language_ref(CBM_LANG_C, "bpf/probe.h"));
    ASSERT_FALSE(cbm_suppress_cross_language_ref(CBM_LANG_CPP, "driver/compat.c"));
    /* …but Rust into a header is still a boundary. */
    ASSERT_TRUE(cbm_suppress_cross_language_ref(CBM_LANG_RUST, "bpf/probe.h"));
    /* Unknown caller/target language or no path → nothing to judge → keep. */
    ASSERT_FALSE(cbm_suppress_cross_language_ref(CBM_LANG_COUNT, "store.rs"));
    ASSERT_FALSE(cbm_suppress_cross_language_ref(CBM_LANG_RUST, NULL));
    ASSERT_FALSE(cbm_suppress_cross_language_ref(CBM_LANG_RUST, ""));
    ASSERT_FALSE(cbm_suppress_cross_language_ref(CBM_LANG_RUST, "Makefile.inc.unknownext"));
    PASS();
}

TEST(c_bare_ref_never_binds_field) {
    /* #2666: a C struct member is named only as the member half of `a.b`,
     * `a->b` or a designator `.b` (field_identifier → is_member_access). A
     * bare C identifier — a macro argument like RUN_SELECTED_SUITE(mcp) — is
     * never one, so it must not bind a same-named Field. */
    ASSERT_TRUE(cbm_suppress_bare_field_ref(CBM_LANG_C, false, "Field"));
    /* The member half still binds (through the C owner rows upstream). */
    ASSERT_FALSE(cbm_suppress_bare_field_ref(CBM_LANG_C, true, "Field"));
    /* A bare C name keeps binding globals, functions and types. */
    ASSERT_FALSE(cbm_suppress_bare_field_ref(CBM_LANG_C, false, "Variable"));
    ASSERT_FALSE(cbm_suppress_bare_field_ref(CBM_LANG_C, false, "Function"));
    ASSERT_FALSE(cbm_suppress_bare_field_ref(CBM_LANG_C, false, "Type"));
    /* C++ (and every `.h`, parsed as C++): a method body names its own
     * members bare, so the bind is kept. */
    ASSERT_FALSE(cbm_suppress_bare_field_ref(CBM_LANG_CPP, false, "Field"));
    /* C# too (cp_reads_writes_cs_static_field pins the shape). */
    ASSERT_FALSE(cbm_suppress_bare_field_ref(CBM_LANG_CSHARP, false, "Field"));
    /* Degenerate input: nothing to judge. */
    ASSERT_FALSE(cbm_suppress_bare_field_ref(CBM_LANG_C, false, NULL));
    PASS();
}

TEST(c_bare_call_does_not_weigh_field_namesakes) {
    /* 2026-10-13 kernel audit: a struct member named like a header function
     * made the bare name two candidates, the answer a suffix_match, and the
     * #725 guard (.h is C++) refused it -- `put_page(page)` 345 -> 9 callers.
     * A bare C call never names a member, so its Field namesakes do not
     * compete: the function is the unique name it was in v0.11.0. */
    cbm_registry_t *r = cbm_registry_new();
    cbm_registry_add_lang(r, "put_page", "proj.include.linux.mm.put_page", "Function", CBM_LANG_CPP,
                          false);
    cbm_registry_add_lang(r, "put_page",
                          "proj.arch.arm64.include.asm.kvm_pgtable.kvm_pgtable_mm_ops.put_page",
                          "Field", CBM_LANG_CPP, false);
    const char *mod = "proj.arch.arm64.kernel.elfcore";
    cbm_resolution_t res =
        cbm_registry_resolve_call_lang(r, "put_page", mod, NULL, NULL, 0, CBM_LANG_C);
    ASSERT_STR_EQ(res.qualified_name, "proj.include.linux.mm.put_page");
    ASSERT_STR_EQ(res.strategy, "unique_name");
    /* The reference resolver and C++ (which reaches its own members bare) still
     * weigh the member: two candidates. */
    res = cbm_registry_resolve_lang(r, "put_page", mod, NULL, NULL, 0, CBM_LANG_C);
    ASSERT_STR_EQ(res.strategy, "suffix_match");
    res = cbm_registry_resolve_call_lang(r, "put_page", mod, NULL, NULL, 0, CBM_LANG_CPP);
    ASSERT_STR_EQ(res.strategy, "suffix_match");
    /* A name only members carry is no bare C call target at all -- neither a
     * struct member nor a C++ method: redis's libc `read()` became the unique
     * name of a Qt adapter's `read` Method once only Fields were set aside. */
    cbm_registry_add_lang(r, "on_close", "proj.net.sock.sock_ops.on_close", "Field", CBM_LANG_C,
                          false);
    res = cbm_registry_resolve_call_lang(r, "on_close", mod, NULL, NULL, 0, CBM_LANG_C);
    ASSERT_TRUE(res.qualified_name == NULL || res.qualified_name[0] == '\0');
    cbm_registry_add_lang(r, "read", "proj.deps.hiredis.adapters.qt.RedisQtAdapter.read", "Method",
                          CBM_LANG_CPP, false);
    cbm_registry_add_lang(r, "read", "proj.src.connection.ConnectionType.read", "Field", CBM_LANG_C,
                          false);
    res = cbm_registry_resolve_call_lang(r, "read", mod, NULL, NULL, 0, CBM_LANG_C);
    ASSERT_TRUE(res.qualified_name == NULL || res.qualified_name[0] == '\0');
    /* C++ still reaches the method by name. */
    res = cbm_registry_resolve_call_lang(r, "read", mod, NULL, NULL, 0, CBM_LANG_CPP);
    ASSERT_TRUE(res.qualified_name && res.qualified_name[0] != '\0');
    cbm_registry_free(r);
    PASS();
}

static bool gate_bound(const cbm_resolution_t *res, const char *qn) {
    return res->qualified_name && strcmp(res->qualified_name, qn) == 0;
}

static bool gate_empty(const cbm_resolution_t *res) {
    return !res->qualified_name || res->qualified_name[0] == '\0';
}

/* The receiver gate at the name-only CALLS exits judges a member call whose
 * receiver is a value (`tp.topic`): it binds only on evidence that the call
 * means the candidate, and is refused otherwise -- a veto, never a re-pick.
 * The evidence rules are shown on C#, where unique_name binds are judged too. */
TEST(registry_receiver_gate_judges_value_receivers) {
    cbm_registry_t *r = cbm_registry_new();
    const char *mod = "proj.streams.src.main.java.org.acme.streams";
    const char *topic = "proj.clients.src.main.java.org.acme.clients.consumer.ConsumerRecord.topic";
    const char *clean = "proj.core.src.main.java.org.acme.log.LogCleanerManager.cleaningState";
    const char *with = "proj.clients.src.main.java.org.acme.clients.RaftContext.Builder.withVoters";
    const char *set_name = "proj.core.src.main.java.org.acme.log.Logger.setName";
    const char *parts = "proj.streams.src.main.java.org.acme.streams.TopicInfo.numPartitions";
    const char *guard = "proj.src.shipping.src.telemetry_conf.OtelGuard.shutdown";
    cbm_registry_add_lang(r, "topic", topic, "Method", CBM_LANG_CSHARP, false);
    cbm_registry_add_lang(r, "cleaningState", clean, "Method", CBM_LANG_CSHARP, false);
    cbm_registry_add_lang(r, "withVoters", with, "Method", CBM_LANG_CSHARP, false);
    cbm_registry_add_lang(r, "setName", set_name, "Method", CBM_LANG_CSHARP, false);
    cbm_registry_add_lang(r, "numPartitions", parts, "Method", CBM_LANG_CSHARP, false);
    cbm_registry_add_lang(r, "shutdown", guard, "Method", CBM_LANG_CPP, false);
    const CBMLanguage cs = CBM_LANG_CSHARP;

    /* Nothing ties `tp` to ConsumerRecord: refused on the CALLS path, while
     * every other resolve keeps its answer. */
    cbm_resolution_t res = cbm_registry_resolve_call_lang(r, "tp.topic", mod, NULL, NULL, 0, cs);
    ASSERT_TRUE(gate_empty(&res));
    res = cbm_registry_resolve_lang(r, "tp.topic", mod, NULL, NULL, 0, cs);
    ASSERT_TRUE(gate_bound(&res, topic));
    /* The file imports the candidate's class: bound. */
    const char *vals[] = {"proj.clients.src.main.java.org.acme.clients.consumer.ConsumerRecord"};
    const char *keys[] = {"ConsumerRecord"};
    res = cbm_registry_resolve_call_lang(r, "tp.topic", mod, keys, vals, 1, cs);
    ASSERT_TRUE(gate_bound(&res, topic));
    /* Self receivers are not unknown, protobuf's `this_` included. */
    res = cbm_registry_resolve_call_lang(r, "this.topic", mod, NULL, NULL, 0, cs);
    ASSERT_TRUE(gate_bound(&res, topic));
    res = cbm_registry_resolve_call_lang(r, "this_.topic", mod, NULL, NULL, 0, CBM_LANG_CPP);
    ASSERT_TRUE(gate_bound(&res, topic));
    res =
        cbm_registry_resolve_call_lang(r, "self.items.topic", mod, NULL, NULL, 0, CBM_LANG_RUST);
    ASSERT_TRUE(gate_bound(&res, topic));

    /* A receiver named after the owner type, compared word by word: one name's
     * words ending the other's, snake_case and a `$` sigil included. */
    res = cbm_registry_resolve_call_lang(r, "cleanerManager.cleaningState", mod, NULL, NULL, 0, cs);
    ASSERT_TRUE(gate_bound(&res, clean));
    res = cbm_registry_resolve_call_lang(r, "spyLogCleanerManager2.cleaningState", mod, NULL, NULL,
                                         0, cs);
    ASSERT_TRUE(gate_bound(&res, clean));
    res =
        cbm_registry_resolve_call_lang(r, "anotherManagerX.cleaningState", mod, NULL, NULL, 0, cs);
    ASSERT_TRUE(gate_empty(&res));
    res = cbm_registry_resolve_call_lang(r, "verify(cleanerManager).cleaningState", mod, NULL, NULL,
                                         0, cs);
    ASSERT_TRUE(gate_bound(&res, clean));
    res = cbm_registry_resolve_call_lang(r, "otel_guard.shutdown", "proj.src.shipping.src.main",
                                         NULL, NULL, 0, CBM_LANG_CPP);
    ASSERT_TRUE(gate_bound(&res, guard));
    res = cbm_registry_resolve_call_lang(r, "$logger.setName", mod, NULL, NULL, 0, cs);
    ASSERT_TRUE(gate_bound(&res, set_name));
    /* A constructor root names its type. */
    res = cbm_registry_resolve_call_lang(r, "new RaftContext.Builder(voters, 1).withVoters", mod,
                                         NULL, NULL, 0, cs);
    ASSERT_TRUE(gate_bound(&res, with));
    res = cbm_registry_resolve_call_lang(r, "new External().setName", mod, NULL, NULL, 0, cs);
    ASSERT_TRUE(gate_empty(&res));
    /* A candidate in the caller's own module. */
    res = cbm_registry_resolve_call_lang(r, "topic.numPartitions", mod, NULL, NULL, 0, cs);
    ASSERT_TRUE(gate_bound(&res, parts));

    /* C++ (and C): a member call landing on a struct member is decided by the C
     * member resolver from the object's type. */
    const char *c_mod = "proj.src.redis";
    cbm_registry_add_lang(r, "mallocFn", "proj.deps.hiredis.alloc.hiredisAllocFuncs.mallocFn",
                          "Field", CBM_LANG_CPP, false);
    res = cbm_registry_resolve_call_lang(r, "hiredisAllocFns.mallocFn", c_mod, NULL, NULL, 0,
                                         CBM_LANG_CPP);
    ASSERT_TRUE(gate_bound(&res, "proj.deps.hiredis.alloc.hiredisAllocFuncs.mallocFn"));
    /* C++: a candidate whose owner type the caller's own file declares (a class
     * re-declared above `Widget w(n); w.get_id()`); refused from a file that
     * declares no Widget. */
    const char *get_id = "proj.src.widget.Widget.get_id";
    cbm_registry_add_lang(r, "get_id", get_id, "Method", CBM_LANG_CPP, false);
    cbm_registry_add_lang(r, "Widget", "proj.src.main.Widget", "Class", CBM_LANG_CPP, false);
    res =
        cbm_registry_resolve_call_lang(r, "w.get_id", "proj.src.main", NULL, NULL, 0, CBM_LANG_CPP);
    ASSERT_TRUE(gate_bound(&res, get_id));
    res = cbm_registry_resolve_call_lang(r, "w.get_id", "proj.src.other", NULL, NULL, 0,
                                         CBM_LANG_CPP);
    ASSERT_TRUE(gate_empty(&res));
    cbm_registry_free(r);
    PASS();
}

/* The gate runs by measured language (an allowlist). Whole for C++ and C#: a
 * unique_name bind is judged too. Suffix-only for Rust: it keeps its
 * unique_name binds and only a suffix_match pick is judged. Off for C. */
TEST(registry_receiver_gate_runs_by_measured_language) {
    cbm_registry_t *r = cbm_registry_new();
    const char *mod = "proj.streams.src.org.acme.streams";
    const char *consumer = "proj.clients.src.org.acme.clients.consumer.ConsumerRecord.topic";
    const char *producer = "proj.clients.src.org.acme.clients.producer.ProducerRecord.topic";
    static const CBMLanguage full[] = {CBM_LANG_CPP, CBM_LANG_CSHARP};
    static const CBMLanguage judged[] = {CBM_LANG_CPP, CBM_LANG_CSHARP, CBM_LANG_RUST};
    cbm_registry_add_lang(r, "topic", consumer, "Method", CBM_LANG_CSHARP, false);
    /* One definition of the name: refused only where the gate is whole. */
    cbm_resolution_t res;
    for (size_t i = 0; i < sizeof(full) / sizeof(full[0]); i++) {
        res = cbm_registry_resolve_call_lang(r, "tp.topic", mod, NULL, NULL, 0, full[i]);
        ASSERT_TRUE(gate_empty(&res));
    }
    res = cbm_registry_resolve_call_lang(r, "tp.topic", mod, NULL, NULL, 0, CBM_LANG_RUST);
    ASSERT_TRUE(gate_bound(&res, consumer));
    res = cbm_registry_resolve_call_lang(r, "tp.topic", mod, NULL, NULL, 0, CBM_LANG_C);
    ASSERT_TRUE(gate_bound(&res, consumer));
    /* Two: the proximity pick between them is refused where the gate runs,
     * unless the receiver names its owner; C keeps its pick. */
    cbm_registry_add_lang(r, "topic", producer, "Method", CBM_LANG_CSHARP, false);
    for (size_t i = 0; i < sizeof(judged) / sizeof(judged[0]); i++) {
        res = cbm_registry_resolve_call_lang(r, "tp.topic", mod, NULL, NULL, 0, judged[i]);
        ASSERT_TRUE(gate_empty(&res));
        res = cbm_registry_resolve_call_lang(r, "consumerRecord.topic", mod, NULL, NULL, 0,
                                             judged[i]);
        ASSERT_TRUE(gate_bound(&res, consumer));
    }
    res = cbm_registry_resolve_call_lang(r, "tp.topic", mod, NULL, NULL, 0, CBM_LANG_C);
    ASSERT_TRUE(gate_bound(&res, consumer));
    cbm_registry_free(r);
    PASS();
}

/* A chain rooted in a TYPE (`Future.exception`) in a file with imports: no
 * candidate is import-reachable, so the fallback ranks every candidate -- a
 * name-only guess that passes the same type check as the other exits. */
TEST(registry_receiver_gate_judges_type_roots_at_import_fallback) {
    static const CBMLanguage judged[] = {CBM_LANG_CPP, CBM_LANG_CSHARP, CBM_LANG_RUST};
    const char *mod = "proj.core.src.service";
    const char *vals[] = {"proj.core.src.Stack"};
    const char *keys[] = {"Stack"};
    for (size_t i = 0; i < sizeof(judged) / sizeof(judged[0]); i++) {
        cbm_registry_t *r = cbm_registry_new();
        cbm_registry_add_lang(r, "exception",
                              "proj.thrift.src.MultiplexedService.MultiplexedFinagleService.exception",
                              "Method", judged[i], false);
        cbm_registry_add_lang(r, "exception", "proj.mux.src.Message.exception", "Method", judged[i],
                              false);
        cbm_resolution_t res =
            cbm_registry_resolve_call_lang(r, "Future.exception", mod, keys, vals, 1, judged[i]);
        ASSERT_TRUE(gate_empty(&res));
        /* The reference resolver keeps its answer. */
        res = cbm_registry_resolve_lang(r, "Future.exception", mod, keys, vals, 1, judged[i]);
        ASSERT_FALSE(gate_empty(&res));
        cbm_registry_free(r);
    }
    PASS();
}

TEST(call_onto_field_follows_language_and_shape) {
    /* A call the registry resolved onto a Field node. */
    /* Another language: only the spelling connects them. */
    ASSERT_EQ(cbm_call_onto_field_policy(CBM_LANG_CSHARP, "command", "Field", "src/probe.h", NULL,
                                         NULL),
              CBM_FIELD_CALL_DROP);
    ASSERT_EQ(cbm_call_onto_field_policy(CBM_LANG_RUST, "sorted", "Field", "src/pool.c", NULL,
                                         NULL),
              CBM_FIELD_CALL_DROP);
    /* A bare C call is never a struct member. */
    ASSERT_EQ(cbm_call_onto_field_policy(CBM_LANG_C, "socket", "Field", "tests/t.c", NULL, NULL),
              CBM_FIELD_CALL_DROP);
    /* A C member call is decided by its object's type, in a .c or a .h. */
    ASSERT_EQ(cbm_call_onto_field_policy(CBM_LANG_C, "cb.close", "Field", "src/cb.h", NULL, NULL),
              CBM_FIELD_CALL_BY_OWNER);
    ASSERT_EQ(cbm_call_onto_field_policy(CBM_LANG_C, "w->svc->app.cancel", "Field", "src/a.c",
                                         NULL, NULL),
              CBM_FIELD_CALL_BY_OWNER);
    /* C++ reaches its own members bare, so a bare call keeps its resolution;
     * a member call is typed like C's (`text.size()` is not some struct's
     * `size` member). */
    ASSERT_EQ(cbm_call_onto_field_policy(CBM_LANG_CPP, "handler", "Field", "src/a.h",
                                         "p.src.a.Box.run", "p.src.a.Box.handler"),
              CBM_FIELD_CALL_KEEP);
    ASSERT_EQ(cbm_call_onto_field_policy(CBM_LANG_CPP, "handler", "Field", "src/a.h",
                                         "p.src.b.main", "p.src.a.Box.handler"),
              CBM_FIELD_CALL_DROP);
    ASSERT_EQ(cbm_call_onto_field_policy(CBM_LANG_CPP, "Box::handler", "Field", "src/a.h",
                                         "p.src.b.main", "p.src.a.Box.handler"),
              CBM_FIELD_CALL_KEEP);
    ASSERT_EQ(cbm_call_onto_field_policy(CBM_LANG_CPP, "std::string", "Field", "src/a.h",
                                         "p.src.b.main", "p.src.a.Literal.string"),
              CBM_FIELD_CALL_DROP);
    ASSERT_EQ(cbm_call_onto_field_policy(CBM_LANG_CPP, "text.size", "Field", "src/a.h",
                                         "p.src.b.main", "p.src.a.Box.size"),
              CBM_FIELD_CALL_BY_OWNER);
    /* The same language as the Field keeps its resolution too. */
    ASSERT_EQ(cbm_call_onto_field_policy(CBM_LANG_RUST, "s.fn", "Field", "pkg/s.rs", NULL, NULL),
              CBM_FIELD_CALL_KEEP);
    /* Not a Field target: not this rule's business. */
    ASSERT_EQ(cbm_call_onto_field_policy(CBM_LANG_RUST, "main", "Function", "src/main.c", NULL,
                                         NULL),
              CBM_FIELD_CALL_KEEP);
    ASSERT_EQ(cbm_call_onto_field_policy(CBM_LANG_C, "socket", NULL, "tests/t.c", NULL, NULL),
              CBM_FIELD_CALL_KEEP);
    PASS();
}

TEST(c_arrow_member_call_is_c_family_and_arrow_only) {
    /* The registry returns nothing for an arrow callee; these are the calls
     * the resolvers then hand to the object's type. */
    ASSERT_TRUE(cbm_c_arrow_member_call(CBM_LANG_C, "o->open"));
    ASSERT_TRUE(cbm_c_arrow_member_call(CBM_LANG_C, "d->ops->shut"));
    ASSERT_TRUE(cbm_c_arrow_member_call(CBM_LANG_CPP, "self->hook"));
    /* A dot call resolves through the registry and its Field policy. */
    ASSERT_FALSE(cbm_c_arrow_member_call(CBM_LANG_C, "cb.close"));
    ASSERT_FALSE(cbm_c_arrow_member_call(CBM_LANG_C, "socket"));
    ASSERT_FALSE(cbm_c_arrow_member_call(CBM_LANG_C, NULL));
    /* Not a C-family caller: not this rule. */
    ASSERT_FALSE(cbm_c_arrow_member_call(CBM_LANG_RUST, "o->open"));
    PASS();
}

TEST(unique_field_qn_needs_exactly_one_field_of_that_name) {
    /* What an untyped C member access may still bind: a name exactly one
     * Field carries. Two Fields would be a choice; a function or variable of
     * the same name is not a candidate for a member at all. */
    cbm_registry_t *r = cbm_registry_new();
    ASSERT_NOT_NULL(r);
    cbm_registry_add(r, "only_here", "proj.a.Alpha.only_here", "Field", false);
    cbm_registry_add(r, "count", "proj.a.Alpha.count", "Field", false);
    cbm_registry_add(r, "count", "proj.b.Beta.count", "Field", false);
    cbm_registry_add(r, "close", "proj.cb.Callbacks.close", "Field", false);
    cbm_registry_add(r, "close", "proj.io.close", "Function", false);
    cbm_registry_add(r, "lonely_fn", "proj.io.lonely_fn", "Function", false);

    const char *only = cbm_registry_unique_field_qn(r, "only_here");
    ASSERT_NOT_NULL(only);
    ASSERT_STR_EQ(only, "proj.a.Alpha.only_here");
    /* Two fields share the name: no pick. */
    ASSERT_NULL(cbm_registry_unique_field_qn(r, "count"));
    /* One field and one function share the name: the function is not a
     * candidate for a member, so the field is still the only one. */
    const char *member = cbm_registry_unique_field_qn(r, "close");
    ASSERT_NOT_NULL(member);
    ASSERT_STR_EQ(member, "proj.cb.Callbacks.close");
    /* Unique, but not a field. */
    ASSERT_NULL(cbm_registry_unique_field_qn(r, "lonely_fn"));
    /* Unknown name and degenerate input. */
    ASSERT_NULL(cbm_registry_unique_field_qn(r, "absent"));
    ASSERT_NULL(cbm_registry_unique_field_qn(r, NULL));
    ASSERT_NULL(cbm_registry_unique_field_qn(NULL, "count"));
    cbm_registry_free(r);
    PASS();
}

TEST(c_member_access_binds_by_owner_only) {
    /* The member half of a C `a.b` / `a->b` means nothing without the type of
     * `a`: it binds through the C LSP's field-owner rows and never through a
     * bare-name lookup. The selector shape arrives as is_member_access. */
    ASSERT_TRUE(cbm_c_member_binds_by_owner(true, true));
    /* A bare C identifier keeps the ordinary resolution. */
    ASSERT_FALSE(cbm_c_member_binds_by_owner(true, false));
    /* Other languages keep theirs: a C++ method body reaches its own members
     * without a selector. */
    ASSERT_FALSE(cbm_c_member_binds_by_owner(false, true));
    ASSERT_FALSE(cbm_c_member_binds_by_owner(false, false));
    PASS();
}

TEST(c_member_rule_covers_c_files_and_every_dot_h) {
    ASSERT_TRUE(cbm_c_member_rule_file(CBM_LANG_C, "src/a.c"));
    ASSERT_TRUE(cbm_c_member_rule_file(CBM_LANG_C, NULL));
    /* A header is classified C++ whatever it holds; its inline functions
     * access members like the .c files that include it. */
    ASSERT_TRUE(cbm_c_member_rule_file(CBM_LANG_CPP, "include/linux/list.h"));
    /* Other C++ files keep their own resolution. */
    ASSERT_FALSE(cbm_c_member_rule_file(CBM_LANG_CPP, "src/widget.cpp"));
    ASSERT_FALSE(cbm_c_member_rule_file(CBM_LANG_CPP, "src/widget.hpp"));
    ASSERT_FALSE(cbm_c_member_rule_file(CBM_LANG_CPP, "src/match.hh"));
    ASSERT_FALSE(cbm_c_member_rule_file(CBM_LANG_CPP, ".h"));
    ASSERT_FALSE(cbm_c_member_rule_file(CBM_LANG_CPP, NULL));
    /* No other language, whatever the file is called. */
    ASSERT_FALSE(cbm_c_member_rule_file(CBM_LANG_CSHARP, "ui/View.h"));
    ASSERT_FALSE(cbm_c_member_rule_file(CBM_LANG_RUST, "pkg/a.rs"));
    PASS();
}

TEST(external_import_shadow_drops_package_bound_bare_call) {
    /* #1355: `import { eq, sql } from "drizzle-orm"` binds both names to a
     * package outside the indexed tree, so no import-map key exists for them and
     * a project-wide same-name guess is a fabricated edge. */
    CBMImport imports[] = {
        {.local_name = "eq", .module_path = "drizzle-orm"},
        {.local_name = "sql", .module_path = "drizzle-orm"},
        {.local_name = "users", .module_path = "./schema"},
    };
    CBMImportArray arr = {.items = imports, .count = 3, .cap = 3};
    /* Only the relative import materialized an IMPORTS edge. */
    const char *keys[] = {"users"};

    ASSERT_TRUE(
        cbm_suppress_external_import_shadow("eq", "unique_name", &arr, keys, 1, NULL, NULL));
    ASSERT_TRUE(
        cbm_suppress_external_import_shadow("sql", "unique_name", &arr, keys, 1, NULL, NULL));
    ASSERT_TRUE(
        cbm_suppress_external_import_shadow("eq", "suffix_match", &arr, keys, 1, NULL, NULL));
    ASSERT_TRUE(
        cbm_suppress_external_import_shadow("eq", "field_type_hint", &arr, keys, 1, NULL, NULL));
    ASSERT_TRUE(cbm_suppress_external_import_shadow("eq", "fuzzy", &arr, keys, 1, NULL, NULL));
    /* A file whose imports all failed to materialize is still covered: the
     * evidence is the import statement, not the map. */
    ASSERT_TRUE(
        cbm_suppress_external_import_shadow("eq", "unique_name", &arr, NULL, 0, NULL, NULL));
    PASS();
}

TEST(external_import_shadow_keeps_everything_else) {
    /* Negative space: every input that is NOT "bare call bound to a package
     * import the graph could not resolve" must keep its edge. */
    CBMImport imports[] = {
        {.local_name = "eq", .module_path = "drizzle-orm"},
        {.local_name = "normalize", .module_path = "./text-utils"},
        {.local_name = "getRootContainer", .module_path = "@repo/shared"},
    };
    CBMImportArray arr = {.items = imports, .count = 3, .cap = 3};
    /* The relative import and the workspace package both materialized. */
    const char *keys[] = {"normalize", "getRootContainer"};
    const int nkeys = 2;

    /* Import-/receiver-/module-aware strategies are never this guard's business. */
    ASSERT_FALSE(
        cbm_suppress_external_import_shadow("eq", "import_map", &arr, keys, nkeys, NULL, NULL));
    ASSERT_FALSE(cbm_suppress_external_import_shadow("eq", "import_map_suffix", &arr, keys, nkeys,
                                                     NULL, NULL));
    ASSERT_FALSE(
        cbm_suppress_external_import_shadow("eq", "same_module", &arr, keys, nkeys, NULL, NULL));
    ASSERT_FALSE(cbm_suppress_external_import_shadow("eq", "qualified_suffix", &arr, keys, nkeys,
                                                     NULL, NULL));
    ASSERT_FALSE(
        cbm_suppress_external_import_shadow("eq", "lsp_ts_import", &arr, keys, nkeys, NULL, NULL));
    ASSERT_FALSE(
        cbm_suppress_external_import_shadow("eq", "lsp_ts_method", &arr, keys, nkeys, NULL, NULL));
    ASSERT_FALSE(cbm_suppress_external_import_shadow("eq", "service_pattern", &arr, keys, nkeys,
                                                     NULL, NULL));
    /* A relative specifier names a path inside the tree — a missing IMPORTS edge
     * there is an in-project gap, not an external binding. */
    ASSERT_FALSE(cbm_suppress_external_import_shadow("normalize", "unique_name", &arr, keys, nkeys,
                                                     NULL, NULL));
    ASSERT_FALSE(
        cbm_suppress_external_import_shadow("normalize", "unique_name", &arr, NULL, 0, NULL, NULL));
    /* A package the import map DOES bind resolved in-graph (workspace package). */
    ASSERT_FALSE(cbm_suppress_external_import_shadow("getRootContainer", "unique_name", &arr, keys,
                                                     nkeys, NULL, NULL));
    /* A name the file never imports (called with no import at all). */
    ASSERT_FALSE(cbm_suppress_external_import_shadow("helper", "unique_name", &arr, keys, nkeys,
                                                     NULL, NULL));
    /* Member and package/namespace-qualified callees belong to the
     * receiver-aware guards, not to this one. */
    ASSERT_FALSE(cbm_suppress_external_import_shadow("eq.apply", "unique_name", &arr, keys, nkeys,
                                                     NULL, NULL));
    ASSERT_FALSE(cbm_suppress_external_import_shadow("eq::apply", "unique_name", &arr, keys, nkeys,
                                                     NULL, NULL));
    /* Empty / absent inputs. */
    ASSERT_FALSE(cbm_suppress_external_import_shadow("eq", NULL, &arr, keys, nkeys, NULL, NULL));
    ASSERT_FALSE(cbm_suppress_external_import_shadow("eq", "", &arr, keys, nkeys, NULL, NULL));
    ASSERT_FALSE(
        cbm_suppress_external_import_shadow(NULL, "unique_name", &arr, keys, nkeys, NULL, NULL));
    ASSERT_FALSE(
        cbm_suppress_external_import_shadow("", "unique_name", &arr, keys, nkeys, NULL, NULL));
    ASSERT_FALSE(
        cbm_suppress_external_import_shadow("eq", "unique_name", NULL, keys, nkeys, NULL, NULL));
    PASS();
}

TEST(external_import_shadow_relative_binding_wins_the_tie) {
    /* A name imported from BOTH a package and a relative path keeps its edge,
     * and does so independently of the order the imports were extracted in —
     * the relative binding is an explicit tie-break, not an emergent property
     * of iteration order. */
    CBMImport pkg_first[] = {
        {.local_name = "eq", .module_path = "drizzle-orm"},
        {.local_name = "eq", .module_path = "./text-utils"},
    };
    CBMImport rel_first[] = {
        {.local_name = "eq", .module_path = "./text-utils"},
        {.local_name = "eq", .module_path = "drizzle-orm"},
    };
    CBMImportArray a = {.items = pkg_first, .count = 2, .cap = 2};
    CBMImportArray b = {.items = rel_first, .count = 2, .cap = 2};
    ASSERT_FALSE(cbm_suppress_external_import_shadow("eq", "unique_name", &a, NULL, 0, NULL, NULL));
    ASSERT_FALSE(cbm_suppress_external_import_shadow("eq", "unique_name", &b, NULL, 0, NULL, NULL));
    PASS();
}

TEST(external_import_shadow_windows_relative_specifier_kept) {
    /* #1355 follow-up: a Windows-style specifier —
     * drive-letter absolute (`C:\...` / `C:/...`) or UNC share (`\\server\...`)
     * — names a path inside the indexed tree exactly like a POSIX "./x" or
     * "/x". pr-smoke runs this pipeline on Windows; before this fix these
     * specifiers fell through to "external package" and the same-name guess
     * they'd otherwise validate got suppressed on that platform only. */
    CBMImport imports[] = {
        {.local_name = "eq", .module_path = "C:\\repo\\src\\text-utils.ts"},
        {.local_name = "sql", .module_path = "C:/repo/src/text-utils.ts"},
        {.local_name = "normalize", .module_path = "\\\\server\\share\\text-utils.ts"},
    };
    CBMImportArray arr = {.items = imports, .count = 3, .cap = 3};

    /* None of these materialized an import-map key (as if resolution missed
     * them, mirroring the reported scenario) — the specifier alone must still
     * keep the edge because it is in-tree, not external. RED before the fix
     * (specifier_is_relative saw '.' / '/' only, so all three were classified
     * external and suppressed); GREEN after. */
    ASSERT_FALSE(
        cbm_suppress_external_import_shadow("eq", "unique_name", &arr, NULL, 0, NULL, NULL));
    ASSERT_FALSE(
        cbm_suppress_external_import_shadow("sql", "unique_name", &arr, NULL, 0, NULL, NULL));
    ASSERT_FALSE(
        cbm_suppress_external_import_shadow("normalize", "unique_name", &arr, NULL, 0, NULL, NULL));
    /* A bare package specifier without any drive letter or leading separator
     * (e.g. "drizzle-orm") must still be external — this predicate must not
     * become "anything with a colon or backslash". */
    CBMImport pkg_only[] = {
        {.local_name = "eq", .module_path = "drizzle-orm"},
    };
    CBMImportArray parr = {.items = pkg_only, .count = 1, .cap = 1};
    ASSERT_TRUE(
        cbm_suppress_external_import_shadow("eq", "unique_name", &parr, NULL, 0, NULL, NULL));
    PASS();
}

TEST(external_import_shadow_workspace_sibling_kept) {
    /* #1355 / #1732: inside a workspace monorepo a BARE specifier can still name
     * in-tree code — `import { eq } from "drizzle-orm"` written inside the
     * drizzle-orm repository is a sibling package, not a dependency. Measured on
     * drizzle-team/drizzle-orm at b7862528: without this check the guard removed
     * 2609 CALLS edges, 1377 of which pointed at exactly the file the specifier
     * names. The package map is keyed by each in-tree manifest's `name`, so the
     * tree's own claim decides. */
    CBMImport imports[] = {
        {.local_name = "eq", .module_path = "drizzle-orm"},
        {.local_name = "pgTable", .module_path = "drizzle-orm/pg-core"},
        {.local_name = "hoisted", .module_path = "@scope/kit/sub"},
        {.local_name = "test", .module_path = "vitest"},
    };
    CBMImportArray arr = {.items = imports, .count = 4, .cap = 4};

    CBMHashTable *pkgs = cbm_ht_create(8);
    ASSERT_NOT_NULL(pkgs);
    cbm_ht_set(pkgs, "drizzle-orm", (void *)"qn");
    cbm_ht_set(pkgs, "@scope/kit", (void *)"qn");

    /* Exact name, subpath, and scoped subpath all resolve to an in-tree
     * package — the same-name fallback keeps its chance. */
    ASSERT_FALSE(
        cbm_suppress_external_import_shadow("eq", "unique_name", &arr, NULL, 0, pkgs, NULL));
    ASSERT_FALSE(
        cbm_suppress_external_import_shadow("pgTable", "suffix_match", &arr, NULL, 0, pkgs, NULL));
    ASSERT_FALSE(
        cbm_suppress_external_import_shadow("hoisted", "unique_name", &arr, NULL, 0, pkgs, NULL));
    /* A genuine third-party dependency is untouched by the new check: the tree
     * declares no package called "vitest", so the #1355 removal still happens. */
    ASSERT_TRUE(
        cbm_suppress_external_import_shadow("test", "suffix_match", &arr, NULL, 0, pkgs, NULL));

    /* A tree with no manifests at all (pkgmap NULL) keeps the pre-existing
     * specifier-shape-only contract — every one of these is external again. */
    ASSERT_TRUE(
        cbm_suppress_external_import_shadow("eq", "unique_name", &arr, NULL, 0, NULL, NULL));
    ASSERT_TRUE(
        cbm_suppress_external_import_shadow("pgTable", "suffix_match", &arr, NULL, 0, NULL, NULL));

    /* An unrelated package map must not accidentally match by prefix: "drizzle"
     * is not "drizzle-orm", and the walk is by path segment, not by substring. */
    CBMHashTable *other = cbm_ht_create(8);
    ASSERT_NOT_NULL(other);
    cbm_ht_set(other, "drizzle", (void *)"qn");
    ASSERT_TRUE(
        cbm_suppress_external_import_shadow("eq", "unique_name", &arr, NULL, 0, other, NULL));

    cbm_ht_free(other);
    cbm_ht_free(pkgs);
    PASS();
}

TEST(external_import_shadow_declared_package_kept) {
    /* #1355: namespace specifiers (C#) carry NO shape
     * that separates in-tree from third-party — `import
     * org.jetbrains.exposed.v1.tests.shared.assertEquals` is spelled exactly
     * like `import kotlin.test.assertEquals`, and neither is "relative". Only
     * the tree's own `package` declarations tell them apart; the manifests the
     * package map reads (pom.xml, build.gradle) name artifacts, not packages.
     * Measured on JetBrains/Exposed at 0e4d81a4: without this check the guard
     * removed 426 CALLS edges, every one of them a real in-project call into
     * the repository's own Assert.kt. */
    CBMImport imports[] = {
        {.local_name = "assertEquals", .module_path = "org.example.tests.shared.assertEquals"},
        {.local_name = "assertEquals", .module_path = "kotlin.test.assertEquals"},
        {.local_name = "Helper", .module_path = "org.example.util.Helper"},
        {.local_name = "URL", .module_path = "java.net.URL"},
        {.local_name = "Logger", .module_path = "App\\Support\\Logger"},
    };
    CBMImportArray arr = {.items = imports, .count = 5, .cap = 5};

    CBMHashTable *nspkgs = cbm_ht_create(8);
    ASSERT_NOT_NULL(nspkgs);
    cbm_ht_set(nspkgs, "org.example.tests.shared", (void *)"qn");
    cbm_ht_set(nspkgs, "org.example.util", (void *)"qn");
    cbm_ht_set(nspkgs, "App.Support", (void *)"qn");

    /* The specifier names a member of a package the tree declares, so the walk
     * strips the member segment and finds it — the call keeps its edge. */
    ASSERT_FALSE(cbm_suppress_external_import_shadow("assertEquals", "suffix_match", &arr, NULL, 0,
                                                     NULL, nspkgs));
    ASSERT_FALSE(
        cbm_suppress_external_import_shadow("Helper", "unique_name", &arr, NULL, 0, NULL, nspkgs));
    /* A backslash separator: the key normalization has to
     * match the namespace map's, which stores dots. */
    ASSERT_FALSE(
        cbm_suppress_external_import_shadow("Logger", "unique_name", &arr, NULL, 0, NULL, nspkgs));
    /* Negative space, and the effect the census called valuable: `java.net.URL`
     * walks to "java.net" then "java", neither declared by any project file, so
     * a bare `URL` bound to an in-tree URL class is still cut. */
    ASSERT_TRUE(
        cbm_suppress_external_import_shadow("URL", "suffix_match", &arr, NULL, 0, NULL, nspkgs));
    /* NULL restores the previous contract: without the declared-package set
     * every one of these reads as external again. */
    ASSERT_TRUE(cbm_suppress_external_import_shadow("assertEquals", "suffix_match", &arr, NULL, 0,
                                                    NULL, NULL));
    ASSERT_TRUE(
        cbm_suppress_external_import_shadow("Helper", "unique_name", &arr, NULL, 0, NULL, NULL));

    /* The walk is by dotted segment, not by substring: a tree that declares
     * "org.example.tests" must not claim "org.example.testsuite.helper". */
    CBMImport adjacent_imports[] = {
        {.local_name = "near", .module_path = "org.example.testsuite.helper.near"},
    };
    CBMImportArray narr = {.items = adjacent_imports, .count = 1, .cap = 1};
    CBMHashTable *prefix_only = cbm_ht_create(8);
    ASSERT_NOT_NULL(prefix_only);
    cbm_ht_set(prefix_only, "org.example.tests", (void *)"qn");
    ASSERT_TRUE(cbm_suppress_external_import_shadow("near", "unique_name", &narr, NULL, 0, NULL,
                                                    prefix_only));

    cbm_ht_free(prefix_only);
    cbm_ht_free(nspkgs);
    PASS();
}

TEST(external_import_shadow_declared_prefix_is_permissive) {
    /* #1355, known limitation pinned deliberately. The declared-package walk
     * has no floor: once the tree declares `com.example`, a third-party
     * library publishing under `com.example.vendor` reads as in-tree and the
     * guard stands down. The call then keeps exactly the edge it has on main,
     * so this direction costs a fabricated edge the guard could have removed —
     * it never removes a real one, which is the side a call-resolution
     * suppressor has to fail on.
     *
     * This test exists so the behaviour cannot change silently: tightening the
     * walk (stopping at the first type-shaped segment, say) must flip these
     * two assertions, not slip through unnoticed. */
    CBMImport imports[] = {
        {.local_name = "vendorCall", .module_path = "com.example.vendor.pkg.vendorCall"},
    };
    CBMImportArray arr = {.items = imports, .count = 1, .cap = 1};

    CBMHashTable *declares_prefix = cbm_ht_create(8);
    ASSERT_NOT_NULL(declares_prefix);
    cbm_ht_set(declares_prefix, "com.example", (void *)"qn");
    /* The tree declares only the prefix, yet the whole subtree is treated as
     * in-tree — the permissive direction. */
    ASSERT_FALSE(cbm_suppress_external_import_shadow("vendorCall", "unique_name", &arr, NULL, 0,
                                                     NULL, declares_prefix));

    /* Change nothing but the declared package and the guard fires again, which
     * is what proves the previous assertion came from the prefix walk and not
     * from some other clause standing down. */
    CBMHashTable *declares_other = cbm_ht_create(8);
    ASSERT_NOT_NULL(declares_other);
    cbm_ht_set(declares_other, "com.other", (void *)"qn");
    ASSERT_TRUE(cbm_suppress_external_import_shadow("vendorCall", "unique_name", &arr, NULL, 0,
                                                    NULL, declares_other));

    cbm_ht_free(declares_other);
    cbm_ht_free(declares_prefix);
    PASS();
}

/* ── Suite ─────────────────────────────────────────────────────── */

/* Method call THROUGH an imported symbol that is itself an indexed node
 * (`from m import sig; sig.send()`). The import-map value is the symbol QN
 * and the callee carries a suffix — resolution must return symbol.send, NOT
 * the bare symbol node. The #979 direct-hit early return swallowed the
 * suffix whenever the base symbol existed as an exact node, degrading
 * django-scale graphs by ~11K CALLS/TESTS edges (e.g. every
 * `user_logged_in.send(...)` bound to the signal VARIABLE instead of
 * Signal.send). Regression guard for #1000. */
TEST(resolve_import_map_alias_with_suffix_hits_method) {
    cbm_registry_t *r = cbm_registry_new();
    cbm_registry_add(r, "user_logged_in", "proj.auth.signals.user_logged_in", "Variable", false);
    cbm_registry_add(r, "send", "proj.auth.signals.user_logged_in.send", "Method", false);
    const char *keys[] = {"user_logged_in"};
    const char *vals[] = {"proj.auth.signals.user_logged_in"};
    cbm_resolution_t res =
        cbm_registry_resolve(r, "user_logged_in.send", "proj.auth.views", keys, vals, 1);
    ASSERT_STR_EQ(res.qualified_name, "proj.auth.signals.user_logged_in.send");
    ASSERT_STR_EQ(res.strategy, "import_map");
    cbm_registry_free(r);
    PASS();
}

/* The per-file result cache keeps the call and the reference resolver apart: a
 * bare C call does not weigh a struct member (one candidate), a reference does
 * (two). Alternate both in one cache lifetime, each starting first once; the
 * repeats are cache hits. */
TEST(registry_resolve_cache_keeps_call_and_reference_modes_apart) {
    cbm_registry_t *r = cbm_registry_new();
    cbm_registry_add_lang(r, "put_page", "proj.include.mm.put_page", "Function", CBM_LANG_C, false);
    cbm_registry_add_lang(r, "put_page", "proj.arch.kvm.mm_ops.put_page", "Field", CBM_LANG_C,
                          false);
    const char *mod = "proj.kernel.elfcore";
    for (int first_call = 0; first_call < 2; first_call++) {
        cbm_registry_resolve_cache_begin(8);
        for (int turn = 0; turn < 16; turn++) {
            bool call = ((turn / 2 + first_call) % 2) != 0;
            cbm_resolution_t res =
                call
                    ? cbm_registry_resolve_call_lang(r, "put_page", mod, NULL, NULL, 0, CBM_LANG_C)
                    : cbm_registry_resolve_lang(r, "put_page", mod, NULL, NULL, 0, CBM_LANG_C);
            ASSERT_STR_EQ(res.strategy, call ? "unique_name" : "suffix_match");
            ASSERT_EQ(res.candidate_count, call ? 1 : 2);
            res = cbm_registry_resolve_lang(r, "missing", mod, NULL, NULL, 0, CBM_LANG_C);
            ASSERT_NULL(res.qualified_name);
        }
        cbm_registry_resolve_cache_end();
    }
    cbm_registry_free(r);
    PASS();
}

/* The exact same-module target is found past the heuristic candidate limit, and
 * under a module QN longer than any stack buffer guess. */
TEST(registry_same_module_qualified_target_is_uncapped) {
    cbm_registry_t *r = cbm_registry_new();
    for (int i = 0; i < 300; i++) {
        char qn[80];
        snprintf(qn, sizeof(qn), "proj.noise%d.perform", i);
        cbm_registry_add(r, "perform", qn, "Method", false);
    }
    char module[1024];
    memcpy(module, "proj.", 5);
    memset(module + 5, 'b', 900);
    module[905] = '\0';
    char target[1100];
    snprintf(target, sizeof(target), "%s.Owner.perform", module);
    cbm_registry_add(r, "perform", target, "Method", false);
    cbm_resolution_t res =
        cbm_registry_resolve_lang(r, "Owner.perform", module, NULL, NULL, 0, CBM_LANG_CSHARP);
    ASSERT_STR_EQ(res.qualified_name, target);
    ASSERT_STR_EQ(res.strategy, "same_module");
    cbm_registry_free(r);
    PASS();
}

/* A function nested in a function (Rust, C# local functions) stays nameable. */
TEST(registry_nested_function_stays_nameable) {
    cbm_registry_t *r = cbm_registry_new();
    const size_t prefix = strlen("proj.rs");
    cbm_registry_add_lang_in_module(r, "f", "proj.rs.f", "Function", CBM_LANG_RUST, prefix, false);
    cbm_registry_add_lang_in_module(r, "g", "proj.rs.f.g", "Function", CBM_LANG_RUST, prefix, false);
    ASSERT_TRUE(cbm_registry_exists(r, "proj.rs.f.g"));
    const char **out = NULL;
    int count = 0;
    cbm_registry_find_by_name(r, "g", &out, &count);
    ASSERT_EQ(count, 1);
    ASSERT_STR_EQ(out[0], "proj.rs.f.g");
    cbm_registry_free(r);
    PASS();
}

/* The prefix every def of a file carries, without allocating; the same as
 * cbm_pipeline_fqn_compute(project, path, name) minus ".name". */
TEST(fqn_symbol_prefix_len_matches_fqn_compute) {
    static const char *const paths[] = {"pkg/layout.cpp",   "a.cpp", "deep/x/y/mod.rs",
                                        "web/index.cpp", "noext"};
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        char *qn = cbm_pipeline_fqn_compute("proj", paths[i], "sym");
        ASSERT_NOT_NULL(qn);
        size_t want = strlen(qn) - strlen(".sym");
        free(qn);
        ASSERT_EQ(cbm_pipeline_fqn_symbol_prefix_len("proj", paths[i]), want);
    }
    ASSERT_EQ(cbm_pipeline_fqn_symbol_prefix_len("proj", "pkg/index.cpp"), strlen("proj.pkg"));
    ASSERT_EQ(cbm_pipeline_fqn_symbol_prefix_len(NULL, "a.cpp"), 0);
    PASS();
}

SUITE(registry) {
    /* FQN */
    RUN_TEST(fqn_simple);
    RUN_TEST(fqn_no_name);
    RUN_TEST(fqn_index_file);
    RUN_TEST(fqn_module);
    RUN_TEST(fqn_folder);
    RUN_TEST(fqn_root_file);
    /* FQN collision regression (Folder vs index Module) */
    RUN_TEST(fqn_index_nested_module_distinct);
    RUN_TEST(fqn_index_module_distinct_from_folder);
    RUN_TEST(fqn_index_symbols_get_clean_qn);
    RUN_TEST(fqn_index_file_node_distinct);
    RUN_TEST(fqn_regular_module_unchanged);
    RUN_TEST(project_name_from_path);
    RUN_TEST(project_name_from_root);
    /* Registry lifecycle */
    RUN_TEST(registry_create_free);
    RUN_TEST(registry_free_null);
    RUN_TEST(registry_add_and_exists);
    RUN_TEST(registry_prefers_non_test_over_test_candidate);
    RUN_TEST(registry_test_verdict_comes_from_the_caller_not_the_qn);
    RUN_TEST(registry_sole_test_candidate_still_resolves);
    RUN_TEST(registry_test_double_path_table);
    RUN_TEST(registry_label_of);
    RUN_TEST(registry_value_target_field_twin);
    RUN_TEST(registry_find_by_name);
    RUN_TEST(registry_no_duplicates);
    /* Resolution */
    RUN_TEST(resolve_same_module);
    RUN_TEST(resolve_same_module_for_every_receiver_shape);
    RUN_TEST(resolve_qualified_disambiguates_same_name);
    RUN_TEST(resolve_qualified_ambiguous_tail_falls_through);
    RUN_TEST(registry_indexes_by_passed_name_not_qn_tail);
    RUN_TEST(registry_indexes_a_dotted_name_under_its_tail_too);
    RUN_TEST(resolve_import_map);
    RUN_TEST(resolve_import_map_bare_function);
    RUN_TEST(resolve_import_map_bare_alias);
    RUN_TEST(resolve_import_map_aliased_from_import);
    RUN_TEST(resolve_import_map_alias_with_suffix_hits_method);
    RUN_TEST(resolve_unique_name);
    RUN_TEST(resolve_qualified_receiver_awareness);
    RUN_TEST(resolve_unresolved);
    RUN_TEST(resolve_many_nodes);
    /* Suffix match + import map suffix */
    RUN_TEST(resolve_suffix_match);
    RUN_TEST(resolve_caps_unresolvably_ambiguous_names);
    RUN_TEST(resolve_qualified_callee_past_candidate_cap_issue2924);
    RUN_TEST(resolve_past_cap_rust_dependency_root_abstains_issue2924);
    RUN_TEST(resolve_past_cap_rust_sibling_namespace_and_import_resolve_issue2924);
    RUN_TEST(resolve_past_cap_rust_project_import_name_resolves_issue2924);
    RUN_TEST(resolve_past_cap_rust_method_call_abstains_issue2924);
    RUN_TEST(resolve_past_cap_csharp_external_namespace_abstains_issue2924);
    RUN_TEST(resolve_past_cap_base_name_leaves_members_out_issue2924);
    RUN_TEST(resolve_import_map_suffix);
    /* Import reachability */
    RUN_TEST(resolve_is_import_reachable);
    RUN_TEST(resolve_import_reachable_prefix);
    RUN_TEST(reach_cache_memo_matches_uncached_across_files);
    /* Negative import evidence */
    RUN_TEST(negative_import_rejects_unimported);
    /* Ties and cross-language guesses */
    RUN_TEST(cross_language_suffix_match_drops_rust_vs_csharp);
    RUN_TEST(lang_resolution_compatible_families);
    RUN_TEST(name_guess_vetoed_across_languages);
    RUN_TEST(same_module_vetoed_across_languages);
    RUN_TEST(registry_tie_break_is_independent_of_registration_order);
    RUN_TEST(registry_tie_prefers_callable_over_property);
    RUN_TEST(registry_tie_ignores_nesting_depth);
    RUN_TEST(registry_tie_prefers_csharp_implementation_over_ref_stub);
    RUN_TEST(cross_language_ref_drops_rust_vs_c);
    RUN_TEST(c_bare_ref_never_binds_field);
    RUN_TEST(registry_receiver_gate_judges_value_receivers);
    RUN_TEST(registry_receiver_gate_runs_by_measured_language);
    RUN_TEST(registry_receiver_gate_judges_type_roots_at_import_fallback);
    RUN_TEST(call_onto_field_follows_language_and_shape);
    RUN_TEST(c_bare_call_does_not_weigh_field_namesakes);
    RUN_TEST(c_arrow_member_call_is_c_family_and_arrow_only);
    RUN_TEST(unique_field_qn_needs_exactly_one_field_of_that_name);
    RUN_TEST(c_member_access_binds_by_owner_only);
    RUN_TEST(c_member_rule_covers_c_files_and_every_dot_h);
    RUN_TEST(external_import_shadow_drops_package_bound_bare_call);
    RUN_TEST(external_import_shadow_keeps_everything_else);
    RUN_TEST(external_import_shadow_relative_binding_wins_the_tie);
    RUN_TEST(external_import_shadow_windows_relative_specifier_kept);
    RUN_TEST(external_import_shadow_workspace_sibling_kept);
    RUN_TEST(external_import_shadow_declared_package_kept);
    RUN_TEST(external_import_shadow_declared_prefix_is_permissive);
    RUN_TEST(registry_resolve_cache_keeps_call_and_reference_modes_apart);
    RUN_TEST(registry_same_module_qualified_target_is_uncapped);
    RUN_TEST(registry_nested_function_stays_nameable);
    RUN_TEST(fqn_symbol_prefix_len_matches_fqn_compute);
}
