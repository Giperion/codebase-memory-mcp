/*
 * repro_call_scope_usages.c — exact reference semantics inside call-shaped ASTs.
 *
 * A CALLS edge replaces only the exact invoked callee occurrence. Receivers,
 * computed keys, arguments, and nested callback bodies remain ordinary value
 * references. Several language specs also classify non-invocation containers
 * as call nodes; those containers must neither erase their whole subtree nor
 * fabricate calls from an arbitrary child. Every assertion uses exact counts
 * so duplicate CALLS/USAGE emissions cannot masquerade as a successful fix.
 */
#include "test_framework.h"
#include "cbm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int qn_ends_with(const char *qn, const char *name) {
    if (!qn || !name)
        return 0;
    const char *last = strrchr(qn, '.');
    return strcmp(last ? last + 1 : qn, name) == 0;
}

static const char *call_short_name(const char *name) {
    if (!name)
        return NULL;
    const char *short_name = strrchr(name, '.');
    short_name = short_name ? short_name + 1 : name;
    const char *scope = strrchr(short_name, ':');
    return scope ? scope + 1 : short_name;
}

static int usage_count(const CBMFileResult *r, const char *caller, const char *target) {
    int count = 0;
    for (int i = 0; i < r->usages.count; i++) {
        const CBMUsage *usage = &r->usages.items[i];
        if (usage->ref_name &&
            strcmp(usage->ref_name, target) == 0 &&
            (!caller || qn_ends_with(usage->enclosing_func_qn, caller))) {
            count++;
        }
    }
    return count;
}

static int call_count(const CBMFileResult *r, const char *caller, const char *target) {
    int count = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *call = &r->calls.items[i];
        const char *callee = call_short_name(call->callee_name);
        if (callee && strcmp(callee, target) == 0 &&
            (!caller || qn_ends_with(call->enclosing_func_qn, caller))) {
            count++;
        }
    }
    return count;
}

static int definition_count(const CBMFileResult *r, const char *name) {
    int count = 0;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *def = &r->defs.items[i];
        if (def->name && strcmp(def->name, name) == 0)
            count++;
    }
    return count;
}

static CBMFileResult *extract_case(const char *tag, const char *source, CBMLanguage language,
                                   const char *filename) {
    CBMFileResult *r =
        cbm_extract_file(source, (int)strlen(source), language, "repro", filename, 0, NULL, NULL);
    if (!r)
        fprintf(stderr, "  [call-scope] case=%s invariant=extract_result expected=non-null\n", tag);
    return r;
}

#define CHECK_COUNT(tag, invariant, expression, expected)                                         \
    do {                                                                                          \
        int actual_count = (expression);                                                          \
        if (actual_count != (expected)) {                                                         \
            fprintf(stderr, "  [call-scope] case=%s invariant=%s expected=%d actual=%d\n", (tag), \
                    (invariant), (expected), actual_count);                                       \
            failures++;                                                                           \
        }                                                                                         \
    } while (0)

#define CHECK_CLEAN(tag, result)                                                               \
    do {                                                                                       \
        if ((result)->has_error || (result)->parse_incomplete) {                               \
            fprintf(stderr, "  [call-scope] case=%s invariant=valid_fixture expected=clean\n", \
                    (tag));                                                                    \
            failures++;                                                                        \
        }                                                                                      \
    } while (0)

/* The two textual `foo` occurrences have different roles: the first is the
 * invoked callee, while the second is a function value passed as an argument. */
TEST(repro_call_scope_same_spelling_callee_and_argument) {
    static const char source[] = "void foo() {}\n"
                                 "void run(void) { foo(foo); }\n";
    CBMFileResult *r = extract_case("same_spelling", source, CBM_LANG_C, "main.c");
    ASSERT_NOT_NULL(r);
    int failures = 0;
    CHECK_CLEAN("same_spelling", r);
    CHECK_COUNT("same_spelling", "foo_definition", definition_count(r, "foo"), 1);
    CHECK_COUNT("same_spelling", "callee_call", call_count(r, "run", "foo"), 1);
    CHECK_COUNT("same_spelling", "argument_usage_only", usage_count(r, "run", "foo"), 1);
    cbm_free_result(r);
    ASSERT_EQ(failures, 0);
    PASS();
}

/* Nested calls need independent callee identity. The outer call must not hide
 * either its direct function-value argument or the inner call's value argument. */
