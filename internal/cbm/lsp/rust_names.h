#ifndef CBM_LSP_RUST_NAMES_H
#define CBM_LSP_RUST_NAMES_H

#include "rust_lsp.h"
#include "type_rep.h"

/*
 * rust_names — which type of the project a name in a Rust file means.
 *
 * The graph names a type after the file that declares it, while source names it by its crate path, which re-exports
 * shorten: `crate::Node` for a struct of src/node/node.rs. And `impl Node` in another file gives methods whose owner
 * is spelled after that file. Both lead to the one declaration here: by the file's own types, its `use` items, and
 * the only type of that name in the crate.
 */

/* A pseudo definition with the `use` items of a file: embedded_types is "Local=path|Other=path". */
#define CBM_RUST_USES_LABEL "RustUses"

typedef struct RustNames RustNames;

/* `defs` must outlive the result, which lives in `a`; NULL when out of memory. */
RustNames *rust_names_build(CBMArena *a, const CBMRustLSPDef *defs, int def_count);

/* The declared type that `qn`, read in a file of `module_qn`, stands for: "<module>.<name>" or a dotted path.
 * NULL when there is none for sure. */
const char *rust_names_find(RustNames *names, const char *qn, const char *module_qn);

/* `t` with every name in it replaced by the type it stands for; built in `keep`. */
const CBMType *rust_names_in_type(RustNames *names, CBMArena *keep, const CBMType *t, const char *module_qn);

/* Length of the crate's directory in a module QN, 0 when the file is in no "src" of a crate. */
size_t rust_crate_root_len(const char *module_qn);

/* Calls fn("<other spelling>", "<declared type>") for the short spellings a type can be reached by. */
void rust_names_each_alias(RustNames *names, CBMArena *keep, void (*fn)(void *, const char *, const char *), void *ctx);

/* A method the types of std have, too: the name alone says nothing about a type of the project. */
bool rust_common_method(const char *name, size_t len);

/* Can a path call `a::B::name` mean `target_qn`, judged by the names alone? */
typedef enum { RUST_PATH_NO, RUST_PATH_RELATIVE /* crate::, self::, super::, Self:: */, RUST_PATH_NAMED } RustPathFit;
RustPathFit rust_path_fits(const char *callee, const char *target_qn);

#endif /* CBM_LSP_RUST_NAMES_H */
