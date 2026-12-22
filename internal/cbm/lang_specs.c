#include "lang_specs.h"
#include "cbm.h"             // CBMLanguage, CBM_LANG_*
#include "tree_sitter/api.h" // TSLanguage

extern const TSLanguage *tree_sitter_c(void);
extern const TSLanguage *tree_sitter_cpp(void);
extern const TSLanguage *tree_sitter_c_sharp(void);
extern const TSLanguage *tree_sitter_rust(void);

// -- Empty sentinel --
static const char *empty_types[] = {NULL};

// ==================== RUST ====================
static const char *rust_func_types[] = {"function_item", "function_signature_item",
                                        "closure_expression", NULL};
static const char *rust_class_types[] = {"struct_item", "enum_item", "union_item", "trait_item",
                                         "type_item",   "impl_item", NULL};
static const char *rust_field_types[] = {"field_declaration", NULL};
static const char *rust_call_types[] = {"call_expression", "macro_invocation", NULL};
static const char *rust_import_types[] = {"use_declaration", "extern_crate_declaration", NULL};
static const char *rust_import_from_types[] = {"use_declaration", NULL};
static const char *rust_branch_types[] = {"if_expression",
                                          "for_expression",
                                          "while_expression",
                                          "loop_expression",
                                          "match_expression",
                                          "match_arm",
                                          NULL};
static const char *rust_var_types[] = {"static_item", "const_item", NULL};
static const char *rust_assign_types[] = {"assignment_expression", "compound_assignment_expr",
                                          NULL};
static const char *rust_decorator_types[] = {"attribute_item", NULL};

// ==================== C++ ====================
static const char *cpp_func_types[] = {"function_definition", "declaration",
                                       "field_declaration",   "template_declaration",
                                       "lambda_expression",   NULL};
static const char *cpp_class_types[] = {"class_specifier", "struct_specifier", "union_specifier",
                                        "enum_specifier",  "type_definition",  NULL};
static const char *cpp_field_types[] = {"field_declaration", NULL};
static const char *cpp_call_types[] = {"call_expression", "new_expression", NULL};
static const char *cpp_import_types[] = {"preproc_include", NULL};
static const char *cpp_branch_types[] = {"if_statement",    "for_statement",    "for_range_loop",
                                         "while_statement", "switch_statement", "case_statement",
                                         "try_statement",   "catch_clause",     NULL};
static const char *cpp_var_types[] = {"declaration", NULL};
/* No update_expression here, unlike C: a bare C++ name can be an implicit-this
 * member, so a local counter's `i++` would bind by name to an unrelated member. */
static const char *cpp_assign_types[] = {"assignment_expression", NULL};
static const char *cpp_throw_types[] = {"throw_statement", NULL};

// ==================== C# ====================
static const char *cs_func_types[] = {
    "destructor_declaration",  "local_function_statement",    "function_pointer_type",
    "constructor_declaration", "anonymous_method_expression", "lambda_expression",
    "method_declaration",      "operator_declaration",        NULL};
static const char *cs_class_types[] = {"class_declaration",
                                       "struct_declaration",
                                       "enum_declaration",
                                       "interface_declaration",
                                       "record_declaration",
                                       "type_declaration",
                                       NULL};
static const char *cs_call_types[] = {"invocation_expression", "object_creation_expression", NULL};
static const char *cs_import_types[] = {"using_directive", "using_statement",
                                        "namespace_declaration", NULL};
static const char *cs_branch_types[] = {
    "if_statement",     "for_statement", "foreach_statement", "while_statement",
    "switch_statement", "try_statement", "catch_clause",      NULL};
static const char *cs_var_types[] = {"field_declaration", "local_declaration_statement", NULL};
static const char *cs_field_types[] = {"field_declaration", "property_declaration", NULL};
/* tree-sitter-c-sharp models `x++`/`++x` as postfix_/prefix_unary_expression
 * (there is no `update_expression` node), so a static field bump like `_count++` must list those
 * node kinds to emit a WRITES. */
