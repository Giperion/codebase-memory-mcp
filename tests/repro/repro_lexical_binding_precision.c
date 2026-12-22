/*
 * repro_lexical_binding_precision.c — exact lexical-shadowing contracts.
 *
 * These tests inspect raw CBMUsage rows rather than graph edges.  A local
 * binding must block semantic promotion only for the identifier occurrence
 * whose language scope actually contains that binding.  The exact byte span
 * keeps a declaration, label, or same-spelled occurrence from satisfying the
 * assertion accidentally.
 */
#include "test_framework.h"
#include "cbm.h"

#include <stdio.h>
#include <stdint.h>
#include <string.h>

typedef struct {
    int count;
    int candidate_count;
    int blocked_count;
    int local_shadow_count;
} LBBindingSite;

static int lb_qn_ends_with(const char *qn, const char *suffix) {
    if (!qn || !suffix) {
        return 0;
    }
    size_t qn_len = strlen(qn);
    size_t suffix_len = strlen(suffix);
    return qn_len >= suffix_len && strcmp(qn + qn_len - suffix_len, suffix) == 0;
}

static uint32_t lb_identifier_offset(const char *source, const char *marker,
                                     const char *identifier) {
    const char *occurrence = strstr(source, marker);
    if (!occurrence) {
        return UINT32_MAX;
    }
    const char *site = strstr(occurrence, identifier);
    if (!site || site >= occurrence + strlen(marker)) {
        return UINT32_MAX;
    }
    return (uint32_t)(site - source);
}

static LBBindingSite lb_binding_site(const CBMFileResult *result, const char *caller_suffix,
                                     const char *identifier, uint32_t start) {
    LBBindingSite match = {0};
    uint32_t end = start + (uint32_t)strlen(identifier);
    for (int i = 0; result && i < result->usages.count; i++) {
        const CBMUsage *usage = &result->usages.items[i];
        if (!usage->ref_name || strcmp(usage->ref_name, identifier) != 0 ||
            (caller_suffix && !lb_qn_ends_with(usage->enclosing_func_qn, caller_suffix)) ||
            usage->site_start_byte != start || usage->site_end_byte != end) {
            continue;
        }
        match.count++;
        match.candidate_count += usage->may_be_call_reference;
        match.blocked_count += usage->semantic_reference_blocked;
        match.local_shadow_count += usage->semantic_reference_local_shadow;
    }
    return match;
}

static CBMFileResult *lb_extract(const char *source, CBMLanguage language, const char *filename) {
    return cbm_extract_file(source, (int)strlen(source), language, "repro", filename, 0, NULL,
                            NULL);
}

/* Overloads currently share a textual function QN.  Parameter bindings are
 * body instances, not QN-wide facts: the first overload's `handler` parameter
 * must not shadow the method group used by the second overload. */
TEST(repro_csharp_overload_bodies_do_not_share_parameter_bindings) {
    static const char source[] =
        "using System;\n"
        "class Sample {\n"
        "  static void handler() {}\n"
        "  static void acceptFirst(Action callback) {}\n"
        "  static void acceptSecond(Action callback) {}\n"
        "  static void overloaded(Action handler) { acceptFirst(handler); }\n"
        "  static void overloaded(int count) { acceptSecond(handler); }\n"
        "}\n";

    uint32_t first_site = lb_identifier_offset(source, "acceptFirst(handler)", "handler");
    uint32_t second_site = lb_identifier_offset(source, "acceptSecond(handler)", "handler");
    ASSERT_NEQ(first_site, UINT32_MAX);
    ASSERT_NEQ(second_site, UINT32_MAX);

    CBMFileResult *result = lb_extract(source, CBM_LANG_CSHARP, "Overloads.cs");
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->has_error || result->parse_incomplete);
    LBBindingSite first = lb_binding_site(result, "overloaded", "handler", first_site);
    LBBindingSite second = lb_binding_site(result, "overloaded", "handler", second_site);
    cbm_free_result(result);

    ASSERT_EQ(first.count, 1);
    ASSERT_EQ(first.blocked_count, 1);
    ASSERT_EQ(first.local_shadow_count, 1);
    ASSERT_EQ(second.count, 1);
    ASSERT_EQ(second.candidate_count, 1);
    ASSERT_EQ(second.blocked_count, 0);
    ASSERT_EQ(second.local_shadow_count, 0);
    PASS();
}

