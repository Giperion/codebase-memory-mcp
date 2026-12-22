/*
 * lsp_def.h — the definition record the cross-file resolvers consume.
 *
 * The pipeline collects one CBMLSPDef per definition of the project
 * (src/pipeline/pass_lsp_cross.c) and every language's cross-file entry point
 * registers types and functions from them.
 */
#ifndef CBM_LSP_LSP_DEF_H
#define CBM_LSP_LSP_DEF_H

#include "../cbm.h"
#include <stdbool.h>

// Simplified definition for cross-file type/function registration.
// String fields are borrowed (caller owns memory until the cross-file run returns).
typedef struct {
    const char *qualified_name;
    const char *short_name;
    const char *label;          // "Function", "Method", "Type", "Interface"
    const char *receiver_type;  // for methods: receiver type QN (NULL for functions)
    const char *def_module_qn;  // module QN where this def lives (for type text qualification)
    const char *return_types;   // "|"-separated return type texts, e.g. "File *|int"
    const char *embedded_types; // "|"-separated base types as the source spells them
    const char *field_defs;     // "|"-separated "name:type" pairs (e.g. "binder:Binder *|name:int")
    const char **signature_param_types; // borrowed ordered parameter type texts; "?" means unknown
    int signature_param_count;          // number of positional entries above
    bool is_interface;
    CBMLanguage lang; // language of the file that defined this: the per-language registry builds filter on it
    /* C# only: the type's own declared namespace (#2120). */
    const char *namespace_name;
    /* Rust-only raw trait spelling.  The Rust registry canonicalizes this
     * only when it has one exact/unique trait target. */
    const char *trait_qn;
    bool is_rust_impl_relation; // independent type-level impl record (empty impls survive)
    bool is_abstract;           // Rust required trait method; false for defaults
    /* C/C++: the parameter names of the template header around the def,
     * '|'-joined ("?" for a non-type or unnamed one); NULL otherwise. */
    const char *type_params;
} CBMLSPDef;

#endif /* CBM_LSP_LSP_DEF_H */