TEST(repro_call_scope_nested_calls_retain_each_argument) {
    static const char source[] = "const int value = 1;\n"
                                 "void handler() {}\n"
                                 "int inner(int input) { return input; }\n"
                                 "void outer(void (*cb)(), int input) {}\n"
                                 "void run() { outer(handler, inner(value)); }\n";
    CBMFileResult *r = extract_case("nested_calls", source, CBM_LANG_CPP, "main.cpp");
    ASSERT_NOT_NULL(r);
    int failures = 0;
    CHECK_CLEAN("nested_calls", r);
    CHECK_COUNT("nested_calls", "outer_call", call_count(r, "run", "outer"), 1);
    CHECK_COUNT("nested_calls", "inner_call", call_count(r, "run", "inner"), 1);
    CHECK_COUNT("nested_calls", "handler_argument_usage", usage_count(r, "run", "handler"), 1);
    CHECK_COUNT("nested_calls", "value_argument_usage", usage_count(r, "run", "value"), 1);
    CHECK_COUNT("nested_calls", "outer_not_usage", usage_count(r, "run", "outer"), 0);
    CHECK_COUNT("nested_calls", "inner_not_usage", usage_count(r, "run", "inner"), 0);
    cbm_free_result(r);
    ASSERT_EQ(failures, 0);
    PASS();
}

/* A callback body is executable code, not part of the registrar's callee. Its
 * references remain visible even though the lambda is an argument. */
TEST(repro_call_scope_inline_callback_body_usage) {
    static const char source[] = "const int watched = 1;\n"
                                 "template <typename F> void install(F callback) {}\n"
                                 "void run() { install([]() { return watched; }); }\n";
    CBMFileResult *r = extract_case("inline_callback", source, CBM_LANG_CPP, "main.cpp");
    ASSERT_NOT_NULL(r);
    int failures = 0;
    CHECK_CLEAN("inline_callback", r);
    CHECK_COUNT("inline_callback", "registrar_call", call_count(r, "run", "install"), 1);
    CHECK_COUNT("inline_callback", "callback_body_usage", usage_count(r, NULL, "watched"), 1);
    CHECK_COUNT("inline_callback", "registrar_not_usage", usage_count(r, "run", "install"), 0);
    cbm_free_result(r);
    ASSERT_EQ(failures, 0);
    PASS();
}

/* For a member call only `method` is the direct callee. The receiver and
 * arguments are values. For a computed call, both receiver and key are values. */
TEST(repro_call_scope_member_and_computed_components) {
    static const char source[] =
        "struct Receiver { void method(int value) {} void (*slots[4])(int); };\n"
        "Receiver receiver;\n"
        "const int key = 1;\n"
        "const int payload = 1;\n"
        "void run() { receiver.method(payload); receiver.slots[key](payload); }\n";
    CBMFileResult *r = extract_case("member_computed", source, CBM_LANG_CPP, "main.cpp");
    ASSERT_NOT_NULL(r);
    int failures = 0;
    CHECK_CLEAN("member_computed", r);
    CHECK_COUNT("member_computed", "method_call", call_count(r, "run", "method"), 1);
    CHECK_COUNT("member_computed", "receiver_usages", usage_count(r, "run", "receiver"), 2);
    CHECK_COUNT("member_computed", "computed_key_usage", usage_count(r, "run", "key"), 1);
    CHECK_COUNT("member_computed", "argument_usages", usage_count(r, "run", "payload"), 2);
    CHECK_COUNT("member_computed", "terminal_method_not_usage", usage_count(r, "run", "method"), 0);
    cbm_free_result(r);
    ASSERT_EQ(failures, 0);
    PASS();
}

/* Constructor and generic-call syntax must not change argument semantics. The
 * type argument belongs to type-reference extraction; both handler expressions
 * are ordinary value usages. */
TEST(repro_call_scope_constructor_and_generic_arguments) {
    static const char source[] =
        "struct Payload {};\n"
        "class Box { public: Box(void (*callback)()) {} };\n"
        "void handler() {}\n"
        "template <typename T> void accept(void (*callback)()) {}\n"
        "void run() { new Box(handler); accept<Payload>(handler); }\n";
    CBMFileResult *r = extract_case("constructor_generic", source, CBM_LANG_CPP, "main.cpp");
    ASSERT_NOT_NULL(r);
    int failures = 0;
    CHECK_CLEAN("constructor_generic", r);
    CHECK_COUNT("constructor_generic", "constructor_call", call_count(r, "run", "Box"), 1);
    CHECK_COUNT("constructor_generic", "generic_call", call_count(r, "run", "accept"), 1);
    CHECK_COUNT("constructor_generic", "handler_argument_usages", usage_count(r, "run", "handler"),
                2);
    CHECK_COUNT("constructor_generic", "constructor_not_usage", usage_count(r, "run", "Box"), 0);
    CHECK_COUNT("constructor_generic", "generic_callee_not_usage", usage_count(r, "run", "accept"),
                0);
    cbm_free_result(r);
    ASSERT_EQ(failures, 0);
    PASS();
}