static const char *cs_assign_types[] = {"assignment_expression", "postfix_unary_expression",
                                        "prefix_unary_expression", NULL};
static const char *cs_throw_types[] = {"throw_statement", "throw_expression", NULL};
static const char *cs_decorator_types[] = {"attribute", NULL};

// ==================== C ====================
static const char *c_func_types[] = {"function_definition", NULL};
static const char *c_class_types[] = {"struct_specifier", "enum_specifier", "union_specifier",
                                      "type_definition", NULL};
static const char *c_field_types[] = {"field_declaration", NULL};
static const char *c_call_types[] = {"call_expression", NULL};
static const char *c_import_types[] = {"preproc_include", NULL};
static const char *c_branch_types[] = {"if_statement",
                                       "for_statement",
                                       "while_statement",
                                       "do_statement",
                                       "switch_statement",
                                       "case_statement",
                                       NULL};
static const char *c_var_types[] = {"declaration", NULL};
static const char *c_assign_types[] = {"assignment_expression", "update_expression", NULL};

// ==================== SPEC TABLE ====================
// A new language: a CBMLanguage value (cbm.h), its node-type lists above and
// one row here.

static const CBMLangSpec lang_specs[CBM_LANG_COUNT] = {
    [CBM_LANG_C] = {CBM_LANG_C, c_func_types, c_class_types, c_field_types, c_call_types,
                    c_import_types, empty_types, c_branch_types, c_var_types, c_assign_types,
                    empty_types, empty_types, tree_sitter_c},

    [CBM_LANG_CPP] = {CBM_LANG_CPP, cpp_func_types, cpp_class_types, cpp_field_types,
                      cpp_call_types, cpp_import_types, cpp_import_types, cpp_branch_types,
                      cpp_var_types, cpp_assign_types, cpp_throw_types, empty_types,
                      tree_sitter_cpp},

    [CBM_LANG_CSHARP] = {CBM_LANG_CSHARP, cs_func_types, cs_class_types, cs_field_types,
                         cs_call_types, cs_import_types, cs_import_types, cs_branch_types,
                         cs_var_types, cs_assign_types, cs_throw_types, cs_decorator_types,
                         tree_sitter_c_sharp},

    [CBM_LANG_RUST] = {CBM_LANG_RUST, rust_func_types, rust_class_types, rust_field_types,
                       rust_call_types, rust_import_types, rust_import_from_types,
                       rust_branch_types, rust_var_types, rust_assign_types, empty_types,
                       rust_decorator_types, tree_sitter_rust},
};

_Static_assert(sizeof(lang_specs) / sizeof(lang_specs[0]) == CBM_LANG_COUNT,
               "lang_specs array size must match CBM_LANG_COUNT");

/* Conditional-compilation blocks per grammar (the `*_in_field_declaration_list`
 * / `*_in_top_level` forms are aliased to these names by the grammars). */
static const char *c_family_conditional_types[] = {
    "preproc_if", "preproc_ifdef", "preproc_else", "preproc_elif", "preproc_elifdef", NULL};

const char **cbm_conditional_block_types(CBMLanguage lang) {
    switch (lang) {
    case CBM_LANG_C:
    case CBM_LANG_CPP:
    case CBM_LANG_CSHARP:
        return c_family_conditional_types;
    default:
        return NULL;
    }
}

const CBMLangSpec *cbm_lang_spec(CBMLanguage lang) {
    if (lang < 0 || lang >= CBM_LANG_COUNT) {
        return NULL;
    }
    const CBMLangSpec *spec = &lang_specs[lang];
    if (spec->language != lang || !spec->function_node_types) {
        return NULL;
    }
    return spec;
}

const TSLanguage *cbm_ts_language(CBMLanguage lang) {
    const CBMLangSpec *spec = cbm_lang_spec(lang);
    return spec && spec->ts_factory ? spec->ts_factory() : NULL;
}
