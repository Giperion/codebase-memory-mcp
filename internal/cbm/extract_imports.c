#include "cbm.h"
#include "arena.h" // CBMArena, cbm_arena_strdup/strndup/sprintf
#include "helpers.h"
#include "lang_specs.h"      // CBMLangSpec, cbm_lang_spec
#include "tree_sitter/api.h" // TSNode, ts_node_*
#include "foundation/constants.h"
#include <stdint.h> // uint32_t
#include <string.h>
#include <ctype.h>

/* Local constants for magic number elimination. */
enum {
    /* Nested `#if` branches followed while collecting C includes. */
    C_INCLUDE_NEST_LIMIT = 64,
};

// Helper: strip quotes from a string literal
static char *strip_quotes(CBMArena *a, const char *s) {
    if (!s) {
        return NULL;
    }
    size_t len = strlen(s);
    if (len >= CBM_QUOTE_PAIR && (s[0] == '"' || s[0] == '\'') && s[len - SKIP_ONE] == s[0]) {
        return cbm_arena_strndup(a, s + SKIP_ONE, len - PAIR_LEN);
    }
    return cbm_arena_strdup(a, s);
}

// Helper: get last path component as local name.
// Recognizes every separator used across the supported import syntaxes:
//   '/' and '\\' (include paths), '.' (C# dotted names), '::' (Rust / C++
//   scope).  The last separator of any kind wins, so
//   "std::collections::HashMap" → "HashMap".
static const char *path_last(CBMArena *a, const char *path) {
    if (!path) {
        return NULL;
    }
    const char *last_sep = NULL;
    for (const char *p = path; *p; p++) {
        if (*p == '/' || *p == '.' || *p == ':' || *p == '\\') {
            last_sep = p;
        }
    }
    if (last_sep) {
        return cbm_arena_strdup(a, last_sep + SKIP_ONE);
    }
    return path;
}

// --- Rust imports ---
// use_declaration -> use_list or scoped_use_list

static TSNode rust_import_field(TSNode node, const char *field) {
    return ts_node_child_by_field_name(node, field, (uint32_t)strlen(field));
}

static char *rust_import_node_text_compact(CBMArena *a, TSNode node, const char *source) {
    if (ts_node_is_null(node)) {
        return NULL;
    }
    uint32_t start = ts_node_start_byte(node);
    uint32_t end = ts_node_end_byte(node);
    if (end <= start) {
        return cbm_arena_strdup(a, "");
    }
    char *out = (char *)cbm_arena_alloc(a, (size_t)(end - start) + SKIP_ONE);
    if (!out) {
        return NULL;
    }
    size_t w = 0;
    for (uint32_t i = start; i < end; i++) {
        if (!isspace((unsigned char)source[i])) {
            out[w++] = source[i];
        }
    }
    out[w] = '\0';
    return out;
}

static char *rust_import_join(CBMArena *a, const char *prefix, const char *suffix) {
    if (!prefix || !prefix[0]) {
        return cbm_arena_strdup(a, suffix ? suffix : "");
    }
    if (!suffix || !suffix[0]) {
        return cbm_arena_strdup(a, prefix);
    }
    return cbm_arena_sprintf(a, "%s::%s", prefix, suffix);
}

static bool rust_import_exists(const CBMImportArray *imports, const char *local,
                               const char *module_path) {
    for (int i = 0; i < imports->count; i++) {
        const CBMImport *imp = &imports->items[i];
        if (imp->local_name && imp->module_path && strcmp(imp->local_name, local) == 0 &&
            strcmp(imp->module_path, module_path) == 0) {
            return true;
        }
    }
    return false;
}

static void rust_import_push(CBMExtractCtx *ctx, const char *full, const char *alias) {
    static const char self_suffix[] = "::self";
    CBMArena *a = ctx->arena;
    if (!full || !full[0]) {
        return;
    }

    const char *module_path = full;
    size_t len = strlen(full);
    size_t self_len = sizeof(self_suffix) - SKIP_ONE;
    if (len > self_len && strcmp(full + len - self_len, self_suffix) == 0) {
        module_path = cbm_arena_strndup(a, full, len - self_len);
    }

    const char *local = alias && alias[0] ? alias : path_last(a, module_path);
    if (!local || !local[0]) {
        return;
    }
    bool keyword =
        strcmp(local, "crate") == 0 || strcmp(local, "super") == 0 || strcmp(local, "self") == 0;
    if (keyword && (!alias || !alias[0])) {
        return;
    }
    if (rust_import_exists(&ctx->result->imports, local, module_path)) {
        return;
    }

    CBMImport imp = {.local_name = local, .module_path = module_path};
    cbm_imports_push(&ctx->result->imports, a, imp);
}