/* Rust block-local use aliases are lexical bindings as well. */
TEST(repro_rust_block_use_alias_binds_local_scope) {
    static const char source[] = "fn handler() {}\n"
                                 "mod values { pub const remote_value: i32 = 1; }\n"
                                 "fn accept<T>(_callback: T) {}\n"
                                 "fn caller() {\n"
                                 "    use crate::values::remote_value as handler;\n"
                                 "    accept(handler);\n"
                                 "}\n";

    uint32_t site = lb_identifier_offset(source, "accept(handler)", "handler");
    ASSERT_NEQ(site, UINT32_MAX);
    CBMFileResult *result = lb_extract(source, CBM_LANG_RUST, "block_use_alias.rs");
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->has_error || result->parse_incomplete);
    LBBindingSite usage = lb_binding_site(result, "caller", "handler", site);
    cbm_free_result(result);

    ASSERT_EQ(usage.count, 1);
    ASSERT_EQ(usage.candidate_count, 1);
    ASSERT_EQ(usage.blocked_count, 1);
    ASSERT_EQ(usage.local_shadow_count, 1);
    PASS();
}

/* The terminal source segment of a use-as item is not itself introduced into
 * scope; only the alias is. */
TEST(repro_rust_use_source_name_does_not_bind) {
    static const char source[] = "fn handler() {}\n"
                                 "use crate::values::handler as imported_handler;\n"
                                 "fn accept<T>(_callback: T) {}\n"
                                 "fn caller() { accept(handler); }\n";

    uint32_t site = lb_identifier_offset(source, "accept(handler)", "handler");
    ASSERT_NEQ(site, UINT32_MAX);
    CBMFileResult *result = lb_extract(source, CBM_LANG_RUST, "use_source_role.rs");
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->has_error || result->parse_incomplete);
    LBBindingSite usage = lb_binding_site(result, "caller", "handler", site);
    cbm_free_result(result);

    ASSERT_EQ(usage.count, 1);
    ASSERT_EQ(usage.candidate_count, 1);
    ASSERT_EQ(usage.blocked_count, 0);
    ASSERT_EQ(usage.local_shadow_count, 0);
    PASS();
}

/* extern-crate aliases put name/alias directly on the import boundary. The
 * alias binds, while the source crate spelling remains available to a distinct
 * same-named item. */
TEST(repro_rust_extern_crate_alias_binds_only_alias) {
    static const char source[] = "extern crate dependency as handler;\n"
                                 "fn dependency() {}\n"
                                 "fn accept<T>(_callback: T) {}\n"
                                 "fn accept_dependency<T>(_callback: T) {}\n"
                                 "fn caller() {\n"
                                 "    accept(handler);\n"
                                 "    accept_dependency(dependency);\n"
                                 "}\n";

    uint32_t alias_site = lb_identifier_offset(source, "accept(handler)", "handler");
    uint32_t source_site = lb_identifier_offset(source, "dependency);", "dependency");
    ASSERT_NEQ(alias_site, UINT32_MAX);
    ASSERT_NEQ(source_site, UINT32_MAX);
    CBMFileResult *result = lb_extract(source, CBM_LANG_RUST, "extern_alias.rs");
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->has_error || result->parse_incomplete);
    LBBindingSite alias = lb_binding_site(result, "caller", "handler", alias_site);
    LBBindingSite original = lb_binding_site(result, "caller", "dependency", source_site);
    cbm_free_result(result);

    ASSERT_EQ(alias.count, 1);
    ASSERT_EQ(alias.blocked_count, 1);
    ASSERT_EQ(alias.local_shadow_count, 0);
    ASSERT_EQ(original.count, 1);
    ASSERT_EQ(original.candidate_count, 1);
    ASSERT_EQ(original.blocked_count, 0);
    PASS();
}

/* A direct self entry imports the prefix module under its terminal segment. */
TEST(repro_rust_brace_self_binds_prefix) {
    static const char source[] = "mod values {}\n"
                                 "use crate::values::{self};\n"
                                 "fn accept<T>(_callback: T) {}\n"
                                 "fn caller() { accept(values); }\n";

    uint32_t site = lb_identifier_offset(source, "accept(values)", "values");
    ASSERT_NEQ(site, UINT32_MAX);
    CBMFileResult *result = lb_extract(source, CBM_LANG_RUST, "brace_self.rs");
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->has_error || result->parse_incomplete);
    LBBindingSite usage = lb_binding_site(result, "caller", "values", site);
    cbm_free_result(result);

    ASSERT_EQ(usage.count, 1);
    ASSERT_EQ(usage.candidate_count, 1);
    ASSERT_EQ(usage.blocked_count, 1);
    ASSERT_EQ(usage.local_shadow_count, 0);
    PASS();
}