TEST(repro_call_scope_c_function_pointer_invocation_and_arguments) {
    static const char source[] = "typedef void (*Callback)(void);\n"
                                 "void handler(void) {}\n"
                                 "void invoke(Callback first, Callback second) {}\n"
                                 "Callback shared = 0;\n"
                                 "void run(void) { invoke(shared, handler); shared(); }\n";
    CBMFileResult *r = extract_case("c_function_pointer", source, CBM_LANG_C, "main.c");
    ASSERT_NOT_NULL(r);
    int failures = 0;
    CHECK_CLEAN("c_function_pointer", r);
    CHECK_COUNT("c_function_pointer", "invoke_call", call_count(r, "run", "invoke"), 1);
    CHECK_COUNT("c_function_pointer", "pointer_call", call_count(r, "run", "shared"), 1);
    CHECK_COUNT("c_function_pointer", "pointer_argument_usage", usage_count(r, "run", "shared"), 1);
    CHECK_COUNT("c_function_pointer", "function_argument_usage", usage_count(r, "run", "handler"),
                1);
    CHECK_COUNT("c_function_pointer", "invoke_not_usage", usage_count(r, "run", "invoke"), 0);
    cbm_free_result(r);
    ASSERT_EQ(failures, 0);
    PASS();
}

TEST(repro_call_scope_cpp_function_pointer_invocation_and_arguments) {
    static const char source[] = "using Callback = void (*)();\n"
                                 "void handler() {}\n"
                                 "void invoke(Callback first, Callback second) {}\n"
                                 "Callback shared = nullptr;\n"
                                 "void run() { invoke(shared, handler); shared(); }\n";
    CBMFileResult *r = extract_case("cpp_function_pointer", source, CBM_LANG_CPP, "main.cpp");
    ASSERT_NOT_NULL(r);
    int failures = 0;
    CHECK_CLEAN("cpp_function_pointer", r);
    CHECK_COUNT("cpp_function_pointer", "invoke_call", call_count(r, "run", "invoke"), 1);
    CHECK_COUNT("cpp_function_pointer", "pointer_call", call_count(r, "run", "shared"), 1);
    CHECK_COUNT("cpp_function_pointer", "pointer_argument_usage", usage_count(r, "run", "shared"),
                1);
    CHECK_COUNT("cpp_function_pointer", "function_argument_usage", usage_count(r, "run", "handler"),
                1);
    CHECK_COUNT("cpp_function_pointer", "invoke_not_usage", usage_count(r, "run", "invoke"), 0);
    cbm_free_result(r);
    ASSERT_EQ(failures, 0);
    PASS();
}

/* Rust macro_invocation is call-like, but its token-tree arguments remain
 * value references and must survive the macro callee's scope. */
TEST(repro_call_scope_rust_macro_argument) {
    static const char source[] = "static WATCHED: i32 = 1;\n"
                                 "macro_rules! probe { ($value:expr) => { $value }; }\n"
                                 "fn run() { probe!(WATCHED); }\n";
    CBMFileResult *r = extract_case("rust_macro", source, CBM_LANG_RUST, "main.rs");
    ASSERT_NOT_NULL(r);
    int failures = 0;
    CHECK_CLEAN("rust_macro", r);
    CHECK_COUNT("rust_macro", "run_definition", definition_count(r, "run"), 1);
    CHECK_COUNT("rust_macro", "macro_call", call_count(r, "run", "probe"), 1);
    CHECK_COUNT("rust_macro", "macro_argument_usage", usage_count(r, "run", "WATCHED"), 1);
    CHECK_COUNT("rust_macro", "macro_callee_not_usage", usage_count(r, "run", "probe"), 0);
    cbm_free_result(r);
    ASSERT_EQ(failures, 0);
    PASS();
}

/* The scope stack was a fixed 64-entry array: the 65th nested function was
 * discarded, so calls in its body inherited the wrong enclosing QN.
 * The later sibling is an independent pop-recovery control: it must remain
 * attributed to itself rather than inheriting any deep or stale scope. */