static void rust_import_walk(CBMExtractCtx *ctx, TSNode node, const char *prefix) {
    if (ts_node_is_null(node)) {
        return;
    }

    CBMArena *a = ctx->arena;
    const char *kind = ts_node_type(node);
    if (strcmp(kind, "use_list") == 0) {
        uint32_t count = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < count; i++) {
            rust_import_walk(ctx, ts_node_named_child(node, i), prefix);
        }
        return;
    }
    if (strcmp(kind, "scoped_use_list") == 0) {
        char *path = rust_import_node_text_compact(a, rust_import_field(node, "path"), ctx->source);
        char *next_prefix = rust_import_join(a, prefix, path);
        rust_import_walk(ctx, rust_import_field(node, "list"), next_prefix);
        return;
    }
    if (strcmp(kind, "use_as_clause") == 0) {
        char *path = rust_import_node_text_compact(a, rust_import_field(node, "path"), ctx->source);
        char *alias =
            rust_import_node_text_compact(a, rust_import_field(node, "alias"), ctx->source);
        char *full = rust_import_join(a, prefix, path);
        rust_import_push(ctx, full, alias);
        return;
    }
    if (strcmp(kind, "use_wildcard") == 0) {
        TSNode inner =
            ts_node_named_child_count(node) > 0 ? ts_node_named_child(node, 0) : (TSNode){0};
        char *path = rust_import_node_text_compact(a, inner, ctx->source);
        char *base = rust_import_join(a, prefix, path);
        char *full =
            base && base[0] ? cbm_arena_sprintf(a, "%s::*", base) : cbm_arena_strdup(a, "*");
        rust_import_push(ctx, full, NULL);
        return;
    }
    if (strcmp(kind, "line_comment") == 0 || strcmp(kind, "block_comment") == 0) {
        return;
    }

    char *path = rust_import_node_text_compact(a, node, ctx->source);
    char *full = rust_import_join(a, prefix, path);
    rust_import_push(ctx, full, NULL);
}

static void parse_rust_imports(CBMExtractCtx *ctx) {
    TSTreeCursor cursor = ts_tree_cursor_new(ctx->root);
    if (!ts_tree_cursor_goto_first_child(&cursor)) {
        ts_tree_cursor_delete(&cursor);
        return;
    }
    do {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        if (strcmp(ts_node_type(node), "use_declaration") != 0) {
            continue;
        }

        rust_import_walk(ctx, rust_import_field(node, "argument"), "");
    } while (ts_tree_cursor_goto_next_sibling(&cursor));
    ts_tree_cursor_delete(&cursor);
}

// --- C/C++ imports ---
// preproc_include -> path or string_literal

// Find the path node inside a preproc_include node.
static TSNode find_include_path_node(TSNode node) {
    TSNode path_node = ts_node_child_by_field_name(node, TS_FIELD("path"));
    if (ts_node_is_null(path_node)) {
        uint32_t nc = ts_node_child_count(node);
        for (uint32_t j = 0; j < nc; j++) {
            TSNode c = ts_node_child(node, j);
            const char *ck = ts_node_type(c);
            if (strcmp(ck, "string_literal") == 0 || strcmp(ck, "system_lib_string") == 0) {
                return c;
            }
        }
    }
    return path_node;
}

// Strip angle brackets from a system include path (<stdio.h> → stdio.h).
static char *strip_angle_brackets(CBMArena *a, char *path) {
    if (path && path[0] == '<') {
        size_t len = strlen(path);
        if (len > SKIP_ONE && path[len - SKIP_ONE] == '>') {
            return cbm_arena_strndup(a, path + SKIP_ONE, len - PAIR_LEN);
        }
    }
    return path;
}

/* Node kinds that only group file-level items: the branches of `#if` /
 * `#ifdef` (an include guard is one) and the body of `extern "C" { ... }`. */
static bool is_c_include_container(const char *kind) {
    return strcmp(kind, "preproc_if") == 0 || strcmp(kind, "preproc_ifdef") == 0 ||
           strcmp(kind, "preproc_else") == 0 || strcmp(kind, "preproc_elif") == 0 ||
           strcmp(kind, "preproc_elifdef") == 0 || strcmp(kind, "linkage_specification") == 0 ||
           strcmp(kind, "declaration_list") == 0;
}

/* Collect the includes among `parent`'s children, descending into
 * preprocessor branches: every header keeps its includes inside its include
 * guard, so the top level alone gave a guarded header no imports at all. */
