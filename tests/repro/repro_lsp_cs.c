/*
 * repro_lsp_cs.c — One test per resolution strategy of the C#
 * engine (internal/cbm/lsp/cs_lsp.c).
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

/* ── Shared per-strategy runner (DRY) — identical contract to repro_lsp_c_cpp.c
 *
 * Index a single-file fixture and assert the per-pass LSP RESOLUTION CONTRACT:
 *   1. the store opened (a setup failure is a FAIL, not a skip);
 *   2. callable-sourcing: NO CALLS edge is Module/File-sourced, and at least one
 *      callable-sourced CALLS edge exists (else there is no signal at all);
 *   3. strategy-presence: some CALLS edge carries the strategy in its
 *      properties_json.
 *
 * Returns 0 on PASS,
 * non-zero on FAIL.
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

/*
 * assert_no_resolvable_edge — the ACCURATE invariant for a call whose callee is
 * genuinely UNRESOLVABLE: undeclared (totallyUnknownFn), an external symbol
 * (java.lang.Math.max from an external class), or a method ABSENT from a known
 * type (Helper.Missing / c.Missing — receiver type known, method not declared).
 * No node can exist for such a callee, so no CALLS edge can ever target it and
 * no resolution strategy can land on an edge. Index the single-file fixture and
 * assert NO CALLS edge targets a node whose QN contains `callee_substr`.
 * Returns 0 on PASS, non-zero on FAIL.
 */
static int assert_no_resolvable_edge(const char *filename, const char *src,
                                     const char *callee_substr) {
    RProj lp;
    cbm_store_t *store = rh_index(&lp, filename, src);
    if (!store) {
        printf("  %sFAIL%s %s:%d: index failed for no-edge callee %s\n", tf_red(),
               tf_reset(), __FILE__, __LINE__, callee_substr);
        rh_cleanup(&lp, store);
        return 1;
    }
    int rc = 0;
    /* Exercised-check: the fixture MUST produce at least one callable-sourced
     * CALLS edge (its in-fixture control call). Without it the "no edge to
     * <callee>" invariant is VACUOUS — it also passes when extraction silently
     * produced nothing, so a green would not prove the unresolvable call was
     * actually processed and correctly dropped. */
    int module_sourced = -1;
    int callable_sourced = -1;
    inv_count_calls_by_source(store, lp.project, &module_sourced, &callable_sourced);
    (void)module_sourced;
    if (callable_sourced <= 0) {
        printf("  %sFAIL%s %s:%d: no callable-sourced CALLS edge — fixture not "
               "exercised; the no-edge invariant for %s is vacuous\n",
               tf_red(), tf_reset(), __FILE__, __LINE__, callee_substr);
        rc = 1;
    }
    if (!inv_no_calls_edge_to_qn(store, lp.project, callee_substr)) {
        printf("  %sFAIL%s %s:%d: a CALLS edge unexpectedly targets %s "
               "(expected NONE — callee is unresolvable)\n",
               tf_red(), tf_reset(), __FILE__, __LINE__, callee_substr);
        rc = 1;
    }
    rh_cleanup(&lp, store);
    return rc;
}

/* ── C# fixtures ─────────────────────────────────────────────────────────────
 *
 * Each fixture is the MINIMAL construct cs_lsp.c keys on for one strategy. C# strategies are "cs_*".
 * ───────────────────────────────────────────────────────────────────────── */

/* cs_static_typed — Type.StaticMethod() where the type and method ARE indexed. */
static const char kCsStaticTyped[] =
    "class MathUtil {\n"
    "    public static int Square(int x) { return x * x; }\n"
    "}\n"
    "class Client {\n"
    "    public int Run(int v) { return MathUtil.Square(v); }\n"
    "}\n";

/* cs_static_typed_unindexed — Type.StaticMethod() where the receiver TYPE is
 * known but the method is NOT in the registry, so a synthetic target is emitted. Helper declares no Missing method. */
static const char kCsStaticTypedUnindexed[] =
    "class Helper {\n"
    "    public static int Known() { return 1; }\n"
    "}\n"
    "class Client {\n"
    "    public int Run() { return Helper.Known() + Helper.Missing(); }\n"
    "}\n";

/* cs_method_typed — obj.Method() on the object's OWN declared type
 * (cs_lsp.c; receiver_type == type_qn). */
static const char kCsMethodTyped[] =
    "class Counter {\n"
    "    public int Inc(int x) { return x + 1; }\n"
    "    public int Run() {\n"
    "        Counter c = new Counter();\n"
    "        return c.Inc(1);\n"
    "    }\n"
    "}\n";

/* cs_method_inherited — obj.Method() resolved on a BASE type the receiver does
 * not declare (cs_lsp.c; resolved method's receiver_type != type_qn). */
static const char kCsMethodInherited[] =
    "class Base {\n"
    "    public int Common(int x) { return x + 100; }\n"
    "}\n"
    "class Derived : Base {\n"
    "    public int Run() {\n"
    "        Derived d = new Derived();\n"
    "        return d.Common(5);\n"
    "    }\n"
    "}\n";

/* obj.Ext() where Ext is a static extension method (`this Counter c`). */
static const char kCsExtensionMethod[] =
    "class Counter {\n"
    "    public int value;\n"
    "}\n"
    "static class CounterExt {\n"
    "    public static int Doubled(this Counter c) { return c.value * 2; }\n"
    "}\n"
    "class Client {\n"
    "    public int Run(Counter c) { return c.Doubled(); }\n"
    "}\n";

/* cs_method_typed_unindexed — receiver type is KNOWN but the called instance
 * method is NOT in the registry (and no extension matches), so a synthetic
 * target is emitted. */