/* Rust use declarations are items, so their bindings cover the complete
 * containing block even when the textual declaration appears later. */
TEST(repro_rust_use_item_binds_before_declaration) {
    static const char source[] = "fn accept<T>(_callback: T) {}\n"
                                 "fn caller() {\n"
                                 "    accept(handler);\n"
                                 "    use crate::values::remote as handler;\n"
                                 "}\n";

    uint32_t site = lb_identifier_offset(source, "accept(handler)", "handler");
    ASSERT_NEQ(site, UINT32_MAX);
    CBMFileResult *result = lb_extract(source, CBM_LANG_RUST, "use_before_declaration.rs");
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->has_error || result->parse_incomplete);
    LBBindingSite usage = lb_binding_site(result, "caller", "handler", site);
    cbm_free_result(result);

    ASSERT_EQ(usage.count, 1);
    ASSERT_EQ(usage.blocked_count, 1);
    ASSERT_EQ(usage.local_shadow_count, 1);
    PASS();
}

/* An inline module owns a distinct import namespace. Its alias blocks inside
 * that module but must not leak to a sibling function in the file root. */
TEST(repro_rust_inline_module_import_does_not_leak) {
    static const char source[] = "fn handler() {}\n"
                                 "fn accept<T>(_callback: T) {}\n"
                                 "mod inner {\n"
                                 "    use crate::values::remote as handler;\n"
                                 "    fn inside() { accept(handler); }\n"
                                 "}\n"
                                 "fn outside() { accept(handler); }\n";

    uint32_t inside_site = lb_identifier_offset(source, "accept(handler)", "handler");
    const char *outside_marker = strstr(source, "fn outside()");
    uint32_t outside_site = outside_marker
                                ? lb_identifier_offset(outside_marker, "accept(handler)", "handler")
                                : UINT32_MAX;
    if (outside_site != UINT32_MAX) {
        outside_site += (uint32_t)(outside_marker - source);
    }
    ASSERT_NEQ(inside_site, UINT32_MAX);
    ASSERT_NEQ(outside_site, UINT32_MAX);
    CBMFileResult *result = lb_extract(source, CBM_LANG_RUST, "inline_module.rs");
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->has_error || result->parse_incomplete);
    LBBindingSite inside = lb_binding_site(result, "inside", "handler", inside_site);
    LBBindingSite outside = lb_binding_site(result, "outside", "handler", outside_site);
    cbm_free_result(result);

    ASSERT_EQ(inside.count, 1);
    ASSERT_EQ(inside.blocked_count, 1);
    ASSERT_EQ(inside.local_shadow_count, 0);
    ASSERT_EQ(outside.count, 1);
    ASSERT_EQ(outside.candidate_count, 1);
    ASSERT_EQ(outside.blocked_count, 0);
    ASSERT_EQ(outside.local_shadow_count, 0);
    PASS();
}

/* 1 when `accept_call` (for example "inside(handler)") passes a `handler` that a local
 * binding hides, 0 when it passes the function of that name, -1 when the usage is
 * missing or half-marked. */
static int lb_handler_is_local(const char *source, CBMLanguage language, const char *filename,
                               const char *accept_call) {
    uint32_t site = lb_identifier_offset(source, accept_call, "handler");
    CBMFileResult *result = lb_extract(source, language, filename);
    int state = -1;
    if (site != UINT32_MAX && result && !result->has_error && !result->parse_incomplete) {
        LBBindingSite usage = lb_binding_site(result, NULL, "handler", site);
        if (usage.count == 1 && usage.blocked_count == usage.local_shadow_count) {
            state = usage.blocked_count;
        }
        if (state == 0 && usage.candidate_count != 1) {
            state = -1;
        }
    }
    if (result) {
        cbm_free_result(result);
    }
    return state;
}

