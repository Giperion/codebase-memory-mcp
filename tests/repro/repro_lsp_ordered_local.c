/*
 * repro_lsp_ordered_local.c — Behaviour-level checks of positional signatures
 * after a language's local/post-extraction registry refinement.
 *
 * These cases deliberately assert a downstream call target, not merely the
 * extracted metadata.  Passing therefore means the ordered slots
 * survived far enough to change resolver selection/type inference.  Strategy
 * and target checks prevent a raw unique-name fallback from satisfying the
 * oracle accidentally.
 */

#include "test_framework.h"

#include "arena.h"
#include "cbm.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

static bool ends_with(const char *text, const char *suffix) {
    if (!text || !suffix)
        return false;
    size_t text_len = strlen(text);
    size_t suffix_len = strlen(suffix);
    return suffix_len <= text_len && strcmp(text + text_len - suffix_len, suffix) == 0;
}

static void print_resolved_calls(const CBMResolvedCallArray *calls) {
    if (!calls)
        return;
    for (int i = 0; i < calls->count; i++) {
        const CBMResolvedCall *call = &calls->items[i];
        printf("    %s -> %s [%s %.2f kind=%d]\n", call->caller_qn ? call->caller_qn : "(null)",
               call->callee_qn ? call->callee_qn : "(null)",
               call->strategy ? call->strategy : "(null)", call->confidence, (int)call->kind);
    }
}

static bool has_resolved_suffix(const CBMResolvedCallArray *calls, const char *caller_sub,
                                const char *callee_suffix, const char *strategy) {
    if (!calls)
        return false;
    for (int i = 0; i < calls->count; i++) {
        const CBMResolvedCall *call = &calls->items[i];
        if (call->kind != CBM_RESOLVED_INVOCATION || call->confidence < 0.5f || !call->caller_qn ||
            !strstr(call->caller_qn, caller_sub) || !ends_with(call->callee_qn, callee_suffix) ||
            !call->strategy || strcmp(call->strategy, strategy) != 0) {
            continue;
        }
        return true;
    }
    return false;
}

/* A C++ reference return wraps the function declarator in a
 * reference_declarator.  The local signature extractor must still reach the
 * nested parameter list; otherwise `operator[](int)` collapses to arity zero
 * and the exact-arity operator resolver correctly refuses it. */
static const char kCppReferenceReturnOperator[] =
    "struct Item {};\n"
    "struct Vec {\n"
    "    Item& operator[](int index) { static Item item; return item; }\n"
    "};\n"
    "void run(Vec& values) { values[0]; }\n";

static int assert_reference_return_operator_arity(CBMLanguage language, const char *rel_path,
                                                  const char *language_name) {
    CBMFileResult *result =
        cbm_extract_file(kCppReferenceReturnOperator, (int)strlen(kCppReferenceReturnOperator),
                         language, "repro_ordered_local", rel_path, 0, NULL, NULL);
    if (!result || result->has_error) {
        printf("  ordered-local: %s reference-return fixture extraction failed\n", language_name);
        if (result)
            cbm_free_result(result);
        return 1;
    }

    bool counted_signature = false;
    for (int i = 0; i < result->defs.count; i++) {
        const CBMDefinition *definition = &result->defs.items[i];
        if (definition->name && strcmp(definition->name, "operator[]") == 0 &&
            definition->signature_param_count == 1 && definition->signature_param_types &&
            definition->signature_param_types[0] &&
            strcmp(definition->signature_param_types[0], "int") == 0) {
            counted_signature = true;
            break;
        }
    }
    bool resolved =
        has_resolved_suffix(&result->resolved_calls, "run", "operator[]", "lsp_operator");
    if (!counted_signature || !resolved) {
        printf("  ordered-local: %s reference-return operator counted=%d resolved=%d\n",
               language_name, counted_signature, resolved);
        print_resolved_calls(&result->resolved_calls);
    }
    cbm_free_result(result);
    return counted_signature && resolved ? 0 : 1;
}

TEST(repro_lsp_ordered_local_cpp_reference_return_operator_arity) {
    return assert_reference_return_operator_arity(CBM_LANG_CPP, "main.cpp", "C++");
}

/* The shared C-family name resolver permits eight declarator wrappers, but the
 * parameter walk historically stopped after five.  A five-level pointer return
 * therefore produced a named function whose signature silently had arity zero.
 * C and C++ each get a real grammar guard. */
static const char kDeepPointerReturn[] = "int *****deep(int value) { return 0; }\n";

static int assert_deep_pointer_return_arity(CBMLanguage language, const char *rel_path,
                                            const char *language_name) {
    CBMFileResult *result =
        cbm_extract_file(kDeepPointerReturn, (int)strlen(kDeepPointerReturn), language,
                         "repro_ordered_local", rel_path, 0, NULL, NULL);
    if (!result || result->has_error) {
        printf("  ordered-local: %s deep-pointer fixture extraction failed\n", language_name);
        if (result)
            cbm_free_result(result);
        return 1;
    }

    bool found = false;
    for (int i = 0; i < result->defs.count; i++) {
        const CBMDefinition *definition = &result->defs.items[i];
        if (definition->name && strcmp(definition->name, "deep") == 0 &&
            definition->signature_param_count == 1 && definition->signature_param_types &&
            definition->signature_param_types[0] &&
            strcmp(definition->signature_param_types[0], "int") == 0) {
            found = true;
            break;
        }
    }
    if (!found) {
        printf("  ordered-local: %s deep-pointer return lost parameter arity\n", language_name);
    }
    cbm_free_result(result);
    return found ? 0 : 1;
}

TEST(repro_lsp_ordered_local_c_deep_pointer_return_arity) {
    return assert_deep_pointer_return_arity(CBM_LANG_C, "main.c", "C");
}

TEST(repro_lsp_ordered_local_cpp_deep_pointer_return_arity) {
    return assert_deep_pointer_return_arity(CBM_LANG_CPP, "main.cpp", "C++");
}

SUITE(repro_lsp_ordered_local) {
    RUN_TEST(repro_lsp_ordered_local_cpp_reference_return_operator_arity);
    RUN_TEST(repro_lsp_ordered_local_c_deep_pointer_return_arity);
    RUN_TEST(repro_lsp_ordered_local_cpp_deep_pointer_return_arity);
}