TEST(repro_scope_stack_preserves_deepest_function) {
    enum { FUNCTION_DEPTH = 65, SOURCE_CAPACITY = 8192 };
    char *source = calloc(SOURCE_CAPACITY, 1);
    ASSERT_NOT_NULL(source);

    size_t used = (size_t)snprintf(source, SOURCE_CAPACITY, "fn target() {}\n");
    for (int depth = 0; depth < FUNCTION_DEPTH && used < SOURCE_CAPACITY; depth++) {
        used +=
            (size_t)snprintf(source + used, SOURCE_CAPACITY - used, "fn f%d() {\n", depth);
    }
    used += (size_t)snprintf(source + used, SOURCE_CAPACITY - used, "target();\n");
    for (int depth = 0; depth < FUNCTION_DEPTH && used < SOURCE_CAPACITY; depth++) {
        used += (size_t)snprintf(source + used, SOURCE_CAPACITY - used, "}\n");
    }
    used += (size_t)snprintf(source + used, SOURCE_CAPACITY - used,
                             "fn sibling() { target(); }\n");
    ASSERT_TRUE(used < SOURCE_CAPACITY);

    CBMFileResult *r = extract_case("deep_scope", source, CBM_LANG_RUST, "deep.rs");
    free(source);
    ASSERT_NOT_NULL(r);
    int failures = 0;
    CHECK_CLEAN("deep_scope", r);
    CHECK_COUNT("deep_scope", "sibling_definition", definition_count(r, "sibling"), 1);
    CHECK_COUNT("deep_scope", "target_call_total", call_count(r, NULL, "target"), 2);
    CHECK_COUNT("deep_scope", "penultimate_scope_not_inherited", call_count(r, "f63", "target"), 0);
    CHECK_COUNT("deep_scope", "deepest_call_attribution", call_count(r, "f64", "target"), 1);
    CHECK_COUNT("deep_scope", "sibling_pop_recovery_control", call_count(r, "sibling", "target"),
                1);
    cbm_free_result(r);
    ASSERT_EQ(failures, 0);
    PASS();
}

/* Declarations and simple assignment targets are not references. True reads
 * remain usages, including the read side of compound assignments and updates.
 * Distinct names prevent one role from falsely satisfying another assertion. */
TEST(repro_usage_declarations_are_not_references) {
    static const char source[] = "int run(int unusedParameter, int usedParameter) {\n"
                                 "  int assignmentOnly;\n"
                                 "  assignmentOnly = 1;\n"
                                 "  int localValue = usedParameter + usedParameter;\n"
                                 "  int compoundValue = 0;\n"
                                 "  compoundValue += 1;\n"
                                 "  int updatedValue = 0;\n"
                                 "  updatedValue++;\n"
                                 "  return localValue + localValue;\n"
                                 "}\n";
    CBMFileResult *r = extract_case("declaration_usage", source, CBM_LANG_C, "main.c");
    ASSERT_NOT_NULL(r);
    int failures = 0;
    CHECK_CLEAN("declaration_usage", r);
    CHECK_COUNT("declaration_usage", "run_definition", definition_count(r, "run"), 1);
    CHECK_COUNT("declaration_usage", "unused_parameter_not_usage",
                usage_count(r, "run", "unusedParameter"), 0);
    CHECK_COUNT("declaration_usage", "assignment_only_binding_not_usage",
                usage_count(r, "run", "assignmentOnly"), 0);
    CHECK_COUNT("declaration_usage", "used_parameter_reads", usage_count(r, "run", "usedParameter"),
                2);
    CHECK_COUNT("declaration_usage", "local_value_reads", usage_count(r, "run", "localValue"), 2);
    CHECK_COUNT("declaration_usage", "compound_assignment_reads_value",
                usage_count(r, "run", "compoundValue"), 1);
    CHECK_COUNT("declaration_usage", "update_reads_value", usage_count(r, "run", "updatedValue"),
                1);
    cbm_free_result(r);
    ASSERT_EQ(failures, 0);
    PASS();
}

SUITE(repro_call_scope_usages) {
    RUN_TEST(repro_call_scope_same_spelling_callee_and_argument);
    RUN_TEST(repro_call_scope_nested_calls_retain_each_argument);
    RUN_TEST(repro_call_scope_inline_callback_body_usage);
    RUN_TEST(repro_call_scope_member_and_computed_components);
    RUN_TEST(repro_call_scope_constructor_and_generic_arguments);
    RUN_TEST(repro_call_scope_c_function_pointer_invocation_and_arguments);
    RUN_TEST(repro_call_scope_cpp_function_pointer_invocation_and_arguments);
    RUN_TEST(repro_call_scope_rust_macro_argument);
    RUN_TEST(repro_scope_stack_preserves_deepest_function);
    RUN_TEST(repro_usage_declarations_are_not_references);
}

#undef CHECK_CLEAN
#undef CHECK_COUNT
