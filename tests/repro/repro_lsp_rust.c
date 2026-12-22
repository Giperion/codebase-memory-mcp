/*
 * repro_lsp_rust.c — One test per resolution strategy of the Rust
 * engine (internal/cbm/lsp/rust_lsp.c).
 *
 * Every CALLS edge carries the strategy that resolved it in its properties. Each
 * test indexes the smallest file that needs one strategy and checks that the call is
 * sourced at a Function or Method and that the strategy reached the graph. A call
 * whose callee has no node must leave no edge.
 */

#include "test_framework.h"
#include "repro_invariant_lib.h"
#include <store/store.h>

#include <string.h>

/* ── Shared per-strategy runner (DRY, identical to repro_lsp_c_cpp.c) ─────────
 *
 * Index a single-file fixture and assert the per-pass LSP RESOLUTION CONTRACT:
 *   1. the store opened (a setup failure is a FAIL, not a skip);
 *   2. callable-sourcing: zero Module/File-sourced CALLS edges, and at least one
 *      callable-sourced CALLS edge exists (else there is no signal at all);
 *   3. strategy-presence: some CALLS edge carries `strategy` in properties_json.
 *
 * Returns 0 on PASS
 *, non-zero on FAIL.
 * ───────────────────────────────────────────────────────────────────────── */
static int assert_lsp_strategy(const char *filename, const char *src,
                               const char *strategy) {
    RProj lp;
    cbm_store_t *store = rh_index(&lp, filename, src);
    if (!store) {
        printf("  %sFAIL%s %s:%d: index failed for strategy %s\n", tf_red(),
               tf_reset(), __FILE__, __LINE__, strategy);
        rh_cleanup(&lp, store);
        return 1;
    }

    int module_sourced = -1;
    int callable_sourced = -1;
    inv_count_calls_by_source(store, lp.project, &module_sourced,
                              &callable_sourced);

    int has_strategy = inv_edge_has_strategy(store, lp.project, strategy);

    int rc = 0;

    /* (a) callable-sourcing floor: zero Module/File-sourced CALLS edges. */
    if (module_sourced != 0) {
        printf("  %sFAIL%s %s:%d: strategy %s: %d Module-sourced CALLS "
               "(expected 0)\n",
               tf_red(), tf_reset(), __FILE__, __LINE__, strategy,
               module_sourced);
        rc = 1;
    }
    /* There must be a callable-sourced CALLS edge, else the fixture produced no
     * call signal and the strategy assertion below would be vacuous. */
    if (callable_sourced <= 0) {
        printf("  %sFAIL%s %s:%d: strategy %s: no callable-sourced CALLS edge "
               "(callable=%d)\n",
               tf_red(), tf_reset(), __FILE__, __LINE__, strategy,
               callable_sourced);
        rc = 1;
    }

    /* (b) the precise per-pass invariant: the resolution strategy is present. */
    if (!has_strategy) {
        printf("  %sFAIL%s %s:%d: strategy %s ABSENT from any CALLS edge "
               "properties_json\n",
               tf_red(), tf_reset(), __FILE__, __LINE__, strategy);
        rc = 1;
    }

    rh_cleanup(&lp, store);
    return rc;
}

/* Assert required/forbidden strategy provenance on the SAME Rust CALLS edge.
 * Restricting by caller and callee avoids a false green from an unrelated edge
 * elsewhere in a multi-file fixture (for example `mod contract;`). */