/* A block-scoped local hides the function of its name inside the block only. */
TEST(repro_block_local_stops_at_block_exit) {
    static const struct {
        CBMLanguage language;
        const char *filename;
        const char *source;
    } cases[] = {
        {CBM_LANG_C, "block.c",
         "void handler(void) {}\nvoid caller(int flag) {\n"
         "  if (flag) { int handler = 1; inside(handler); }\n  outside(handler);\n}\n"},
        {CBM_LANG_CPP, "block.cpp",
         "void handler() {}\nvoid inside(int v);\nvoid outside(void (*cb)());\n"
         "void caller(bool flag) {\n"
         "  if (flag) { int handler = 1; inside(handler); }\n  outside(handler);\n}\n"},
        {CBM_LANG_CSHARP, "Block.cs",
         "class C {\n  static void handler() {}\n  static void caller(bool flag) {\n"
         "    if (flag) { int handler = 1; inside(handler); }\n    outside(handler);\n  }\n}\n"},
        {CBM_LANG_RUST, "block.rs",
         "fn handler() {}\nfn caller(flag: bool) {\n"
         "    if flag { let handler = 1; inside(handler); }\n    outside(handler);\n}\n"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        ASSERT_EQ(lb_handler_is_local(cases[i].source, cases[i].language, cases[i].filename,
                                      "inside(handler)"),
                  1);
        ASSERT_EQ(lb_handler_is_local(cases[i].source, cases[i].language, cases[i].filename,
                                      "outside(handler)"),
                  0);
    }
    PASS();
}

/* A lambda or closure owns its parameters: they hide a function inside it, not after it. */
TEST(repro_lambda_parameter_does_not_leak) {
    static const struct {
        CBMLanguage language;
        const char *filename;
        const char *source;
    } cases[] = {
        {CBM_LANG_CPP, "literal.cpp",
         "void handler() {}\nvoid inside(int v);\nvoid outside(void (*cb)());\n"
         "void caller() {\n  auto cb = [](int handler) { inside(handler); };\n"
         "  outside(handler);\n}\n"},
        {CBM_LANG_CSHARP, "Literal.cs",
         "using System;\nclass C {\n  static void handler() {}\n  static void caller() {\n"
         "    Action<int> cb = (int handler) => { inside(handler); };\n"
         "    outside(handler);\n  }\n}\n"},
        {CBM_LANG_RUST, "literal.rs",
         "fn handler() {}\nfn caller() {\n    let cb = |handler: i32| { inside(handler) };\n"
         "    outside(handler);\n}\n"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        ASSERT_EQ(lb_handler_is_local(cases[i].source, cases[i].language, cases[i].filename,
                                      "inside(handler)"),
                  1);
        ASSERT_EQ(lb_handler_is_local(cases[i].source, cases[i].language, cases[i].filename,
                                      "outside(handler)"),
                  0);
    }
    PASS();
}

/* Lexical-scope storage keeps blockers beyond the historical 128-entry inline
 * capacity. */
TEST(repro_deep_block_nesting_keeps_lexical_binding) {
    enum { NESTING = 140, SOURCE_CAP = 8192 };
    static const struct {
        CBMLanguage language;
        const char *filename;
        const char *head;
        const char *local;
    } cases[] = {
        {CBM_LANG_CPP, "deep_blocks.cpp",
         "void handler() {}\nvoid accept(int v);\nvoid caller() {\n",
         "int handler = 1;\naccept(handler);\n"},
        {CBM_LANG_RUST, "deep_blocks.rs", "fn handler() {}\nfn accept(_v: i32) {}\nfn caller() {\n",
         "let handler = 1;\naccept(handler);\n"},
    };
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        char source[SOURCE_CAP];
        size_t used = (size_t)snprintf(source, sizeof(source), "%s", cases[c].head);
        for (int i = 0; i < NESTING; i++) {
            used += (size_t)snprintf(source + used, sizeof(source) - used, "{\n");
        }
        used += (size_t)snprintf(source + used, sizeof(source) - used, "%s", cases[c].local);
        for (int i = 0; i <= NESTING; i++) {
            used += (size_t)snprintf(source + used, sizeof(source) - used, "}\n");
        }
        ASSERT_LT(used, sizeof(source));
        ASSERT_EQ(lb_handler_is_local(source, cases[c].language, cases[c].filename,
                                      "accept(handler)"),
                  1);
    }
    PASS();
}

SUITE(repro_lexical_binding_precision) {
    RUN_TEST(repro_csharp_overload_bodies_do_not_share_parameter_bindings);
    RUN_TEST(repro_rust_block_use_alias_binds_local_scope);
    RUN_TEST(repro_rust_use_source_name_does_not_bind);
    RUN_TEST(repro_rust_extern_crate_alias_binds_only_alias);
    RUN_TEST(repro_rust_brace_self_binds_prefix);
    RUN_TEST(repro_rust_use_item_binds_before_declaration);
    RUN_TEST(repro_rust_inline_module_import_does_not_leak);
    RUN_TEST(repro_block_local_stops_at_block_exit);
    RUN_TEST(repro_lambda_parameter_does_not_leak);
    RUN_TEST(repro_deep_block_nesting_keeps_lexical_binding);
}
