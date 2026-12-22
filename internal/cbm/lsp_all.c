// lsp_all.c — Compilation unit for all LSP type resolver source files.
// This file includes all LSP sources so they compile as one unit.

#include "lsp/type_rep.c"
#include "lsp/scope.c"
#include "lsp/type_registry.c"
#include "lsp/c_lsp.c"
#include "lsp/generated/c_stdlib_data.c"
#include "lsp/generated/cpp_stdlib_data.c"
#include "lsp/cs_lsp.c"
#include "lsp/generated/cs_stdlib_data.c"
#include "lsp/generated/rust_stdlib_data.c"
#include "lsp/generated/rust_crates_seed.c"
#include "lsp/rust_cargo.c"
#include "lsp/rust_lsp.c"