static int assert_rust_dispatch_files(const RFile *files, int nfiles, const char *caller_substr,
                                      const char *callee_suffix, const char *required_strategy,
                                      const char *forbidden_strategy) {
    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, files, nfiles);
    if (!store) {
        printf("  %sFAIL%s %s:%d: index failed for Rust %s -> %s dispatch\n", tf_red(), tf_reset(),
               __FILE__, __LINE__, caller_substr, callee_suffix);
        rh_cleanup(&lp, store);
        return 1;
    }

    cbm_edge_t *edges = NULL;
    int edge_count = 0;
    if (cbm_store_find_edges_by_type(store, lp.project, "CALLS", &edges, &edge_count) !=
        CBM_STORE_OK) {
        printf("  %sFAIL%s %s:%d: CALLS query failed for Rust %s -> %s dispatch\n", tf_red(),
               tf_reset(), __FILE__, __LINE__, caller_substr, callee_suffix);
        rh_cleanup(&lp, store);
        return 1;
    }

    int matching_edges = 0;
    int required_edges = 0;
    int forbidden_edges = 0;
    const char *observed_properties = NULL;
    size_t suffix_len = strlen(callee_suffix);
    for (int i = 0; i < edge_count; i++) {
        cbm_node_t source;
        cbm_node_t target;
        if (cbm_store_find_node_by_id(store, edges[i].source_id, &source) != CBM_STORE_OK ||
            cbm_store_find_node_by_id(store, edges[i].target_id, &target) != CBM_STORE_OK) {
            continue;
        }
        const char *source_label = source.label ? source.label : "";
        if (strcmp(source_label, "Function") != 0 && strcmp(source_label, "Method") != 0) {
            continue;
        }
        if (!source.qualified_name || !strstr(source.qualified_name, caller_substr) ||
            !target.qualified_name) {
            continue;
        }
        size_t target_len = strlen(target.qualified_name);
        if (target_len < suffix_len ||
            strcmp(target.qualified_name + target_len - suffix_len, callee_suffix) != 0) {
            continue;
        }

        matching_edges++;
        const char *properties = edges[i].properties_json ? edges[i].properties_json : "{}";
        if (!observed_properties) {
            observed_properties = properties;
        }
        if (strstr(properties, required_strategy)) {
            required_edges++;
        }
        if (forbidden_strategy && strstr(properties, forbidden_strategy)) {
            forbidden_edges++;
        }
    }

    int rc = 0;
    if (matching_edges == 0 || required_edges == 0) {
        printf("  %sFAIL%s %s:%d: Rust %s -> *%s has %d matching CALLS edges, "
               "but none with required strategy %s (observed %s)\n",
               tf_red(), tf_reset(), __FILE__, __LINE__, caller_substr, callee_suffix,
               matching_edges, required_strategy,
               observed_properties ? observed_properties : "<none>");
        rc = 1;
    }
    if (forbidden_edges != 0) {
        printf("  %sFAIL%s %s:%d: Rust %s -> *%s has %d CALLS edges with "
               "forbidden strategy %s\n",
               tf_red(), tf_reset(), __FILE__, __LINE__, caller_substr, callee_suffix,
               forbidden_edges, forbidden_strategy);
        rc = 1;
    }

    cbm_store_free_edges(edges, edge_count);
    rh_cleanup(&lp, store);
    return rc;
}

/* ════════════════════════════════════════════════════════════════════════════
 *  RUST FIXTURES (main.rs) — Rust cross-LSP is wired through pass_lsp_cross.
 *  These are guards for callable attribution, strategy tags,
 *  exact inherent/trait provenance, and default-only cross-file trait impls.
 * ═══════════════════════════════════════════════════════════════════════════ */

/* lsp_direct — plain free-function call (rust_lsp.c: path resolves to a
 * registered free function). */
static const char kRustDirect[] =
    "fn helper(x: i32) -> i32 { x + 1 }\n"
    "fn caller(v: i32) -> i32 { helper(v) }\n";

/* lsp_method_dispatch — recv.method() inherent method (rust_lsp.c:
 * method found on the receiver's own type, receiver_type == type_qn). */
static const char kRustMethodDispatch[] =
    "struct Counter;\n"
    "impl Counter {\n"
    "    fn inc(&self, x: i32) -> i32 { x + 1 }\n"
    "}\n"
    "fn caller() -> i32 {\n"
    "    let c = Counter;\n"
    "    c.inc(1)\n"
    "}\n";

/* lsp_trait_dispatch — recv.method() resolved through a trait impl
 * (rust_lsp.c: the method's receiver_type differs from the value type — it
 * lives on the trait, reached via `impl Trait for Type`). */