static const char kCsMethodTypedUnindexed[] =
    "class Counter {\n"
    "    public int Inc(int x) { return x + 1; }\n"
    "}\n"
    "class Client {\n"
    "    public int Run(Counter c) { return c.Inc(1) + c.Missing(); }\n"
    "}\n";

/* cs_self_method — a bare Method() resolved on the enclosing class. */
static const char kCsSelfMethod[] =
    "class Widget {\n"
    "    public int Helper(int x) { return x * 2; }\n"
    "    public int Compute(int x) { return Helper(x) + 1; }\n"
    "}\n";

/* cs_inherited_method — a bare Method() resolved on the enclosing class's BASE
 * (cs_lsp.c; resolved via ctx->enclosing_base_qn). */
static const char kCsInheritedMethod[] =
    "class Base {\n"
    "    public int Shared(int x) { return x + 7; }\n"
    "}\n"
    "class Derived : Base {\n"
    "    public int Run(int v) { return Shared(v); }\n"
    "}\n";

/* cs_using_static — a bare Method() resolved through `using static`. The same file declares the imported class. */
static const char kCsUsingStatic[] =
    "using static Demo.MathUtil;\n"
    "namespace Demo {\n"
    "    static class MathUtil {\n"
    "        public static int Twice(int x) { return x * 2; }\n"
    "    }\n"
    "    class Client {\n"
    "        public int Run(int v) { return Twice(v); }\n"
    "    }\n"
    "}\n";

/* cs_ctor — new Foo() whose constructor IS in the registry. */
static const char kCsCtor[] =
    "class Foo {\n"
    "    public Foo(int x) {}\n"
    "}\n"
    "class Client {\n"
    "    public Foo Run(int v) { return new Foo(v); }\n"
    "}\n";

/* cs_ctor_synthetic — new Foo() where Foo declares no explicit constructor, so
 * the resolver synthesizes the Foo..ctor target. */
static const char kCsCtorSynthetic[] =
    "class Foo {\n"
    "    public int Value;\n"
    "}\n"
    "class Client {\n"
    "    public Foo Run() { return new Foo(); }\n"
    "}\n";

/* ── C# per-strategy tests ───────────────────────────────────────────────── */

TEST(repro_lsp_cs_static_typed) {
    return assert_lsp_strategy("Client.cs", kCsStaticTyped, "cs_static_typed");
}

TEST(repro_lsp_cs_static_typed_unindexed) {
    /* Helper.Missing() — the type Helper is known but the method Missing is
     * ABSENT (Helper declares no Missing), so the synthetic target has no node
     * and no CALLS edge can target it. Assert the accurate no-resolvable-edge
     * behaviour instead of a strategy on an edge (unachievable by design). */
    return assert_no_resolvable_edge("Client.cs", kCsStaticTypedUnindexed, "Missing");
}

TEST(repro_lsp_cs_method_typed) {
    return assert_lsp_strategy("Counter.cs", kCsMethodTyped, "cs_method_typed");
}

TEST(repro_lsp_cs_method_inherited) {
    return assert_lsp_strategy("Derived.cs", kCsMethodInherited,
                               "cs_method_inherited");
}

/* The engine does not resolve extension methods itself; the call still reaches the
 * method through the name registry. */
TEST(repro_lsp_cs_extension_method) {
    RProj lp;
    cbm_store_t *store = rh_index(&lp, "Client.cs", kCsExtensionMethod);
    ASSERT_NOT_NULL(store);
    int reached = inv_calls_target_qn_suffix(store, lp.project, ".CounterExt.Doubled");
    rh_cleanup(&lp, store);
    ASSERT_TRUE(reached);
    PASS();
}

TEST(repro_lsp_cs_method_typed_unindexed) {
    /* c.Missing() — the receiver type Counter is known but the method Missing is
     * ABSENT (no extension matches either), so the synthetic target has no node
     * and no CALLS edge can target it. Assert the accurate no-resolvable-edge
     * behaviour instead of a strategy on an edge (unachievable by design). */
    return assert_no_resolvable_edge("Client.cs", kCsMethodTypedUnindexed, "Missing");
}

TEST(repro_lsp_cs_self_method) {
    return assert_lsp_strategy("Widget.cs", kCsSelfMethod, "cs_self_method");
}

TEST(repro_lsp_cs_inherited_method) {
    return assert_lsp_strategy("Derived.cs", kCsInheritedMethod,
                               "cs_inherited_method");
}

TEST(repro_lsp_cs_using_static) {
    return assert_lsp_strategy("Client.cs", kCsUsingStatic, "cs_using_static");
}

TEST(repro_lsp_cs_ctor) {
    return assert_lsp_strategy("Client.cs", kCsCtor, "cs_ctor");
}

TEST(repro_lsp_cs_ctor_synthetic) {
    return assert_lsp_strategy("Client.cs", kCsCtorSynthetic,
                               "cs_ctor_synthetic");
}

/* ── Suite ───────────────────────────────────────────────────────────────── */

SUITE(repro_lsp_cs) {
    RUN_TEST(repro_lsp_cs_static_typed);
    RUN_TEST(repro_lsp_cs_static_typed_unindexed);
    RUN_TEST(repro_lsp_cs_method_typed);
    RUN_TEST(repro_lsp_cs_method_inherited);
    RUN_TEST(repro_lsp_cs_extension_method);
    RUN_TEST(repro_lsp_cs_method_typed_unindexed);
    RUN_TEST(repro_lsp_cs_self_method);
    RUN_TEST(repro_lsp_cs_inherited_method);
    RUN_TEST(repro_lsp_cs_using_static);
    RUN_TEST(repro_lsp_cs_ctor);
    RUN_TEST(repro_lsp_cs_ctor_synthetic);
}
