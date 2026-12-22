#ifndef CBM_LANG_SPECS_H
#define CBM_LANG_SPECS_H

#include "cbm.h"

// One language's node types, as NULL-terminated string arrays.
typedef struct {
    CBMLanguage language;
    const char **function_node_types;
    const char **class_node_types;
    const char **field_node_types;
    const char **call_node_types;
    const char **import_node_types;
    const char **import_from_types;
    const char **branching_node_types;
    const char **variable_node_types;
    const char **assignment_node_types;
    const char **throw_node_types;
    const char **decorator_node_types;
    const TSLanguage *(*ts_factory)(void); // Tree-sitter grammar factory
} CBMLangSpec;

// Returns a NULL-terminated list of node types that wrap conditionally
// compiled alternatives (#if/#ifdef/#else/#elif blocks) for a language, or
// NULL when the grammar has none. A definition inside one is still a member
// of its enclosing scope; its #else twin is a variant of the same definition.
const char **cbm_conditional_block_types(CBMLanguage lang);

// Get the language spec for a given language. Returns NULL for unsupported.
const CBMLangSpec *cbm_lang_spec(CBMLanguage lang);

// Get the TSLanguage* for a given language. Returns NULL for unsupported.
const TSLanguage *cbm_ts_language(CBMLanguage lang);

#endif // CBM_LANG_SPECS_H