static const char kRustTraitDispatch[] =
    "trait Speak {\n"
    "    fn speak(&self, x: i32) -> i32;\n"
    "}\n"
    "struct Dog;\n"
    "impl Speak for Dog {\n"
    "    fn speak(&self, x: i32) -> i32 { x * 10 }\n"
    "}\n"
    "fn caller() -> i32 {\n"
    "    let d = Dog;\n"
    "    d.speak(2)\n"
    "}\n";

/* Inherent methods take precedence over same-named trait methods. The shared
 * Rust registry must preserve that distinction even though both concrete
 * definitions have receiver S and the type also implements Pinger. */
static const char kRustInherentTraitCollision[] = "trait Pinger {\n"
                                                  "    fn ping(&self) -> i32;\n"
                                                  "}\n"
                                                  "struct S;\n"
                                                  "impl Pinger for S {\n"
                                                  "    fn ping(&self) -> i32 { 2 }\n"
                                                  "}\n"
                                                  "impl S {\n"
                                                  "    fn ping(&self) -> i32 { 1 }\n"
                                                  "}\n"
                                                  "fn caller(s: &S) -> i32 { s.ping() }\n";

/* Cross-file default-only trait dispatch. S has no concrete `ping` Method def;
 * the project-wide registry must therefore carry `impl Pinger for S` itself,
 * rather than relying on provenance attached to an overriding method. */
static const RFile kRustDefaultTraitDispatch[] = {
    {"contract.rs", "pub trait Pinger {\n"
                    "    fn ping(&self) -> i32 { 7 }\n"
                    "}\n"
                    "pub struct S;\n"
                    "impl Pinger for S {}\n"},
    {"main.rs", "mod contract;\n"
                "use contract::Pinger;\n"
                "fn caller(s: &contract::S) -> i32 { s.ping() }\n"},
};

/* lsp_constructor — Type::new() UFCS constructor (rust_lsp.c: UFCS head is
 * a type, short_name == "new"). */
static const char kRustConstructor[] =
    "struct Widget { x: i32 }\n"
    "impl Widget {\n"
    "    fn new(x: i32) -> Widget { Widget { x } }\n"
    "}\n"
    "fn caller() -> Widget { Widget::new(3) }\n";

/* lsp_ufcs — Type::method(recv) UFCS call to a non-`new` inherent method. */
static const char kRustUfcs[] =
    "struct Counter;\n"
    "impl Counter {\n"
    "    fn inc(&self, x: i32) -> i32 { x + 1 }\n"
    "}\n"
    "fn caller(c: Counter) -> i32 { Counter::inc(&c, 1) }\n";

/* lsp_trait_ufcs — Trait::method UFCS resolved through a single trait impl
 * (rust_lsp.c: UFCS head is a trait, sole impl). */
static const char kRustTraitUfcs[] =
    "trait Speak {\n"
    "    fn speak(x: i32) -> i32;\n"
    "}\n"
    "struct Dog;\n"
    "impl Speak for Dog {\n"
    "    fn speak(x: i32) -> i32 { x * 10 }\n"
    "}\n"
    "fn caller() -> i32 { Speak::speak(2) }\n";

/* lsp_operator_trait — `a + b` where the operand type implements Add
 * (rust_lsp.c: user NAMED type with an `add` method registered). */
static const char kRustOperatorTrait[] =
    "use std::ops::Add;\n"
    "struct Vec2 { n: i32 }\n"
    "impl Add for Vec2 {\n"
    "    type Output = Vec2;\n"
    "    fn add(self, o: Vec2) -> Vec2 { Vec2 { n: self.n + o.n } }\n"
    "}\n"
    "fn caller(a: Vec2, b: Vec2) -> Vec2 { a + b }\n";

/* lsp_macro — a known std macro maps to a SYNTHETIC EXTERNAL fn target
 * (rust_lsp.c: vec! → "alloc.vec.vec"). That target lives in the stdlib
 * `alloc` crate, NOT in this single-file fixture, so no graph node ever exists
 * for it and no CALLS edge can form — the in-file dispatch contract (a tagged
 * edge to a real node) is unachievable for a macro that desugars to an external
 * symbol. This case is therefore asserted via the no-edge invariant
 * (inv_no_calls_edge_to_qn): the macro must NOT mint a dangling edge to the
 * external `alloc.vec.vec`. The macro call still sits inside a function. */