static void parse_c_imports_in(CBMExtractCtx *ctx, TSNode parent, int depth) {
    CBMArena *a = ctx->arena;

    TSTreeCursor cursor = ts_tree_cursor_new(parent);
    if (!ts_tree_cursor_goto_first_child(&cursor)) {
        ts_tree_cursor_delete(&cursor);
        return;
    }
    do {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        const char *kind = ts_node_type(node);
        if (strcmp(kind, "preproc_include") != 0) {
            if (depth < C_INCLUDE_NEST_LIMIT && is_c_include_container(kind)) {
                parse_c_imports_in(ctx, node, depth + SKIP_ONE);
            }
            continue;
        }

        TSNode path_node = find_include_path_node(node);
        if (ts_node_is_null(path_node)) {
            continue;
        }

        char *path = strip_quotes(a, cbm_node_text(a, path_node, ctx->source));
        path = strip_angle_brackets(a, path);
        if (!path || !path[0]) {
            continue;
        }

        CBMImport imp = {.local_name = path_last(a, path), .module_path = path};
        cbm_imports_push(&ctx->result->imports, a, imp);
    } while (ts_tree_cursor_goto_next_sibling(&cursor));
    ts_tree_cursor_delete(&cursor);
}

static void parse_c_imports(CBMExtractCtx *ctx) {
    parse_c_imports_in(ctx, ctx->root, 0);
}

// --- Generic import parsing ---

// Try known field names (path/name) to extract import path.
static bool try_generic_path_fields(CBMExtractCtx *ctx, TSNode node) {
    CBMArena *a = ctx->arena;
    static const char *path_fields[] = {"path", "name", NULL};
    for (const char **f = path_fields; *f; f++) {
        TSNode path_node = ts_node_child_by_field_name(node, *f, (uint32_t)strlen(*f));
        if (!ts_node_is_null(path_node)) {
            char *path = strip_quotes(a, cbm_node_text(a, path_node, ctx->source));
            if (path && path[0]) {
                CBMImport imp = {.local_name = path_last(a, path), .module_path = path};
                cbm_imports_push(&ctx->result->imports, a, imp);
            }
            return true;
        }
    }
    return false;
}

// Fallback: extract import path from full node text, stripping keyword and semicolon.
static void generic_import_from_text(CBMExtractCtx *ctx, TSNode node) {
    CBMArena *a = ctx->arena;
    char *text = cbm_node_text(a, node, ctx->source);
    if (!text || !text[0]) {
        return;
    }
    char *space = strchr(text, ' ');
    if (space) {
        text = space + SKIP_ONE;
    }
    size_t len = strlen(text);
    if (len > 0 && text[len - SKIP_ONE] == ';') {
        text[len - SKIP_ONE] = '\0';
    }
    /* Strip surrounding quotes so the module path is a clean filename the resolver can match. */
    text = strip_quotes(a, text);
    if (text && text[0]) {
        CBMImport imp = {.local_name = path_last(a, text), .module_path = text};
        cbm_imports_push(&ctx->result->imports, a, imp);
    }
}

// Find the first descendant node of `type` (DFS, pre-order). Returns true and
// writes *out on the first match.
static bool find_first_descendant_of(TSNode node, const char *type, // NOLINT(misc-no-recursion)
                                     TSNode *out) {
    if (strcmp(ts_node_type(node), type) == 0) {
        *out = node;
        return true;
    }
    uint32_t n = ts_node_named_child_count(node);
    for (uint32_t i = 0; i < n; i++) {
        if (find_first_descendant_of(ts_node_named_child(node, i), type, out)) {
            return true;
        }
    }
    return false;
}

// --- C# imports ---
// tree-sitter-c-sharp models `using System.Text;` as a `using_directive`.
// The namespace path is a `qualified_name`/`identifier` child.  For an alias
// form `using F = System.IO.File;` the directive has a `name` field holding the
// alias identifier `F` and a separate qualified_name on the right of `=` — the
// generic path-field extractor wrongly returns the alias `F`, so we instead
// take the LAST qualified_name/identifier (the real namespace/type), and use
// the `name` field as local_name when present.
static void parse_csharp_imports(CBMExtractCtx *ctx) {
    CBMArena *a = ctx->arena;
    TSTreeCursor cursor = ts_tree_cursor_new(ctx->root);
    if (!ts_tree_cursor_goto_first_child(&cursor)) {
        ts_tree_cursor_delete(&cursor);
        return;
    }
    do {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        if (strcmp(ts_node_type(node), "using_directive") != 0) {
            continue;
        }
        // Find the right-most qualified_name / identifier (the namespace/type),
        // which is the import target even in the alias form `using F = X;`.
        TSNode path_node = node;
        bool found = false;
        uint32_t nc = ts_node_named_child_count(node);
        for (int i = (int)nc - 1; i >= 0; i--) {
            TSNode c = ts_node_named_child(node, (uint32_t)i);
            const char *ck = ts_node_type(c);
            if (strcmp(ck, "qualified_name") == 0 || strcmp(ck, "identifier") == 0 ||
                strcmp(ck, "member_access_expression") == 0) {
                path_node = c;
                found = true;
                break;
            }
        }
        char *path = found ? cbm_node_text(a, path_node, ctx->source) : NULL;
        if (!path || !path[0]) {
            // Fallback to text stripping (handles `using static X;`).
            if (!try_generic_path_fields(ctx, node)) {
                generic_import_from_text(ctx, node);
            }
            continue;
        }
        // Alias name, if any.
        TSNode alias = ts_node_child_by_field_name(node, TS_FIELD("alias"));
        const char *local =
            !ts_node_is_null(alias) ? cbm_node_text(a, alias, ctx->source) : path_last(a, path);
        CBMImport imp = {.local_name = local, .module_path = path};
        cbm_imports_push(&ctx->result->imports, a, imp);
    } while (ts_tree_cursor_goto_next_sibling(&cursor));
    ts_tree_cursor_delete(&cursor);
}

// --- Generic spec-driven imports ---
// For a language that has no dedicated parser above, consume the
// `import_node_types` declared in the language's CBMLangSpec.  Each root-level
// child whose type matches one of those node types is treated as an import:
// first try the known path fields (path/name), then fall back to stripping the
// leading keyword + trailing ';' from the node text.
static bool spec_type_matches(const char **types, const char *kind) {
    if (!types) {
        return false;
    }
    for (const char **t = types; *t; t++) {
        if (strcmp(*t, kind) == 0) {
            return true;
        }
    }
    return false;
}

static void parse_spec_imports(CBMExtractCtx *ctx) {
    const CBMLangSpec *spec = cbm_lang_spec(ctx->language);
    if (!spec || !spec->import_node_types) {
        return;
    }
    TSTreeCursor cursor = ts_tree_cursor_new(ctx->root);
    if (!ts_tree_cursor_goto_first_child(&cursor)) {
        ts_tree_cursor_delete(&cursor);
        return;
    }
    do {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        const char *kind = ts_node_type(node);
        if (!spec_type_matches(spec->import_node_types, kind)) {
            continue;
        }
        if (!try_generic_path_fields(ctx, node)) {
            generic_import_from_text(ctx, node);
        }
    } while (ts_tree_cursor_goto_next_sibling(&cursor));
    ts_tree_cursor_delete(&cursor);
}

// --- Namespace declaration capture ---
// C# puts the file's symbols inside a namespace whose name is NOT reflected in
// the path-based QN scheme.  Capturing it lets the pipeline resolve
// `using App.Utils` to the File node(s) that declare that namespace, which the
// path-derived QN alone cannot.
static void capture_namespace_decl(CBMExtractCtx *ctx) {
    CBMArena *a = ctx->arena;
    static const char *ns_kinds[] = {"namespace_declaration", "file_scoped_namespace_declaration",
                                     NULL};
    TSTreeCursor cursor = ts_tree_cursor_new(ctx->root);
    if (!ts_tree_cursor_goto_first_child(&cursor)) {
        ts_tree_cursor_delete(&cursor);
        return;
    }
    do {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        const char *kind = ts_node_type(node);
        if (!spec_type_matches(ns_kinds, kind)) {
            continue;
        }
        // The namespace name is the first qualified_name / identifier descendant.
        static const char *name_kinds[] = {"qualified_name", "identifier", NULL};
        for (const char **nk = name_kinds; *nk; nk++) {
            TSNode nn = node;
            if (find_first_descendant_of(node, *nk, &nn)) {
                char *ns = cbm_node_text(a, nn, ctx->source);
                if (ns && ns[0]) {
                    ctx->result->namespace_name = ns;
                }
                break;
            }
        }
        if (ctx->result->namespace_name) {
            break;
        }
    } while (ts_tree_cursor_goto_next_sibling(&cursor));
    ts_tree_cursor_delete(&cursor);
}

// --- Main dispatch ---

void cbm_extract_imports(CBMExtractCtx *ctx) {
    switch (ctx->language) {
    case CBM_LANG_CSHARP:
        capture_namespace_decl(ctx);
        parse_csharp_imports(ctx);
        break;
    case CBM_LANG_RUST:
        parse_rust_imports(ctx);
        break;
    case CBM_LANG_C:
    case CBM_LANG_CPP:
        parse_c_imports(ctx);
        break;
    default:
        // No dedicated parser: consume the import_node_types declared in the
        // language's CBMLangSpec generically.
        parse_spec_imports(ctx);
        break;
    }
}