static const char kRustMacro[] =
    "fn caller() -> usize {\n"
    "    let v = vec![1, 2, 3];\n"
    "    v.len()\n"
    "}\n";

/* ── Per-strategy tests ──────────────────────────────────────────────────── */

TEST(repro_lsp_rust_direct) {
    return assert_lsp_strategy("main.rs", kRustDirect, "lsp_direct");
}
TEST(repro_lsp_rust_method_dispatch) {
    return assert_lsp_strategy("main.rs", kRustMethodDispatch,
                               "lsp_method_dispatch");
}
TEST(repro_lsp_rust_trait_dispatch) {
    return assert_lsp_strategy("main.rs", kRustTraitDispatch,
                               "lsp_trait_dispatch");
}
TEST(repro_lsp_rust_inherent_trait_collision) {
    RFile file = {"main.rs", kRustInherentTraitCollision};
    return assert_rust_dispatch_files(&file, 1, "caller", ".ping", "lsp_method_dispatch",
                                      "lsp_trait_dispatch");
}
TEST(repro_lsp_rust_default_trait_dispatch_cross_file) {
    return assert_rust_dispatch_files(
        kRustDefaultTraitDispatch,
        (int)(sizeof(kRustDefaultTraitDispatch) / sizeof(kRustDefaultTraitDispatch[0])), "caller",
        ".ping", "lsp_trait_dispatch", "lsp_method_dispatch");
}
TEST(repro_lsp_rust_constructor) {
    return assert_lsp_strategy("main.rs", kRustConstructor, "lsp_constructor");
}
TEST(repro_lsp_rust_ufcs) {
    return assert_lsp_strategy("main.rs", kRustUfcs, "lsp_ufcs");
}
TEST(repro_lsp_rust_trait_ufcs) {
    return assert_lsp_strategy("main.rs", kRustTraitUfcs, "lsp_trait_ufcs");
}
TEST(repro_lsp_rust_operator_trait) {
    return assert_lsp_strategy("main.rs", kRustOperatorTrait,
                               "lsp_operator_trait");
}
TEST(repro_lsp_rust_macro) {
    /* `vec!` desugars to the external stdlib symbol `alloc.vec.vec`, which has no
     * node in this single-file fixture. The accurate invariant is therefore that
     * NO CALLS edge targets that external QN (no dangling edge), not that an
     * in-file dispatch edge carries the strategy — that is impossible by design.
     * See inv_no_calls_edge_to_qn (repro_invariant_lib.h). */
    RProj lp;
    cbm_store_t *store = rh_index(&lp, "main.rs", kRustMacro);
    if (!store) {
        printf("  %sFAIL%s %s:%d: index failed for rust macro no-edge invariant\n",
               tf_red(), tf_reset(), __FILE__, __LINE__);
        rh_cleanup(&lp, store);
        return 1;
    }
    int ok = inv_no_calls_edge_to_qn(store, lp.project, "alloc.vec.vec");
    int rc = 0;
    if (!ok) {
        printf("  %sFAIL%s %s:%d: rust macro minted a dangling CALLS edge to the "
               "external alloc.vec.vec (expected none)\n",
               tf_red(), tf_reset(), __FILE__, __LINE__);
        rc = 1;
    }
    rh_cleanup(&lp, store);
    return rc;
}

/* ── Suite ───────────────────────────────────────────────────────────────── */

SUITE(repro_lsp_rust) {
    /* Rust — eight strategy inventories plus two dispatch-provenance guards. */
    RUN_TEST(repro_lsp_rust_direct);
    RUN_TEST(repro_lsp_rust_method_dispatch);
    RUN_TEST(repro_lsp_rust_trait_dispatch);
    RUN_TEST(repro_lsp_rust_inherent_trait_collision);
    RUN_TEST(repro_lsp_rust_default_trait_dispatch_cross_file);
    RUN_TEST(repro_lsp_rust_constructor);
    RUN_TEST(repro_lsp_rust_ufcs);
    RUN_TEST(repro_lsp_rust_trait_ufcs);
    RUN_TEST(repro_lsp_rust_operator_trait);
    RUN_TEST(repro_lsp_rust_macro);
}
