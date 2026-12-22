#include "cbm.h"
#include "callable_sig.h"
#include "arena.h" // CBMArena, cbm_arena_alloc/strdup/sprintf
#include "helpers.h"
#include "lang_specs.h"
#include "foundation/constants.h"
#include "foundation/hash_table.h"
#include "foundation/log.h"      // cbm_log_error
#include "foundation/mem_core.h" // cbm_realloc/cbm_free -- walk_defs stack
#include "extract_node_stack.h"
#include "resolve_stats.h"
#include "tree_sitter/api.h" // TSNode, ts_node_*
#include <stdatomic.h>       // test-seam work counters
#include <stdint.h>          // uint32_t, SIZE_MAX
#include <stdio.h>           // snprintf
#include <stdlib.h>          // malloc/free (child-collection scratch)
#include <string.h>
#include <ctype.h>

#define MAX_BASES 16
#define MAX_BASES_MINUS_1 15
#define MAX_PARAMS CBM_SZ_32
#define MAX_PARAMS_MINUS_1 31
#define MAX_RETURN_TYPES 16
#define MAX_RETURN_TYPES_MINUS_1 15
#define MAX_ATTR_WRAPPERS 16 // stacked C# attribute_list siblings per declaration (#1692)

// Tree traversal limits.
enum {
    DECLARATOR_DEPTH_LIMIT = CBM_DECLARATOR_DEPTH_LIMIT, // shared define in helpers.h
    C_RETURN_WALK_DEPTH = 5,
    /* Declarator nesting around a member name: `char *(*(*tbl[4])(int))(void)`
     * is pointer, function, parens, pointer, function, parens, pointer, array. */
    C_FIELD_DECL_WALK_DEPTH = 16,
    NESTED_CLASS_STACK_CAP = 128,
};

// Null-terminated array allocation: need count + 1 for terminator.
enum { NULL_TERM = 1 };

// String operations.
enum {
    SKIP_CHAR = 1,  // skip one character (dot, quote, prefix)
    FIRST_LINE = 1, // first line number
};

// Return type pair array size.
enum { RT_PAIR_SIZE = 2 };

// Forward declarations
static void extract_func_def(CBMExtractCtx *ctx, TSNode node, const CBMLangSpec *spec);
static void extract_class_def(CBMExtractCtx *ctx, TSNode node, const CBMLangSpec *spec);
static void emit_class_def(CBMExtractCtx *ctx, TSNode node, const CBMLangSpec *spec,
                           const char *kind, char *name);
static void extract_c_typedef(CBMExtractCtx *ctx, TSNode node, const CBMLangSpec *spec);
static void walk_defs(CBMExtractCtx *ctx, TSNode root, const CBMLangSpec *spec);
static void extract_variables(CBMExtractCtx *ctx, TSNode root, const CBMLangSpec *spec);
static void extract_var_names(CBMExtractCtx *ctx, TSNode node);
static void extract_class_variables(CBMExtractCtx *ctx, TSNode class_node, const char *class_qn,
                                    const CBMLangSpec *spec, int fields_from);
static void fence_fields_named_like_methods(CBMExtractCtx *ctx, int methods_from, int fields_from);
static void extract_rust_impl(CBMExtractCtx *ctx, TSNode node, const CBMLangSpec *spec);
static void extract_class_methods(CBMExtractCtx *ctx, TSNode class_node, const char *class_qn,
                                  const CBMLangSpec *spec);
static void extract_class_fields(CBMExtractCtx *ctx, TSNode class_node, const char *class_qn,
                                 const CBMLangSpec *spec);
static TSNode find_class_body(TSNode class_node);
static void extract_enum_members(CBMExtractCtx *ctx, TSNode node, const char *class_qn);

// --- Helpers ---

// Get "name" field from a node
static TSNode func_name_node(TSNode node) {
    return ts_node_child_by_field_name(node, TS_FIELD("name"));
}

bool cbm_cpp_namespace_listed(const char *list, const char *name, size_t len) {
    const char *entry = list;
    while (entry && *entry) {
        size_t entry_len = strlen(entry);
        if (entry_len == len && memcmp(entry, name, len) == 0) {
            return true;
        }
        entry += entry_len + SKIP_ONE;
    }
    return false;
}

size_t cbm_cpp_namespace_names_fill(const CBMExtractCtx *ctx, char *out, size_t cap) {
    size_t used = 0;
    if (ts_node_is_null(ctx->root)) {
        return used;
    }
    TSTreeCursor cursor = ts_tree_cursor_new(ctx->root);
    bool more = ts_tree_cursor_goto_first_child(&cursor);
    while (more) {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        const char *kind = ts_node_type(node);
        if (strcmp(kind, "namespace_identifier") == 0) {
            uint32_t start = ts_node_start_byte(node);
            size_t len = ts_node_end_byte(node) - start;
            const char *text = ctx->source + start;
            if (!out) {
                used += len + SKIP_ONE;
            } else if (used + len + SKIP_ONE < cap && !cbm_cpp_namespace_listed(out, text, len)) {
                memcpy(out + used, text, len);
                used += len;
                out[used++] = '\0';
                out[used] = '\0';
            }
        }
        bool container = cbm_is_namespace_scope_kind(CBM_LANG_CPP, kind) ||
                         strcmp(kind, "nested_namespace_specifier") == 0 ||
                         strcmp(kind, "declaration_list") == 0 ||
                         strcmp(kind, "linkage_specification") == 0 ||
                         strncmp(kind, "preproc_", strlen("preproc_")) == 0;
        if (container && ts_tree_cursor_goto_first_child(&cursor)) {
            continue;
        }
        while (more && !ts_tree_cursor_goto_next_sibling(&cursor)) {
            more = ts_tree_cursor_goto_parent(&cursor);
        }
    }
    ts_tree_cursor_delete(&cursor);
    return used;
}

bool cbm_cpp_file_declares_namespace(CBMExtractCtx *ctx, const char *name) {
    if (!ctx->cpp_namespace_names) {
        CBMArena *a = ctx->scratch ? ctx->scratch : ctx->arena;
        size_t cap = cbm_cpp_namespace_names_fill(ctx, NULL, 0) + SKIP_ONE;
        char *list = cbm_arena_alloc(a, cap);
        if (!list) {
            return false;
        }
        list[0] = '\0';
        cbm_cpp_namespace_names_fill(ctx, list, cap);
        ctx->cpp_namespace_names = list;
    }
    return name && cbm_cpp_namespace_listed(ctx->cpp_namespace_names, name, strlen(name));
}

TSNode cbm_cpp_class_template_scope(TSNode scope, const char *source) {
    TSNode primary = ts_node_child_by_field_name(scope, TS_FIELD("name"));
    TSNode args = ts_node_child_by_field_name(scope, TS_FIELD("arguments"));
    TSNode def = scope;
    while (!ts_node_is_null(def) && strcmp(ts_node_type(def), "function_definition") != 0) {
        def = cbm_node_parent(def);
    }
    TSNode outer = ts_node_is_null(def) ? def : cbm_node_parent(def);
    while (!ts_node_is_null(outer) && !ts_node_is_null(cbm_node_parent(outer)) &&
           strcmp(ts_node_type(cbm_node_parent(outer)), "template_declaration") == 0) {
        outer = cbm_node_parent(outer);
    }
    TSNode params =
        ts_node_is_null(outer) || strcmp(ts_node_type(outer), "template_declaration") != 0
            ? outer
            : ts_node_child_by_field_name(outer, TS_FIELD("parameters"));
    uint32_t count = ts_node_is_null(params) || ts_node_eq(params, outer)
                         ? 0
                         : ts_node_named_child_count(params);
    bool own_parameters = count > 0 && strcmp(ts_node_type(scope), "template_type") == 0 &&
                          !ts_node_is_null(primary) && !ts_node_is_null(args) &&
                          ts_node_named_child_count(args) == count;
    for (uint32_t i = 0; own_parameters && i < count; i++) {
        TSNode param = ts_node_named_child(params, i);
        TSNode name = ts_node_child_by_field_name(param, TS_FIELD("name"));
        name = ts_node_is_null(name) ? ts_node_child_by_field_name(param, TS_FIELD("declarator"))
                                     : name;
        name = ts_node_is_null(name) ? param : name;
        while (ts_node_named_child_count(name) > 0 &&
               strcmp(ts_node_type(name), "identifier") != 0 &&
               strcmp(ts_node_type(name), "type_identifier") != 0) {
            name = ts_node_named_child(name, ts_node_named_child_count(name) - 1);
        }
        TSNode arg = ts_node_named_child(args, i);
        arg = strcmp(ts_node_type(arg), "parameter_pack_expansion") == 0
                  ? ts_node_named_child(arg, 0)
                  : arg;
        uint32_t len = ts_node_end_byte(name) - ts_node_start_byte(name);
        own_parameters =
            !ts_node_is_null(name) && len > 0 &&
            ts_node_end_byte(arg) - ts_node_start_byte(arg) == len &&
            memcmp(source + ts_node_start_byte(arg), source + ts_node_start_byte(name), len) == 0;
    }
    return own_parameters ? primary : scope;
}

// C++: out-of-line method definitions name the function with a qualified
// declarator (`Foo::bar`, or `ns::Foo::bar`). Return every scope segment left
// of the function name, joined by '.' ("Foo", "ns.Foo"),
// or NULL when the declarator is unqualified (a plain free function). Without
// this, an out-of-line definition — whose class body lives declaration-only in a
// header — would be recorded as a free Function with no link to its class.
char *cbm_cpp_out_of_line_parent_class(CBMArena *a, TSNode node, const char *source) {
    // Descend the declarator chain to its qualified_identifier, if any.
    TSNode qid = {0};
    TSNode decl = ts_node_child_by_field_name(node, TS_FIELD("declarator"));
    for (int depth = 0; depth < DECLARATOR_DEPTH_LIMIT && !ts_node_is_null(decl); depth++) {
        const char *dk = ts_node_type(decl);
        if (strcmp(dk, "qualified_identifier") == 0 || strcmp(dk, "scoped_identifier") == 0) {
            if (cbm_c_qualifier_is_recovered(decl)) {
                /* `API RetT name(...)` misread as `RetT::name` (MISSING "::"):
                 * RetT is the return type, not a class. Keep looking for a real
                 * qualifier on the name side. */
                decl = ts_node_child_by_field_name(decl, TS_FIELD("name"));
                continue;
            }
            qid = decl;
            break;
        }
        TSNode inner = ts_node_child_by_field_name(decl, TS_FIELD("declarator"));
        if (ts_node_is_null(inner) && ts_node_named_child_count(decl) > 0) {
            inner = ts_node_named_child(decl, 0);
        }
        if (ts_node_is_null(inner)) {
            break;
        }
        decl = inner;
    }
    if (ts_node_is_null(qid)) {
        return NULL;
    }
    char *path = NULL;
    for (int depth = 0; depth < DECLARATOR_DEPTH_LIMIT && !ts_node_is_null(qid); depth++) {
        TSNode scope = ts_node_child_by_field_name(qid, TS_FIELD("scope"));
        if (ts_node_is_null(scope)) {
            break;
        }
        if (cbm_c_qualifier_is_recovered(qid) ||
            !ts_node_is_null(cbm_find_child_by_kind(qid, "ERROR"))) {
            path = NULL;
        } else {
            char *segment = cbm_node_text(a, cbm_cpp_class_template_scope(scope, source), source);
            if (segment && segment[0]) {
                path = path ? cbm_arena_sprintf(a, "%s.%s", path, segment) : segment;
            }
        }
        TSNode name = ts_node_child_by_field_name(qid, TS_FIELD("name"));
        const char *nk = ts_node_is_null(name) ? "" : ts_node_type(name);
        bool nested =
            strcmp(nk, "qualified_identifier") == 0 || strcmp(nk, "scoped_identifier") == 0;
        TSNode none = {0};
        qid = nested ? name : none;
    }
    return path;
}

// Forward declaration for mutual recursion. Exported (see helpers.h) so the
// unified/calls extractor shares this one resolver — see cbm_resolve_func_name.
TSNode cbm_resolve_func_name(TSNode node, CBMLanguage lang);

static bool is_cpp_template_inner_kind(const char *kind) {
    return strcmp(kind, "function_definition") == 0 || strcmp(kind, "declaration") == 0 ||
           strcmp(kind, "field_declaration") == 0;
}

// C++: find inner function/declaration inside template_declaration.
// Returns the inner node (not the resolved name) to break the recursive cycle.
static TSNode find_cpp_template_inner_node(TSNode node, CBMLanguage lang) {
    if (lang != CBM_LANG_CPP || strcmp(ts_node_type(node), "template_declaration") != 0) {
        return node;
    }

    uint32_t nc = ts_node_named_child_count(node);
    for (uint32_t i = 0; i < nc; i++) {
        TSNode ch = ts_node_named_child(node, i);
        const char *ck = ts_node_type(ch);
        if (is_cpp_template_inner_kind(ck)) {
            return ch;
        }
        if (strcmp(ck, "template_declaration") == 0) {
            TSNode nested = find_cpp_template_inner_node(ch, lang);
            if (!ts_node_is_null(nested) && !ts_node_eq(nested, ch)) {
                return nested;
            }
        }
    }
    TSNode null_node = {0};
    return null_node;
}

// Try C/C++ function_definition declarator name or template unwrap.
static TSNode resolve_func_name_c_family(TSNode *node_ptr, CBMLanguage lang, const char *kind) {
    if (lang == CBM_LANG_CPP && strcmp(kind, "template_declaration") == 0) {
        TSNode inner = find_cpp_template_inner_node(*node_ptr, lang);
        if (!ts_node_is_null(inner)) {
            *node_ptr = inner; /* signal caller to retry */
        }
        TSNode null_node = {0};
        return null_node;
    }
    if ((lang == CBM_LANG_C || lang == CBM_LANG_CPP) && strcmp(kind, "function_definition") == 0) {
        return cbm_resolve_c_declarator_name_node(*node_ptr);
    }
    TSNode null_node = {0};
    return null_node;
}

// Resolve the name node for a function, handling language-specific quirks.
// Uses a loop to handle template_declaration unwrapping (avoids recursion).
TSNode cbm_resolve_func_name(TSNode node, CBMLanguage lang) {
    enum { MAX_TEMPLATE_DEPTH = 2 };
    for (int tmpl_depth = 0; tmpl_depth < MAX_TEMPLATE_DEPTH; tmpl_depth++) {
        const char *kind = ts_node_type(node);

        // C#: an overloaded operator has no name field, its token names it.
        if (lang == CBM_LANG_CSHARP && strcmp(kind, "operator_declaration") == 0) {
            return ts_node_child_by_field_name(node, TS_FIELD("operator"));
        }

        TSNode name = func_name_node(node);

        if (!ts_node_is_null(name)) {
            return name;
        }

        TSNode prev = node;
        TSNode r = resolve_func_name_c_family(&node, lang, kind);
        if (!ts_node_is_null(r)) {
            return r;
        }
        if (ts_node_eq(prev, node)) {
            break; /* else template unwrapped — retry */
        }
    } /* end template depth loop */
    TSNode null_node = {0};
    return null_node;
}

// Check if a node is a comment node type.
static bool is_comment_node(const char *kind) {
    return strcmp(kind, "comment") == 0 || strcmp(kind, "block_comment") == 0 ||
           strcmp(kind, "line_comment") == 0;
}

/* ── Doc comments ─────────────────────────────────────────────────────────
 * A definition's doc is the comment RUN directly above it, not only the one
 * comment node before it:
 *   - a run is contiguous (no blank line) and of one marker style;
 *   - it sits above the item's attributes (Rust), its declaration (C#) or its
 *     typedef (C);
 *   - a comment on the previous code's last line is that code's trailing
 *     comment, and a Rust inner doc documents the module, never the item;
 *   - a nearer plain comment does not hide a doc-style comment directly above;
 *   - a run a blank line away is detached unless it is doc-style, and a run with no letter or digit
 * (a banner) is no doc;
 *   - the whole run is kept: the node's properties buffer grows with the doc.
 * Fields, variables, enum members and macros get the same doc, and a Rust file
 * its inner docs (on the File node).
 *
 * Leading trivia is read from the parent's child array, kept in a small
 * per-file memo: tree-sitter has no parent pointers, so ts_node_parent and
 * ts_node_prev_sibling are O(position), and one lookup per member of an
 * N-member class body cost O(N^2) (65,536 fields in one dotnet test class). */

enum {
    DOC_SPAN_COMMENT = 1,
    DOC_SPAN_ATTR = 2,
    DOC_SPAN_INIT_CAP = 8,
    DOC_SPAN_GROW = 2,
    DOC_MEMO_SLOTS = 8, /* parents whose child arrays stay cached */
    DOC_MEMO_WIDE = 32, /* a level wider than this is cached while descending */
    DOC_BISECT = 2,
};

/* Comment marker families (the slash forms are spelled out in words so this
 * comment does not nest). */
typedef enum {
    DOC_CS_OTHER = 0,  /* another family (--, ;, %) */
    DOC_CS_LINE,       /* slash-slash, or four and more slashes */
    DOC_CS_LINE_DOC,   /* slash-slash-slash */
    DOC_CS_LINE_BANG,  /* slash-slash-bang */
    DOC_CS_BLOCK,      /* plain block, empty block, star-banner block */
    DOC_CS_BLOCK_DOC,  /* slash-star-star */
    DOC_CS_BLOCK_BANG, /* slash-star-bang */
    DOC_CS_HASH,       /* hash */
} doc_style_t;

/* One trivia element as a byte span. erow is the EFFECTIVE end row: a node
 * that ends at column 0 (a Rust line_comment includes its newline) ends on the
 * row before. */
typedef struct {
    uint32_t sb;
    uint32_t eb;
    uint32_t srow;
    uint32_t erow;
    uint8_t kind;
    uint8_t style;
} doc_span_t;

typedef struct {
    doc_span_t *items; /* trivia directly before the anchor, in source order */
    int count;
    int cap;
    bool failed;        /* a missing span must not become shared documentation */
    bool code_before;   /* a non-trivia sibling precedes items[0] */
    uint32_t code_erow; /* ... its effective end row */
} doc_trivia_t;

static CBMArena *doc_scratch(CBMExtractCtx *ctx) {
    return ctx->scratch ? ctx->scratch : ctx->arena;
}

static uint32_t doc_erow(TSNode n) {
    TSPoint s = ts_node_start_point(n);
    TSPoint e = ts_node_end_point(n);
    return (e.column == 0 && e.row > s.row) ? e.row - SKIP_ONE : e.row;
}

static bool doc_has_prefix(const char *p, uint32_t n, const char *lit) {
    size_t len = strlen(lit);
    return n >= len && memcmp(p, lit, len) == 0;
}

static doc_style_t doc_style_of(const char *src, uint32_t sb, uint32_t eb) {
    const char *p = src + sb;
    uint32_t n = eb > sb ? eb - sb : 0;
    if (doc_has_prefix(p, n, "////")) {
        return DOC_CS_LINE;
    }
    if (doc_has_prefix(p, n, "///")) {
        return DOC_CS_LINE_DOC;
    }
    if (doc_has_prefix(p, n, "//!")) {
        return DOC_CS_LINE_BANG;
    }
    if (doc_has_prefix(p, n, "//")) {
        return DOC_CS_LINE;
    }
    if (doc_has_prefix(p, n, "/**/") || doc_has_prefix(p, n, "/***")) {
        return DOC_CS_BLOCK;
    }
    if (doc_has_prefix(p, n, "/**")) {
        return DOC_CS_BLOCK_DOC;
    }
    if (doc_has_prefix(p, n, "/*!")) {
        return DOC_CS_BLOCK_BANG;
    }
    if (doc_has_prefix(p, n, "/*")) {
        return DOC_CS_BLOCK;
    }
    return doc_has_prefix(p, n, "#") ? DOC_CS_HASH : DOC_CS_OTHER;
}

/* Languages whose toolchain has a doc-comment syntax distinct from a plain
 * comment (rustdoc, C# XML docs, Doxygen). */
static bool doc_lang_has_doc_syntax(CBMLanguage lang) {
    switch (lang) {
    case CBM_LANG_RUST:
    case CBM_LANG_C:
    case CBM_LANG_CPP:
    case CBM_LANG_CSHARP:
        return true;
    default:
        return false;
    }
}

static bool doc_style_is_doc(CBMLanguage lang, int style) {
    switch (lang) {
    case CBM_LANG_C:
    case CBM_LANG_CPP:
        return style == DOC_CS_LINE_DOC || style == DOC_CS_LINE_BANG || style == DOC_CS_BLOCK_DOC ||
               style == DOC_CS_BLOCK_BANG;
    case CBM_LANG_RUST:
    case CBM_LANG_CSHARP:
        return style == DOC_CS_LINE_DOC || style == DOC_CS_BLOCK_DOC;
    default:
        return doc_lang_has_doc_syntax(lang) && style == DOC_CS_BLOCK_DOC;
    }
}

static uint8_t doc_trivia_kind(CBMLanguage lang, const char *kind) {
    if (is_comment_node(kind)) {
        return DOC_SPAN_COMMENT;
    }
    /* A Rust #[attr] is a sibling between the doc and the item. */
    if (lang == CBM_LANG_RUST && strcmp(kind, "attribute_item") == 0) {
        return DOC_SPAN_ATTR;
    }
    return 0;
}

static doc_span_t doc_span_of(TSNode n, const char *src, uint8_t kind) {
    doc_span_t sp;
    sp.sb = ts_node_start_byte(n);
    sp.eb = ts_node_end_byte(n);
    sp.srow = ts_node_start_point(n).row;
    sp.erow = doc_erow(n);
    sp.kind = kind;
    sp.style = (uint8_t)(kind == DOC_SPAN_COMMENT ? doc_style_of(src, sp.sb, sp.eb) : DOC_CS_OTHER);
    return sp;
}

static void doc_push_span(CBMArena *a, doc_trivia_t *t, const doc_span_t *sp) {
    if (t->count == t->cap) {
        int ncap = t->cap ? t->cap * DOC_SPAN_GROW : DOC_SPAN_INIT_CAP;
        doc_span_t *grown = (doc_span_t *)cbm_arena_alloc(a, (size_t)ncap * sizeof(doc_span_t));
        if (!grown) {
            t->failed = true;
            return;
        }
        if (t->count > 0) {
            memcpy(grown, t->items, (size_t)t->count * sizeof(doc_span_t));
        }
        t->items = grown;
        t->cap = ncap;
    }
    t->items[t->count++] = *sp;
}

/* A non-trivia sibling before the anchor: trivia seen so far are not its. */
static void doc_note_code(doc_trivia_t *t, TSNode code) {
    t->count = 0;
    t->code_before = true;
    t->code_erow = doc_erow(code);
}

/* The memo: the child arrays of the last few parents looked up. A node's index
 * is a binary search on start bytes, and its parent is found by descending
 * from the deepest cached ancestor (the root is always reachable): the same
 * answers as the tree-sitter calls, O(log N) per lookup on wide levels. */
typedef struct {
    TSNode node;
    TSNode *kids;
    uint32_t *kid_sb;
    uint32_t n;
    uint32_t cap;
    uint32_t stamp;
    bool used;
} doc_memo_ent_t;

typedef struct {
    doc_memo_ent_t ent[DOC_MEMO_SLOTS];
    uint32_t clock;
} doc_memo_t;

/* The cached entry of `parent`, or the slot to reuse for it (unused first,
 * else least recently used). */
static doc_memo_ent_t *doc_memo_slot(doc_memo_t *m, TSNode parent, bool *hit) {
    doc_memo_ent_t *victim = &m->ent[0];
    for (int i = 0; i < DOC_MEMO_SLOTS; i++) {
        doc_memo_ent_t *e = &m->ent[i];
        if (e->used && ts_node_eq(e->node, parent)) {
            *hit = true;
            return e;
        }
        if (victim->used && (!e->used || e->stamp < victim->stamp)) {
            victim = e;
        }
    }
    *hit = false;
    return victim;
}

/* Fill `e` with the children of `parent`; false when the arrays cannot grow. */
static bool doc_memo_fill(CBMArena *a, doc_memo_ent_t *e, TSNode parent) {
    uint32_t n = ts_node_child_count(parent);
    if (n > e->cap) {
        TSNode *kids = (TSNode *)cbm_arena_alloc(a, (size_t)n * sizeof(TSNode));
        uint32_t *sb = (uint32_t *)cbm_arena_alloc(a, (size_t)n * sizeof(uint32_t));
        if (!kids || !sb) {
            e->used = false;
            return false;
        }
        e->kids = kids;
        e->kid_sb = sb;
        e->cap = n;
    }
    uint32_t k = 0;
    TSTreeCursor cur = ts_tree_cursor_new(parent);
    if (ts_tree_cursor_goto_first_child(&cur)) {
        do {
            e->kids[k] = ts_tree_cursor_current_node(&cur);
            e->kid_sb[k] = ts_node_start_byte(e->kids[k]);
            k++;
        } while (k < n && ts_tree_cursor_goto_next_sibling(&cur));
    }
    ts_tree_cursor_delete(&cur);
    cbm_resolve_stats_add(CBM_RESOLVE_STAT_SYNTAX_CHILD_STEPS, k);
    e->node = parent;
    e->n = k;
    e->used = true;
    return true;
}

static const doc_memo_ent_t *doc_memo_get(CBMExtractCtx *ctx, TSNode parent) {
    CBMArena *a = doc_scratch(ctx);
    if (!ctx->doc_memo) {
        doc_memo_t *fresh = (doc_memo_t *)cbm_arena_alloc(a, sizeof(doc_memo_t));
        if (!fresh) {
            return NULL;
        }
        memset(fresh, 0, sizeof(*fresh));
        ctx->doc_memo = fresh;
    }
    doc_memo_t *m = (doc_memo_t *)ctx->doc_memo;
    m->clock++;
    bool hit = false;
    doc_memo_ent_t *e = doc_memo_slot(m, parent, &hit);
    if (!hit && !doc_memo_fill(a, e, parent)) {
        return NULL;
    }
    e->stamp = m->clock;
    return e;
}

/* Index of `node` among the cached children, or -1. */
static int doc_memo_index(const doc_memo_ent_t *e, TSNode node) {
    uint32_t s = ts_node_start_byte(node);
    uint32_t lo = 0;
    uint32_t hi = e->n;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) / DOC_BISECT);
        if (e->kid_sb[mid] < s) {
            lo = mid + SKIP_ONE;
        } else {
            hi = mid;
        }
    }
    for (uint32_t i = lo; i < e->n && e->kid_sb[i] == s; i++) {
        if (ts_node_eq(e->kids[i], node)) {
            return (int)i;
        }
    }
    return CBM_NOT_FOUND;
}

/* Index of the cached child whose byte range contains `node`, or -1. */
static int doc_memo_containing(const doc_memo_ent_t *e, TSNode node) {
    uint32_t s = ts_node_start_byte(node);
    uint32_t en = ts_node_end_byte(node);
    uint32_t lo = 0;
    uint32_t hi = e->n;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) / DOC_BISECT);
        if (e->kid_sb[mid] <= s) {
            lo = mid + SKIP_ONE;
        } else {
            hi = mid;
        }
    }
    for (int i = (int)lo - SKIP_ONE; i >= 0; i--) {
        TSNode kid = e->kids[i];
        uint32_t ke = ts_node_end_byte(kid);
        if (ke >= en && (ke > e->kid_sb[i] || ts_node_eq(kid, node))) {
            return i;
        }
        if (ke <= s && e->kid_sb[i] < s) {
            break;
        }
    }
    return CBM_NOT_FOUND;
}

/* The deepest cached node that contains `node` (the node itself excluded). */
static const doc_memo_ent_t *doc_memo_ancestor(const doc_memo_t *m, TSNode node) {
    const doc_memo_ent_t *best = NULL;
    uint32_t ns = ts_node_start_byte(node);
    uint32_t ne = ts_node_end_byte(node);
    for (int i = 0; m && i < DOC_MEMO_SLOTS; i++) {
        const doc_memo_ent_t *e = &m->ent[i];
        if (!e->used || ts_node_eq(e->node, node)) {
            continue;
        }
        uint32_t es = ts_node_start_byte(e->node);
        uint32_t ee = ts_node_end_byte(e->node);
        if (es <= ns && ne <= ee &&
            (!best || ee - es < ts_node_end_byte(best->node) - ts_node_start_byte(best->node))) {
            best = e;
        }
    }
    return best;
}

/* ts_node_parent() through the memo: descend from the deepest cached ancestor,
 * binary search on wide levels (cached on the way), linear on narrow ones. */
static TSNode doc_parent(CBMExtractCtx *ctx, TSNode node) {
    if (ts_node_eq(node, ctx->root)) {
        TSNode none = {0};
        return none;
    }
    const doc_memo_ent_t *e = doc_memo_ancestor((const doc_memo_t *)ctx->doc_memo, node);
    if (!e) {
        e = doc_memo_get(ctx, ctx->root);
    } else {
        /* Use keeps it cached: a wide root evicted by its children's narrow lists is listed
         * again every few definitions. */
        ((doc_memo_ent_t *)e)->stamp = ++((doc_memo_t *)ctx->doc_memo)->clock;
    }
    while (e) {
        int k = doc_memo_containing(e, node);
        if (k < 0) {
            break;
        }
        TSNode cur = e->kids[k];
        if (ts_node_eq(cur, node)) {
            return e->node;
        }
        e = NULL;
        while (!ts_node_is_null(cur)) {
            if (ts_node_child_count(cur) > DOC_MEMO_WIDE) {
                e = doc_memo_get(ctx, cur);
                break;
            }
            TSNode next = ts_node_child_with_descendant(cur, node);
            if (ts_node_is_null(next)) {
                break;
            }
            if (ts_node_eq(next, node)) {
                return cur;
            }
            cur = next;
        }
    }
    return cbm_node_parent(node); /* not reachable through the memo */
}

/* Trivia before the child at index mk of a cached child array. */
static void doc_collect_cached(CBMExtractCtx *ctx, const doc_memo_ent_t *me, int mk,
                               doc_trivia_t *t) {
    int j = mk - SKIP_ONE;
    while (j >= 0 && doc_trivia_kind(ctx->language, ts_node_type(me->kids[j]))) {
        j--;
    }
    if (j >= 0) {
        doc_note_code(t, me->kids[j]);
    }
    for (int i = j + SKIP_ONE; i < mk; i++) {
        uint8_t kind = doc_trivia_kind(ctx->language, ts_node_type(me->kids[i]));
        doc_span_t sp = doc_span_of(me->kids[i], ctx->source, kind);
        doc_push_span(doc_scratch(ctx), t, &sp);
    }
}

/* The same without the memo (its arrays could not be allocated): one cursor
 * pass over the parent. False when `anchor` is not among its children. */
static bool doc_collect_cursor(CBMExtractCtx *ctx, TSNode parent, TSNode anchor, doc_trivia_t *t) {
    bool found = false;
    TSTreeCursor cur = ts_tree_cursor_new(parent);
    if (ts_tree_cursor_goto_first_child(&cur)) {
        do {
            TSNode ch = ts_tree_cursor_current_node(&cur);
            if (ts_node_eq(ch, anchor)) {
                found = true;
                break;
            }
            uint8_t kind = doc_trivia_kind(ctx->language, ts_node_type(ch));
            if (kind) {
                doc_span_t sp = doc_span_of(ch, ctx->source, kind);
                doc_push_span(doc_scratch(ctx), t, &sp);
            } else {
                doc_note_code(t, ch);
            }
        } while (ts_tree_cursor_goto_next_sibling(&cur));
    }
    ts_tree_cursor_delete(&cur);
    return found;
}

/* Leading trivia of `anchor`, in source order. */
static void doc_collect_trivia(CBMExtractCtx *ctx, TSNode anchor, doc_trivia_t *t) {
    memset(t, 0, sizeof(*t));
    TSNode parent = doc_parent(ctx, anchor);
    if (ts_node_is_null(parent)) {
        return;
    }
    const doc_memo_ent_t *me = doc_memo_get(ctx, parent);
    int mk = me ? doc_memo_index(me, anchor) : CBM_NOT_FOUND;
    bool found = mk >= 0;
    if (found) {
        doc_collect_cached(ctx, me, mk, t);
    } else {
        found = doc_collect_cursor(ctx, parent, anchor, t);
    }
    if (!found) {
        bool failed = t->failed;
        memset(t, 0, sizeof(*t));
        t->failed = failed;
    }
}

/* UTF-8 bytes of the banner characters (see doc_has_words). */
enum {
    DOC_U8_ASCII_END = 0x80,
    DOC_U8_CONT_MASK = 0xC0, /* 10xxxxxx: continuation byte */
    DOC_U8_CONT = 0x80,
    DOC_U8_LATIN1 = 0xC2,      /* lead byte of U+0080..U+00BF */
    DOC_U8_MIDDLE_DOT = 0xB7,  /* U+00B7 */
    DOC_U8_U2000 = 0xE2,       /* lead byte of U+2000..U+2FFF */
    DOC_U8_PUNCT = 0x80,       /* U+2000..U+203F */
    DOC_U8_DASH_FIRST = 0x90,  /* U+2010 hyphen */
    DOC_U8_BULLET_LAST = 0xA7, /* U+2027 hyphenation point */
    DOC_U8_BOX_FIRST = 0x94,   /* U+2500 box drawing */
    DOC_U8_SHAPES_LAST = 0x97, /* U+25FF, end of the geometric shapes */
    DOC_U8_LATIN1_LEN = 2,
    DOC_U8_U2000_LEN = 3,
};

static bool doc_banner_char(const unsigned char *p, size_t left) {
    if (left >= DOC_U8_LATIN1_LEN && p[0] == DOC_U8_LATIN1 && p[SKIP_ONE] == DOC_U8_MIDDLE_DOT) {
        return true;
    }
    if (left < DOC_U8_U2000_LEN || p[0] != DOC_U8_U2000) {
        return false;
    }
    if (p[SKIP_ONE] >= DOC_U8_BOX_FIRST && p[SKIP_ONE] <= DOC_U8_SHAPES_LAST) {
        return true;
    }
    return p[SKIP_ONE] == DOC_U8_PUNCT && p[PAIR_LEN] >= DOC_U8_DASH_FIRST &&
           p[PAIR_LEN] <= DOC_U8_BULLET_LAST;
}

/* A comment with no letter or digit is a divider or banner, not documentation.
 * Any non-ASCII character counts as a letter except the ones banners are drawn
 * with: U+00B7, the dashes and bullets U+2010..U+2027, and the box-drawing,
 * block and geometric-shape characters U+2500..U+25FF. */
static bool doc_has_words(const char *s, size_t n) {
    const unsigned char *u = (const unsigned char *)s;
    for (size_t i = 0; i < n; i++) {
        if (u[i] < DOC_U8_ASCII_END) {
            if (isalnum(u[i])) {
                return true;
            }
        } else if ((u[i] & DOC_U8_CONT_MASK) != DOC_U8_CONT && !doc_banner_char(u + i, n - i)) {
            return true;
        }
    }
    return false;
}

/* Text of items[first..last]: one comment keeps its exact bytes; several are
 * joined by newlines, each without its own trailing newline. NULL when nothing
 * is left or when no comment has a letter or digit. */
static const char *doc_run_text(CBMExtractCtx *ctx, const doc_trivia_t *t, int first, int last) {
    const char *src = ctx->source;
    int kept = 0;
    bool words = false;
    size_t total = 0;
    for (int k = first; k <= last; k++) {
        const doc_span_t *sp = &t->items[k];
        if (sp->kind != DOC_SPAN_COMMENT) {
            continue;
        }
        total += (size_t)(sp->eb - sp->sb) + SKIP_ONE;
        words = words || doc_has_words(src + sp->sb, sp->eb - sp->sb);
        kept++;
    }
    if (kept == 0 || !words) {
        return NULL;
    }
    char *buf = (char *)cbm_arena_alloc(ctx->arena, total + SKIP_ONE);
    if (!buf) {
        return NULL;
    }
    size_t w = 0;
    for (int k = first; k <= last; k++) {
        const doc_span_t *sp = &t->items[k];
        if (sp->kind != DOC_SPAN_COMMENT) {
            continue;
        }
        uint32_t eb = sp->eb;
        while (kept > SKIP_ONE && eb > sp->sb &&
               (src[eb - SKIP_ONE] == '\n' || src[eb - SKIP_ONE] == '\r')) {
            eb--;
        }
        if (w > 0) {
            buf[w++] = '\n';
        }
        memcpy(buf + w, src + sp->sb, eb - sp->sb);
        w += eb - sp->sb;
    }
    buf[w] = '\0';
    return buf;
}

/* Index of the comment nearest the item, above its Rust attributes, or -1. */
static int doc_nearest_comment(const doc_trivia_t *t) {
    int k = t->count - SKIP_ONE;
    while (k >= 0 && t->items[k].kind == DOC_SPAN_ATTR) {
        k--;
    }
    return (k >= 0 && t->items[k].kind == DOC_SPAN_COMMENT) ? k : CBM_NOT_FOUND;
}

/* A nearer plain comment does not hide a doc-style comment directly above it
 * (a doc block, then `// NOLINT`): the index of that doc comment, else `near`. */
static int doc_prefer_doc_style(CBMLanguage lang, const doc_trivia_t *t, int near) {
    if (!doc_lang_has_doc_syntax(lang) || doc_style_is_doc(lang, t->items[near].style)) {
        return near;
    }
    for (int j = near - SKIP_ONE; j >= 0; j--) {
        const doc_span_t *sp = &t->items[j];
        if (t->items[j + SKIP_ONE].srow > sp->erow + SKIP_ONE) {
            break; /* a blank line */
        }
        if (sp->kind == DOC_SPAN_ATTR) {
            continue;
        }
        if (sp->kind != DOC_SPAN_COMMENT) {
            break;
        }
        if (doc_style_is_doc(lang, sp->style)) {
            return j;
        }
    }
    return near;
}

/* First index of the run that ends at `near`: contiguous, one style, not the
 * previous code's trailing comment. */
static int doc_run_first(const doc_trivia_t *t, int near) {
    int style = t->items[near].style;
    int first = near;
    for (int j = near - SKIP_ONE; j >= 0; j--) {
        const doc_span_t *sp = &t->items[j];
        if (sp->kind != DOC_SPAN_COMMENT || t->items[j + SKIP_ONE].srow > sp->erow + SKIP_ONE) {
            break; /* an attribute or a blank line ends the run */
        }
        if (sp->style != style) {
            break;
        }
        if (j == 0 && t->code_before && sp->srow == t->code_erow) {
            break;
        }
        first = j;
    }
    return first;
}

/* The doc of an anchor from its leading trivia. */
static const char *doc_from_trivia(CBMExtractCtx *ctx, const doc_trivia_t *t,
                                   uint32_t anchor_srow) {
    CBMLanguage lang = ctx->language;
    int near = t->items ? doc_nearest_comment(t) : CBM_NOT_FOUND;
    if (near < 0) {
        return NULL;
    }
    near = doc_prefer_doc_style(lang, t, near);
    int style = t->items[near].style;
    if (lang == CBM_LANG_RUST && (style == DOC_CS_LINE_BANG || style == DOC_CS_BLOCK_BANG)) {
        return NULL; /* an inner doc: it documents the enclosing module */
    }
    if (near == 0 && t->code_before && t->items[0].srow == t->code_erow) {
        return NULL; /* the previous code's trailing comment */
    }
    uint32_t next_row = near + SKIP_ONE < t->count ? t->items[near + SKIP_ONE].srow : anchor_srow;
    bool detached = next_row > t->items[near].erow + SKIP_ONE;
    if (detached && !doc_style_is_doc(lang, style)) {
        return NULL;
    }
    return doc_run_text(ctx, t, doc_run_first(t, near), near);
}

static const char *doc_for_anchor_status(CBMExtractCtx *ctx, TSNode anchor, bool *complete) {
    doc_trivia_t t;
    doc_collect_trivia(ctx, anchor, &t);
    if (complete) {
        *complete = !t.failed;
    }
    return doc_from_trivia(ctx, &t, ts_node_start_point(anchor).row);
}

static const char *doc_for_anchor(CBMExtractCtx *ctx, TSNode anchor) {
    return doc_for_anchor_status(ctx, anchor, NULL);
}

static bool doc_kind_is(TSNode n, const char *kind) {
    return !ts_node_is_null(n) && strcmp(ts_node_type(n), kind) == 0;
}

/* C#: a field is documented above its field declaration, a top-level
 * function above its global statement. */
static TSNode doc_anchor_csharp(CBMExtractCtx *ctx, TSNode cur) {
    if (doc_kind_is(cur, "variable_declarator")) {
        TSNode p = doc_parent(ctx, cur);
        if (doc_kind_is(p, "variable_declaration")) {
            cur = p;
        }
    }
    if (doc_kind_is(cur, "variable_declaration")) {
        TSNode p = doc_parent(ctx, cur);
        if (doc_kind_is(p, "field_declaration") || doc_kind_is(p, "event_field_declaration")) {
            cur = p;
        }
    }
    TSNode p = doc_parent(ctx, cur);
    return doc_kind_is(p, "global_statement") ? p : cur;
}

/* C family: `typedef struct X {..} Y;` and `struct X {..} v;` are documented
 * above the declaration. Only a specifier WITH a body is a definition; a
 * bodiless one is a usage. */
static TSNode doc_anchor_c(CBMExtractCtx *ctx, TSNode cur) {
    if ((doc_kind_is(cur, "struct_specifier") || doc_kind_is(cur, "enum_specifier") ||
         doc_kind_is(cur, "union_specifier") || doc_kind_is(cur, "class_specifier")) &&
        !ts_node_is_null(ts_node_child_by_field_name(cur, TS_FIELD("body")))) {
        TSNode p = doc_parent(ctx, cur);
        if (doc_kind_is(p, "type_definition") || doc_kind_is(p, "declaration")) {
            return p;
        }
    }
    return cur;
}

/* The node whose leading comments document `node`. */
static TSNode doc_anchor(CBMExtractCtx *ctx, TSNode node) {
    switch (ctx->language) {
    case CBM_LANG_CSHARP:
        return doc_anchor_csharp(ctx, node);
    case CBM_LANG_C:
    case CBM_LANG_CPP:
        return doc_anchor_c(ctx, node);
    default:
        return node;
    }
}

/* ── Doc entry points ── */

/* Doc of a Function/Method/Class-like definition. */
static const char *extract_docstring(CBMExtractCtx *ctx, TSNode node) {
    return doc_for_anchor(ctx, doc_anchor(ctx, node));
}

/* Doc of a Field, Variable, enum member or Macro. */
static const char *extract_member_docstring_status(CBMExtractCtx *ctx, TSNode node,
                                                   bool *complete) {
    if (!doc_lang_has_doc_syntax(ctx->language)) {
        if (complete) {
            *complete = true;
        }
        return NULL;
    }
    return doc_for_anchor_status(ctx, doc_anchor(ctx, node), complete);
}

static const char *extract_member_docstring(CBMExtractCtx *ctx, TSNode node) {
    return extract_member_docstring_status(ctx, node, NULL);
}

/* Rust inner docs (//! and the bang block) before the first item. */
static const char *doc_rust_inner(CBMExtractCtx *ctx) {
    doc_trivia_t t;
    memset(&t, 0, sizeof(t));
    TSTreeCursor cur = ts_tree_cursor_new(ctx->root);
    if (ts_tree_cursor_goto_first_child(&cur)) {
        do {
            TSNode ch = ts_tree_cursor_current_node(&cur);
            const char *k = ts_node_type(ch);
            if (is_comment_node(k)) {
                doc_span_t sp = doc_span_of(ch, ctx->source, DOC_SPAN_COMMENT);
                if (sp.style == DOC_CS_LINE_BANG || sp.style == DOC_CS_BLOCK_BANG) {
                    doc_push_span(doc_scratch(ctx), &t, &sp);
                }
                continue;
            }
            if (strcmp(k, "inner_attribute_item") != 0) {
                break; /* the first item: the inner docs are over */
            }
        } while (ts_tree_cursor_goto_next_sibling(&cur));
    }
    ts_tree_cursor_delete(&cur);
    return t.count > 0 ? doc_run_text(ctx, &t, 0, t.count - SKIP_ONE) : NULL;
}

/* A file's own doc, for its File node: the Rust inner docs. */
static const char *extract_module_doc(CBMExtractCtx *ctx) {
    return ctx->language == CBM_LANG_RUST ? doc_rust_inner(ctx) : NULL;
}

// Count the attributes inside a C# `attribute_list` node.
static int count_modifier_annotations(TSNode modifiers, const CBMLangSpec *spec) {
    int count = 0;
    uint32_t mc = ts_node_child_count(modifiers);
    for (uint32_t mi = 0; mi < mc; mi++) {
        TSNode mchild = ts_node_child(modifiers, mi);
        if (cbm_kind_in_set(mchild, spec->decorator_node_types)) {
            count++;
        }
    }
    return count;
}

// Find every wrapper child that holds attributes for languages where they are
// nested under an intermediate node rather than being a prev-sibling (C#
// `attribute_list`, which contains `attribute` nodes).
//
// C# attribute stacks are NOT a single wrapper: each bracketed group (`[Foo]`,
// `[Bar]`, ...) compiles to its own `attribute_list` node, so `[A] [B] [C]`
// above a declaration produces three separate `attribute_list` siblings among
// that declaration's children. All children are scanned by kind, not just the
// first (#1692). Writes up to `max` wrapper nodes into `out`; returns how many
// were found.
static int find_attribute_wrappers(TSNode node, CBMLanguage lang, TSNode *out, int max) {
    if (lang != CBM_LANG_CSHARP) {
        return 0;
    }
    return cbm_find_children_by_kind(node, "attribute_list", out, max);
}

static bool node_text_is(TSNode n, const char *source, const char *word) {
    size_t len = strlen(word);
    return ts_node_end_byte(n) - ts_node_start_byte(n) == len &&
           memcmp(source + ts_node_start_byte(n), word, len) == 0;
}

/* C# visibility is a keyword on the declaration, not the case of its first
 * letter. Exported = reachable from another assembly: `public`, or `protected`
 * (`protected internal` too, but not `private protected`). `private` and
 * `internal` are not. Without an access keyword, interface members are public,
 * and so is an explicit interface implementation (`void IFoo.M()`); anything
 * else gets the language default (private member or internal type), which is not
 * exported. */
static bool cs_is_exported(TSNode decl, const char *source) {
    bool pub = false;
    bool prot = false;
    bool priv = false;
    bool any = false;
    uint32_t n = ts_node_is_null(decl) ? 0 : ts_node_child_count(decl);
    for (uint32_t i = 0; i < n; i++) {
        TSNode m = ts_node_child(decl, i);
        if (strcmp(ts_node_type(m), "modifier") != 0) {
            continue;
        }
        pub |= node_text_is(m, source, "public");
        prot |= node_text_is(m, source, "protected");
        priv |= node_text_is(m, source, "private");
        any |= pub || prot || priv || node_text_is(m, source, "internal");
    }
    if (any) {
        return pub || (prot && !priv);
    }
    if (!ts_node_is_null(cbm_find_child_by_kind(decl, "explicit_interface_specifier"))) {
        return true;
    }
    TSNode body = cbm_node_parent(decl);
    TSNode owner = ts_node_is_null(body) ? body : cbm_node_parent(body);
    if (ts_node_is_null(owner)) {
        return false;
    }
    const char *ok = ts_node_type(owner);
    return strcmp(ok, "interface_declaration") == 0;
}

/* is_exported of a definition declared by `decl`: C# reads the access
 * keywords, every other language keeps the name rule of cbm_is_exported. */
static bool def_is_exported(const CBMExtractCtx *ctx, TSNode decl, const char *name) {
    if (ctx->language == CBM_LANG_CSHARP) {
        return cs_is_exported(decl, ctx->source);
    }
    return cbm_is_exported(name, ctx->language);
}

// Count direct children of `node` that are decorator/annotation nodes.
static int count_child_decorators(TSNode node, const CBMLangSpec *spec) {
    int count = 0;
    uint32_t cc = ts_node_child_count(node);
    for (uint32_t ci = 0; ci < cc; ci++) {
        TSNode child = ts_node_child(node, ci);
        if (cbm_kind_in_set(child, spec->decorator_node_types)) {
            count++;
        }
    }
    return count;
}

// Collect direct-child decorator texts into result[] starting at idx.
static int collect_child_decorators(CBMArena *a, TSNode node, const char *source,
                                    const CBMLangSpec *spec, const char **result, int idx,
                                    int max) {
    uint32_t cc = ts_node_child_count(node);
    for (uint32_t ci = 0; ci < cc && idx < max; ci++) {
        TSNode child = ts_node_child(node, ci);
        if (cbm_kind_in_set(child, spec->decorator_node_types)) {
            result[idx++] = cbm_node_text(a, child, source);
        }
    }
    return idx;
}

// Collect decorator texts from a modifiers node into result array starting at idx.
static int collect_modifier_decorators(CBMArena *a, TSNode modifiers, const char *source,
                                       const CBMLangSpec *spec, const char **result, int idx,
                                       int max) {
    uint32_t mc = ts_node_child_count(modifiers);
    for (uint32_t mi = 0; mi < mc && idx < max; mi++) {
        TSNode mchild = ts_node_child(modifiers, mi);
        if (cbm_kind_in_set(mchild, spec->decorator_node_types)) {
            result[idx++] = cbm_node_text(a, mchild, source);
        }
    }
    return idx;
}

/* Comments are NAMED nodes in tree-sitter, so a comment interleaved in a
 * decorator run would end the walk and silently drop every decorator above it.
 * Documenting a decorator must not make it disappear from the graph, so treat
 * comments as transparent — like the anonymous tokens already skipped below.
 * (is_comment_node() is defined above, near the docstring helpers.) */
static const char **extract_decorators(CBMArena *a, TSNode node, const char *source,
                                       CBMLanguage lang, const CBMLangSpec *spec) {
    if (!spec->decorator_node_types || !spec->decorator_node_types[0]) {
        return NULL;
    }

    int count = 0;
    TSNode prev = ts_node_prev_sibling(node);
    while (!ts_node_is_null(prev)) {
        if (cbm_kind_in_set(prev, spec->decorator_node_types)) {
            count++;
        } else if (ts_node_is_named(prev) && !is_comment_node(ts_node_type(prev))) {
            /* A real preceding construct ends the decorator run. Anonymous
             * tokens and comments are skipped so the decorator is still seen. */
            break;
        }
        prev = ts_node_prev_sibling(prev);
    }

    TSNode wrappers[MAX_ATTR_WRAPPERS];
    int wn = 0;
    int mod_count = 0;
    int child_count = 0;
    if (count == 0) {
        wn = find_attribute_wrappers(node, lang, wrappers, MAX_ATTR_WRAPPERS);
        for (int w = 0; w < wn; w++) {
            mod_count += count_modifier_annotations(wrappers[w], spec);
        }
        /* An attribute may also hang directly under the definition node (no
         * wrapper, no prev-sibling). */
        if (mod_count == 0) {
            child_count = count_child_decorators(node, spec);
        }
    }

    int total = count + mod_count + child_count;
    if (total == 0) {
        return NULL;
    }

    const char **result =
        (const char **)cbm_arena_alloc(a, sizeof(const char *) * (total + NULL_TERM));
    if (!result) {
        return NULL;
    }

    int idx = 0;
    prev = ts_node_prev_sibling(node);
    while (!ts_node_is_null(prev) && idx < count) {
        if (cbm_kind_in_set(prev, spec->decorator_node_types)) {
            result[idx++] = cbm_node_text(a, prev, source);
        } else if (ts_node_is_named(prev) && !is_comment_node(ts_node_type(prev))) {
            break;
        }
        prev = ts_node_prev_sibling(prev);
    }
    for (int w = 0; w < wn && mod_count > 0; w++) {
        idx = collect_modifier_decorators(a, wrappers[w], source, spec, result, idx, total);
    }
    if (child_count > 0) {
        idx = collect_child_decorators(a, node, source, spec, result, idx, total);
    }
    result[idx] = NULL;
    return result;
}

/* Rust: mark a function as a test when it carries a test attribute (#855).
 * cbm's test detection is otherwise file-path-based (cbm_is_test_file:
 * *_test.rs / test_*), so inline #[test]/#[tokio::test] functions inside a
 * regular .rs file are indexed as ordinary Functions (is_test=false) and leak
 * past the store.c `is_test != 1` filter into graph/agent context. The
 * attribute_item text extract_decorators stores is the bracketed form
 * ("#[test]", "#[tokio::test]", "#[tokio::test(...)]", ...). */
static bool rust_def_is_test(const char *const *decorators) {
    if (!decorators) {
        return false;
    }
    for (int i = 0; decorators[i]; i++) {
        const char *d = decorators[i];
        /* Path-qualified async/param test macros (substring match, robust to the
         * optional argument list and the surrounding #[ ]). */
        if (strstr(d, "tokio::test") || strstr(d, "async_std::test") ||
            strstr(d, "actix_rt::test") || strstr(d, "test_case::case")) {
            return true;
        }
        /* Bare #[test] / #[test(...)]: match the bracketed path exactly so we do
         * NOT match the unrelated #[test_case::case] (handled above) or a
         * hypothetical #[test_crate]. */
        if (strstr(d, "#[test]") || strstr(d, "#[test(")) {
            return true;
        }
    }
    return false;
}

// Extract base class name text from a single base_class child node.
static char *extract_cpp_base_text(CBMArena *a, TSNode bc, const char *source) {
    const char *bk = ts_node_type(bc);
    if (strcmp(bk, "access_specifier") == 0) {
        return NULL;
    }
    if (strcmp(bk, "type_identifier") == 0 || strcmp(bk, "qualified_identifier") == 0 ||
        strcmp(bk, "scoped_identifier") == 0) {
        /* A qualified base may embed a template_type in its `name` field
         * (e.g. `std::vector<T>`), so the raw text carries `<...>` args.
         * Strip the generic argument list to keep the bare qualified name. */
        char *t = cbm_node_text(a, bc, source);
        if (t) {
            char *angle = strchr(t, '<');
            if (angle) {
                *angle = '\0';
            }
        }
        return t;
    }
    if (strcmp(bk, "template_type") == 0) {
        TSNode tname = ts_node_child_by_field_name(bc, TS_FIELD("name"));
        if (!ts_node_is_null(tname)) {
            return cbm_node_text(a, tname, source);
        }
    }
    return NULL;
}

// Extract base classes from a C++ base_class_clause node.
static const char **extract_cpp_base_classes(CBMArena *a, TSNode clause, const char *source) {
    const char *bases[MAX_BASES];
    int base_count = 0;
    uint32_t bnc = ts_node_named_child_count(clause);
    for (uint32_t bi = 0; bi < bnc && base_count < MAX_BASES_MINUS_1; bi++) {
        char *text = extract_cpp_base_text(a, ts_node_named_child(clause, bi), source);
        if (text && text[0]) {
            bases[base_count++] = text;
        }
    }
    if (base_count > 0) {
        const char **result =
            (const char **)cbm_arena_alloc(a, (base_count + NULL_TERM) * sizeof(const char *));
        if (result) {
            for (int j = 0; j < base_count; j++) {
                result[j] = bases[j];
            }
            result[base_count] = NULL;
            return result;
        }
    }
    return NULL;
}

// Build a single-element NULL-terminated base class array.
static const char **make_single_base(CBMArena *a, const char *text) {
    if (!text || !text[0]) {
        return NULL;
    }
    const char **result = (const char **)cbm_arena_alloc(a, sizeof(const char *) * RT_PAIR_SIZE);
    if (result) {
        result[0] = text;
        result[SKIP_CHAR] = NULL;
    }
    return result;
}

// Search children for a child matching one of the base_types and return its text as single base.
static const char **find_base_from_children(CBMArena *a, TSNode node, const char *source,
                                            const char **base_types) {
    uint32_t count = ts_node_child_count(node);
    for (uint32_t i = 0; i < count; i++) {
        TSNode child = ts_node_child(node, i);
        const char *ck = ts_node_type(child);
        for (const char **t = base_types; *t; t++) {
            if (strcmp(ck, *t) == 0) {
                const char **r = make_single_base(a, cbm_node_text(a, child, source));
                if (r) {
                    return r;
                }
            }
        }
    }
    return NULL;
}

/* Extract text from a single C# base_list named child, stripping generic args. */
static const char *extract_csharp_base_child_text(CBMArena *a, TSNode bc, const char *source) {
    const char *bk = ts_node_type(bc);
    char *text = NULL;
    if (strcmp(bk, "identifier") == 0 || strcmp(bk, "generic_name") == 0 ||
        strcmp(bk, "qualified_name") == 0) {
        text = cbm_node_text(a, bc, source);
    } else {
        TSNode inner = ts_node_named_child(bc, 0);
        if (!ts_node_is_null(inner)) {
            text = cbm_node_text(a, inner, source);
        }
    }
    /* A generic base keeps its arity per path segment (`Box<string>` is Box`1,
     * `Outer<int>.Inner` is Outer`1.Inner), the form a generic type's QN
     * carries (emit_class_def), so `: Box<T>` and `: Box` name two types. */
    return text && text[0] ? cbm_csharp_arity_name(a, text) : NULL;
}

/* Collect bases from a single base_list node into an arena-allocated array. */
static const char **collect_csharp_bases(CBMArena *a, TSNode base_list, const char *source) {
    const char *bases[MAX_BASES];
    int base_count = 0;
    uint32_t bnc = ts_node_named_child_count(base_list);
    for (uint32_t bi = 0; bi < bnc && base_count < MAX_BASES_MINUS_1; bi++) {
        const char *text =
            extract_csharp_base_child_text(a, ts_node_named_child(base_list, bi), source);
        if (text) {
            bases[base_count++] = text;
        }
    }
    if (base_count == 0) {
        return NULL;
    }
    const char **result =
        (const char **)cbm_arena_alloc(a, (base_count + NULL_TERM) * sizeof(const char *));
    if (!result) {
        return NULL;
    }
    for (int j = 0; j < base_count; j++) {
        result[j] = bases[j];
    }
    result[base_count] = NULL;
    return result;
}

/* C# base_list: iterate children, find base_list node, extract bases. */
static const char **extract_csharp_base_list(CBMArena *a, TSNode node, const char *source,
                                             uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
        TSNode child = ts_node_child(node, i);
        if (strcmp(ts_node_type(child), "base_list") != 0) {
            continue;
        }
        const char **result = collect_csharp_bases(a, child, source);
        if (result) {
            return result;
        }
    }
    return NULL;
}

static const char **extract_base_classes(CBMArena *a, TSNode node, const char *source) {
    // C/C++: handle base_class_clause
    uint32_t count = ts_node_child_count(node);
    for (uint32_t i = 0; i < count; i++) {
        TSNode child = ts_node_child(node, i);
        if (strcmp(ts_node_type(child), "base_class_clause") == 0) {
            const char **result = extract_cpp_base_classes(a, child, source);
            if (result) {
                return result;
            }
        }
    }

    // C#: explicit base_list handler
    const char **csharp_result = extract_csharp_base_list(a, node, source, count);
    if (csharp_result) {
        return csharp_result;
    }

    // Fallback: search for common base class node types as children
    static const char *base_types[] = {"argument_list", NULL};
    return find_base_from_children(a, node, source, base_types);
}

// Classify class label from AST node kind
static const char *class_label_for_kind(const char *kind) {
    if (strcmp(kind, "interface_declaration") == 0 || strcmp(kind, "trait_item") == 0) {
        return "Interface";
    }
    if (strcmp(kind, "enum_specifier") == 0 || strcmp(kind, "enum_declaration") == 0 ||
        strcmp(kind, "enum_item") == 0) {
        return "Enum";
    }
    if (strcmp(kind, "type_item") == 0 || strcmp(kind, "type_definition") == 0) {
        return "Type";
    }
    return "Class";
}

// --- Parameter type extraction ---

// Builtin types we skip (not useful as USES_TYPE targets).
static bool is_builtin_type(const char *name) {
    static const char *builtins[] = {
        "int",       "int8",       "int16",     "int32",   "int64",   "uint",      "uint8",
        "uint16",    "uint32",     "uint64",    "float",   "float32", "float64",   "double",
        "string",    "str",        "bool",      "boolean", "byte",    "rune",      "void",
        "None",      "any",        "interface", "object",  "Object",  "error",     "uintptr",
        "complex64", "complex128", "number",    "bigint",  "symbol",  "undefined", "null",
        "char",      "short",      "long",      "i8",      "i16",     "i32",       "i64",
        "u8",        "u16",        "u32",       "u64",     "f32",     "f64",       "usize",
        "isize",     "self",       "Self",      "cls",     "type",    "Int",       "Int8",
        "Int16",     "Int32",      "Int64",     "UInt",    "UInt8",   "UInt16",    "UInt32",
        "UInt64",    "Float",      "Double",    "String",  "Bool",    "Boolean",   "Byte",
        "Short",     "Long",       "Char",      "Unit",    "Void",    "Any",       "Nothing",
        "Dynamic",   NULL};
    for (const char **b = builtins; *b; b++) {
        if (strcmp(name, *b) == 0) {
            return true;
        }
    }
    return false;
}

// Clean a type name: strip *, &, [], ..., generics
static char *clean_type_name(CBMArena *a, const char *raw) {
    if (!raw || !raw[0]) {
        return NULL;
    }
    const char *s = raw;
    // Skip leading whitespace, ":", "*", "&", "[]", "..."
    while (*s == ' ' || *s == '\t' || *s == ':' || *s == '*' || *s == '&' || *s == '[' ||
           *s == ']' || *s == '.') {
        s++;
    }
    if (!*s) {
        return NULL;
    }
    // Find end: stop at <, [, or whitespace
    size_t len = 0;
    while (s[len] && s[len] != '<' && s[len] != '[' && s[len] != ' ') {
        len++;
    }
    if (len == 0) {
        return NULL;
    }
    char *result = cbm_arena_alloc(a, len + NULL_TERM);
    memcpy(result, s, len);
    result[len] = '\0';
    return result;
}

// Extract param_names from a parameter list node.
// Returns NULL-terminated arena-allocated array.
// Extract the parameter name from a single parameter AST node.
static char *resolve_param_name(CBMArena *a, TSNode param, const char *source) {
    const char *pk = ts_node_type(param);

    if (strcmp(pk, "parameter_declaration") == 0) {
        TSNode nm = ts_node_child_by_field_name(param, TS_FIELD("name"));
        if (!ts_node_is_null(nm)) {
            return cbm_node_text(a, nm, source);
        }
        return NULL;
    }
    if (strcmp(pk, "identifier") == 0) {
        return cbm_node_text(a, param, source);
    }
    if (strcmp(pk, "parameter") == 0) {
        TSNode nm = ts_node_child_by_field_name(param, TS_FIELD("name"));
        if (ts_node_is_null(nm)) {
            nm = ts_node_child_by_field_name(param, TS_FIELD("pattern"));
        }
        if (!ts_node_is_null(nm)) {
            if (strcmp(ts_node_type(nm), "identifier") == 0) {
                return cbm_node_text(a, nm, source);
            }
        }
    }
    return NULL;
}

static const char **extract_param_names(CBMArena *a, TSNode params, const char *source) {
    if (ts_node_is_null(params)) {
        return NULL;
    }

    const char *names[MAX_PARAMS];
    int count = 0;

    uint32_t nc = ts_node_child_count(params);
    for (uint32_t i = 0; i < nc && count < MAX_PARAMS_MINUS_1; i++) {
        TSNode param = ts_node_child(params, i);
        if (ts_node_is_null(param) || !ts_node_is_named(param)) {
            continue;
        }

        char *name_text = resolve_param_name(a, param, source);

        if (name_text && name_text[0]) {
            names[count++] = name_text;
        }
    }

    if (count == 0) {
        return NULL;
    }

    const char **result =
        (const char **)cbm_arena_alloc(a, (count + NULL_TERM) * sizeof(const char *));
    for (int i = 0; i < count; i++) {
        result[i] = names[i];
    }
    result[count] = NULL;
    return result;
}

// Clean a type text and add to types array if valid.
static void add_cleaned_type(CBMArena *a, const char **types, int *count, char *type_text) {
    if (!type_text || !type_text[0]) {
        return;
    }
    char *cleaned = clean_type_name(a, type_text);
    if (cleaned && cleaned[0]) {
        types[(*count)++] = cleaned;
    }
}

// Extract the types of a parameter_list result node.
static void extract_multi_return(CBMArena *a, TSNode rt_node, const char *source,
                                 const char **types, int *count) {
    uint32_t nc = ts_node_child_count(rt_node);
    for (uint32_t i = 0; i < nc && *count < MAX_RETURN_TYPES_MINUS_1; i++) {
        TSNode child = ts_node_child(rt_node, i);
        if (ts_node_is_null(child) || !ts_node_is_named(child)) {
            continue;
        }
        if (strcmp(ts_node_type(child), "parameter_declaration") == 0) {
            TSNode tn = ts_node_child_by_field_name(child, TS_FIELD("type"));
            if (!ts_node_is_null(tn)) {
                add_cleaned_type(a, types, count, cbm_node_text(a, tn, source));
            }
        } else {
            add_cleaned_type(a, types, count, cbm_node_text(a, child, source));
        }
    }
}

// Build a NULL-terminated arena-allocated string array from a types buffer.
static const char **build_type_array(CBMArena *a, const char **types, int count) {
    if (count == 0) {
        return NULL;
    }
    const char **result =
        (const char **)cbm_arena_alloc(a, (count + NULL_TERM) * sizeof(const char *));
    for (int i = 0; i < count; i++) {
        result[i] = types[i];
    }
    result[count] = NULL;
    return result;
}

// Extract return_types from a return type node.
// Returns NULL-terminated arena-allocated array.
static const char **extract_return_types(CBMArena *a, TSNode rt_node, const char *source) {
    if (ts_node_is_null(rt_node)) {
        return NULL;
    }

    const char *types[MAX_RETURN_TYPES];
    int count = 0;

    if (strcmp(ts_node_type(rt_node), "parameter_list") == 0) {
        extract_multi_return(a, rt_node, source, types, &count);
    } else {
        add_cleaned_type(a, types, &count, cbm_node_text(a, rt_node, source));
    }

    return build_type_array(a, types, count);
}

// Check if a param node type is a generic parameter-like node.
static bool is_generic_param_kind(const char *pk) {
    return strcmp(pk, "parameter") == 0 || strcmp(pk, "parameter_declaration") == 0 ||
           strcmp(pk, "variadic_parameter") == 0;
}

// Resolve parameter type text for a single param node.
static char *resolve_param_type_text(CBMArena *a, TSNode param, const char *source) {
    const char *pk = ts_node_type(param);

    // Generic: parameter-like nodes with "type" field
    if (is_generic_param_kind(pk)) {
        TSNode tn = ts_node_child_by_field_name(param, TS_FIELD("type"));
        if (!ts_node_is_null(tn)) {
            return cbm_node_text(a, tn, source);
        }
    }
    return NULL;
}

// Add a cleaned, deduplicated type to the types array.
static void add_dedup_type(CBMArena *a, const char **types, int *count, char *type_text) {
    if (!type_text || !type_text[0]) {
        return;
    }
    char *cleaned = clean_type_name(a, type_text);
    if (!cleaned || !cleaned[0] || is_builtin_type(cleaned)) {
        return;
    }
    for (int j = 0; j < *count; j++) {
        if (strcmp(types[j], cleaned) == 0) {
            return;
        }
    }
    types[(*count)++] = cleaned;
}

static const char **extract_param_types(CBMArena *a, TSNode params, const char *source) {
    if (ts_node_is_null(params)) {
        return NULL;
    }

    const char *types[MAX_PARAMS];
    int count = 0;

    uint32_t nc = ts_node_child_count(params);
    for (uint32_t i = 0; i < nc && count < MAX_PARAMS_MINUS_1; i++) {
        TSNode param = ts_node_child(params, i);
        if (ts_node_is_null(param) || !ts_node_is_named(param)) {
            continue;
        }
        add_dedup_type(a, types, &count, resolve_param_type_text(a, param, source));
    }

    if (count == 0) {
        return NULL;
    }

    const char **result =
        (const char **)cbm_arena_alloc(a, (count + NULL_TERM) * sizeof(const char *));
    for (int i = 0; i < count; i++) {
        result[i] = types[i];
    }
    result[count] = NULL;
    return result;
}

/* Internal, occurrence-preserving signature extraction.  `param_types` above is
 * the legacy USES_TYPE projection: it intentionally drops builtins and
 * duplicate types.  Semantic call resolution needs a different contract — one
 * type entry per source-level call argument, in declaration order. */
static const char signature_unknown_type[] = "?";

static bool is_signature_implicit_receiver(TSNode param) {
    const char *pk = ts_node_type(param);

    /* These grammar nodes describe a receiver supplied by member-call syntax,
     * not an argument at the call site. */
    return strcmp(pk, "self_parameter") == 0 ||
           strcmp(pk, "explicit_object_parameter_declaration") == 0;
}

static bool is_signature_non_parameter(TSNode param, const char *source, CBMLanguage lang) {
    const char *pk = ts_node_type(param);
    if (strcmp(pk, "comment") == 0 || strcmp(pk, "line_comment") == 0 ||
        strcmp(pk, "block_comment") == 0 || strcmp(pk, "attribute_item") == 0 ||
        strcmp(pk, "inner_attribute_item") == 0 || strcmp(pk, "attribute_specifier") == 0 ||
        strcmp(pk, "attribute_declaration") == 0 || strcmp(pk, "annotation") == 0 ||
        strcmp(pk, "type_parameters") == 0 || strcmp(pk, "type_parameter_declaration") == 0) {
        return true;
    }

    /* In C-family declarations `(void)` means zero parameters.  The grammar
     * exposes `void` as a named primitive_type child rather than a parameter. */
    if ((lang == CBM_LANG_C || lang == CBM_LANG_CPP) && strcmp(pk, "primitive_type") == 0) {
        uint32_t start = ts_node_start_byte(param);
        uint32_t end = ts_node_end_byte(param);
        return end - start == 4 && strncmp(source + start, "void", 4) == 0;
    }
    return false;
}

/* Resolve the full source spelling where the legacy resolver has no supported
 * case (defaulted C++ parameters, etc.).
 * This deliberately does not clean or deduplicate the text. */
static char *resolve_signature_param_type_text(CBMArena *a, TSNode param, const char *source) {
    TSNode type_node = ts_node_child_by_field_name(param, TS_FIELD("type"));
    if (!ts_node_is_null(type_node)) {
        char *type_text = cbm_node_text(a, type_node, source);
        if (type_text && type_text[0]) {
            return type_text;
        }
    }
    return resolve_param_type_text(a, param, source);
}

static const char **extract_signature_param_types(CBMArena *a, TSNode params, const char *source,
                                                  CBMLanguage lang, int *out_count) {
    *out_count = 0;
    if (ts_node_is_null(params)) {
        return NULL;
    }

    const char *types[MAX_PARAMS];
    uint32_t nc = ts_node_child_count(params);
    for (uint32_t i = 0; i < nc && *out_count < MAX_PARAMS_MINUS_1; i++) {
        TSNode param = ts_node_child(params, i);
        if (ts_node_is_null(param) || !ts_node_is_named(param) ||
            is_signature_non_parameter(param, source, lang)) {
            continue;
        }
        if (is_signature_implicit_receiver(param)) {
            continue;
        }

        char *type_text = resolve_signature_param_type_text(a, param, source);
        const char *entry = type_text && type_text[0] ? type_text : signature_unknown_type;
        types[(*out_count)++] = entry;
    }

    if (*out_count == 0) {
        return NULL;
    }
    const char **result =
        (const char **)cbm_arena_alloc(a, (size_t)(*out_count + NULL_TERM) * sizeof(const char *));
    if (!result) {
        *out_count = 0;
        return NULL;
    }
    for (int i = 0; i < *out_count; i++) {
        result[i] = types[i];
    }
    result[*out_count] = NULL;
    return result;
}

// --- Function definition extraction ---

// For C++ template_declaration, find the inner function_definition or declaration.
static TSNode unwrap_template_inner(TSNode node, CBMLanguage lang) {
    TSNode inner = find_cpp_template_inner_node(node, lang);
    if (!ts_node_is_null(inner)) {
        return inner;
    }
    return node;
}

// C/C++: parameters live on function_declarator inside declarator chain.
static TSNode find_c_params(TSNode func_node) {
    TSNode decl = ts_node_child_by_field_name(func_node, TS_FIELD("declarator"));
    for (int d = 0; d < DECLARATOR_DEPTH_LIMIT && !ts_node_is_null(decl); d++) {
        TSNode params = ts_node_child_by_field_name(decl, TS_FIELD("parameters"));
        if (!ts_node_is_null(params)) {
            return params;
        }
        TSNode nested = ts_node_child_by_field_name(decl, TS_FIELD("declarator"));
        /* `API RetT *name(...)` misread as `RetT::*name(...)` (MISSING "::"):
         * the function declarator is on the qualifier's name side. */
        if (ts_node_is_null(nested) && cbm_c_qualifier_is_recovered(decl)) {
            nested = ts_node_child_by_field_name(decl, TS_FIELD("name"));
        }
        /* tree-sitter-cpp does not assign the nested
         * function declarator a `declarator` field when a reference return
         * wraps it (`Item& operator[](int)`).  That wrapper has one named child;
         * descend only for this reproduced grammar shape. */
        if (ts_node_is_null(nested) && strcmp(ts_node_type(decl), "reference_declarator") == 0 &&
            ts_node_named_child_count(decl) > 0) {
            nested = ts_node_named_child(decl, 0);
        }
        decl = nested;
    }
    TSNode null_node = {0};
    return null_node;
}

/* Resolve the parameter-list node across the grammars used by the generic
 * definition extractor. Keep the legacy and ordered signature extractors on the same node so
 * adding positional metadata does not replace or reinterpret `param_types`. */
static TSNode find_function_params(TSNode func_node, CBMLanguage lang) {
    TSNode params = ts_node_child_by_field_name(func_node, TS_FIELD("parameters"));
    if (ts_node_is_null(params) && (lang == CBM_LANG_C || lang == CBM_LANG_CPP)) {
        params = find_c_params(func_node);
    }
    return params;
}

/* ── C-family declared return type ──────────────────────────────────
 * The C-family grammars split a declared return type three ways: the `type`
 * field (`char`), sibling type_qualifier nodes (`const`), and the
 * pointer/reference declarators wrapping the function declarator (`*`). Taking
 * only the `type` field published `const char *get_name(void)` as "char".
 *
 * Canonical spelling: leading cv-qualifiers in source order, the base type text
 * verbatim, then one space and the declarator markers outermost-first with no
 * space between them — `const char *`, `char **`, `Text &`, `Text *&`. A
 * qualifier on a pointer level follows its `*` and is separated from the next
 * marker by a space: `char *const *`. A qualifier written after the base type
 * (`char const *`) is normalized to the leading position. */

/* Output sink: measures when buf is NULL, writes otherwise. Rendering twice
 * sizes the arena allocation exactly without a second copy of the logic. */
typedef struct {
    char *buf;
    size_t len;
} c_rt_out_t;

static void c_rt_put(c_rt_out_t *out, const char *text, size_t n) {
    if (out->buf) {
        memcpy(out->buf + out->len, text, n);
    }
    out->len += n;
}

static void c_rt_put_str(c_rt_out_t *out, const char *text) {
    c_rt_put(out, text, strlen(text));
}

static void c_rt_put_node(c_rt_out_t *out, TSNode node, const char *source) {
    uint32_t start = ts_node_start_byte(node);
    uint32_t end = ts_node_end_byte(node);
    if (end > start) {
        c_rt_put(out, source + start, (size_t)(end - start));
    }
}

/* type_qualifier also covers keywords that are not part of the type
 * (`constexpr`, `_Noreturn`, `mutable`, `__extension__`, …). Keep only the ones
 * that are, so `constexpr int f()` still returns "int". */
static bool is_c_return_cv_qualifier(TSNode node, const char *source) {
    static const char *const kept[] = {"const",        "volatile", "restrict", "__restrict",
                                       "__restrict__", "_Atomic",  NULL};
    if (strcmp(ts_node_type(node), "type_qualifier") != 0) {
        return false;
    }
    uint32_t start = ts_node_start_byte(node);
    uint32_t end = ts_node_end_byte(node);
    size_t len = end > start ? (size_t)(end - start) : 0;
    for (const char *const *k = kept; *k; k++) {
        if (strlen(*k) == len && memcmp(source + start, *k, len) == 0) {
            return true;
        }
    }
    return false;
}

static bool is_c_declarator_lang(CBMLanguage lang) {
    return lang == CBM_LANG_C || lang == CBM_LANG_CPP;
}

/* C-family `struct X` / `union X` / `enum X` / `class X` WITHOUT a body is a
 * reference to the type — a forward declaration, a variable, parameter or field
 * type, a sizeof operand, the aliased side of `typedef struct X Y;` — never its
 * definition. Minting a def for it put a one-line Class/Enum node on the type's
 * QN: when the definition shares that QN (same file, or a same-stem .h/.c pair,
 * whose module QNs coincide), the later or smaller-path reference displaced the
 * definition, and elsewhere it left a phantom type node in every file that
 * merely mentions the type (`struct timeval` in redis-cli.c). */
static bool is_c_tag_reference(CBMLanguage lang, TSNode node, const char *kind) {
    if (!is_c_declarator_lang(lang)) {
        return false;
    }
    if (strcmp(kind, "struct_specifier") != 0 && strcmp(kind, "union_specifier") != 0 &&
        strcmp(kind, "enum_specifier") != 0 && strcmp(kind, "class_specifier") != 0) {
        return false;
    }
    return ts_node_is_null(ts_node_child_by_field_name(node, TS_FIELD("body")));
}

/* Languages whose plain `enum` is UNSCOPED: its enumerators are names of the
 * scope that holds the enum, not of the enum (C and C++). `XXH_OK` of `typedef enum { XXH_OK,
 * XXH_ERROR } XXH_errorcode;` is written and looked up as plain XXH_OK, so its QN is
 * `<scope>.XXH_OK`. */
static bool c_enum_lang(CBMLanguage lang) {
    return lang == CBM_LANG_C || lang == CBM_LANG_CPP;
}

/* Is a struct, union or class around an unscoped enum the scope of its
 * enumerators? In C++ (every .h is parsed as C++) it is: the
 * enumerator is `Brush::ROUND`. C has no struct scope for
 * ordinary identifiers: an enum declared inside a struct puts its enumerators
 * in the scope around the struct and the code names them unqualified, so the
 * struct is no segment of their QN. */
static bool c_enum_scope_is_class(CBMLanguage lang) {
    return lang == CBM_LANG_CPP;
}

/* C++11 `enum class X` / `enum struct X`: the scoping keyword is an anonymous
 * token child between `enum` and the body. Its enumerators stay `X::A`. */
static bool c_enum_is_scoped(TSNode enum_node) {
    TSNode body = ts_node_child_by_field_name(enum_node, TS_FIELD("body"));
    uint32_t stop = ts_node_is_null(body) ? UINT32_MAX : ts_node_start_byte(body);
    uint32_t nc = ts_node_child_count(enum_node);
    for (uint32_t i = 0; i < nc; i++) {
        TSNode c = ts_node_child(enum_node, i);
        if (ts_node_start_byte(c) >= stop) {
            break;
        }
        if (!ts_node_is_named(c) &&
            (strcmp(ts_node_type(c), "class") == 0 || strcmp(ts_node_type(c), "struct") == 0)) {
            return true;
        }
    }
    return false;
}

/* Render the canonical return type into `out`; returns how many qualifiers and
 * markers were added around the base type (0 = the base text alone is already
 * the whole type). The declarator walk is one strict child chain, so it is
 * O(depth) with no recursion and needs no depth cap. It stops at the first node
 * that is neither a pointer nor a reference declarator: for a function returning
 * a function pointer (`int (*f(void))(int)`) that is the outer
 * function_declarator, which leaves the base type as it was. That node is
 * handed back through `rest` when the caller asks for it. */
static size_t c_rt_render(c_rt_out_t *out, TSNode func_node, TSNode type_node, TSNode declarator,
                          const char *source, TSNode *rest) {
    size_t added = 0;
    uint32_t decl_start = ts_node_start_byte(declarator);
    uint32_t nc = ts_node_named_child_count(func_node);
    for (uint32_t i = 0; i < nc; i++) {
        TSNode ch = ts_node_named_child(func_node, i);
        if (ts_node_start_byte(ch) >= decl_start) {
            break;
        }
        if (is_c_return_cv_qualifier(ch, source)) {
            c_rt_put_node(out, ch, source);
            c_rt_put_str(out, " ");
            added++;
        }
    }
    c_rt_put_node(out, type_node, source);

    bool need_space = true;
    TSNode decl = declarator;
    while (!ts_node_is_null(decl)) {
        const char *dk = ts_node_type(decl);
        bool is_ref = strcmp(dk, "reference_declarator") == 0;
        if (!is_ref && strcmp(dk, "pointer_declarator") != 0) {
            break;
        }
        if (need_space) {
            c_rt_put_str(out, " ");
            need_space = false;
        }
        /* A reference_declarator opens with its `&` / `&&` token. */
        TSNode marker = ts_node_child(decl, 0);
        if (is_ref && !ts_node_is_null(marker) && !ts_node_is_named(marker)) {
            c_rt_put_node(out, marker, source);
        } else {
            c_rt_put_str(out, is_ref ? "&" : "*");
        }
        added++;
        uint32_t dn = ts_node_named_child_count(decl);
        for (uint32_t i = 0; i < dn; i++) {
            TSNode q = ts_node_named_child(decl, i);
            if (is_c_return_cv_qualifier(q, source)) {
                c_rt_put_node(out, q, source);
                need_space = true;
                added++;
            }
        }
        /* tree-sitter-cpp gives a reference_declarator's inner declarator no
         * `declarator` field (see find_c_params); it is the one named child. */
        TSNode inner = ts_node_child_by_field_name(decl, TS_FIELD("declarator"));
        if (ts_node_is_null(inner) && is_ref && dn > 0) {
            inner = ts_node_named_child(decl, 0);
        }
        decl = inner;
    }
    if (rest) {
        *rest = decl; /* the declarator the markers wrap; null when none is left */
    }
    return added;
}

/* Declared return type of a C-family function/method node whose `type` field is
 * `type_node`. Any other language, and any type with nothing around its base
 * type, gets the base type text exactly as before. */
static char *c_declared_return_type(CBMExtractCtx *ctx, TSNode func_node, TSNode type_node) {
    CBMArena *a = ctx->arena;
    TSNode declarator = ts_node_child_by_field_name(func_node, TS_FIELD("declarator"));
    if (!is_c_declarator_lang(ctx->language) || ts_node_is_null(declarator)) {
        return cbm_node_text(a, type_node, ctx->source);
    }
    c_rt_out_t out = {NULL, 0};
    if (c_rt_render(&out, func_node, type_node, declarator, ctx->source, NULL) == 0) {
        return cbm_node_text(a, type_node, ctx->source);
    }
    out.buf = (char *)cbm_arena_alloc(a, out.len + NULL_TERM);
    if (!out.buf) {
        return cbm_node_text(a, type_node, ctx->source);
    }
    out.len = 0;
    (void)c_rt_render(&out, func_node, type_node, declarator, ctx->source, NULL);
    out.buf[out.len] = '\0';
    return out.buf;
}

// C++: resolve trailing return type (auto f() -> Type) on a declarator node.
// Updates def->return_type and def->return_types if trailing type found.
static void resolve_cpp_trailing_return(CBMArena *a, TSNode func_node, const char *source,
                                        CBMDefinition *def) {
    TSNode declarator = ts_node_child_by_field_name(func_node, TS_FIELD("declarator"));
    if (ts_node_is_null(declarator)) {
        return;
    }
    uint32_t nc = ts_node_named_child_count(declarator);
    for (uint32_t i = 0; i < nc; i++) {
        TSNode ch = ts_node_named_child(declarator, i);
        if (strcmp(ts_node_type(ch), "trailing_return_type") == 0) {
            TSNode type_desc = ts_node_named_child_count(ch) > 0 ? ts_node_named_child(ch, 0) : ch;
            def->return_type = cbm_node_text(a, type_desc, source);
            if (def->return_type && def->return_type[0]) {
                const char **rt =
                    (const char **)cbm_arena_alloc(a, RT_PAIR_SIZE * sizeof(const char *));
                if (rt) {
                    rt[0] = def->return_type;
                    rt[SKIP_CHAR] = NULL;
                    def->return_types = rt;
                }
            }
            break;
        }
    }
}

/* Compute and store the structural complexity metrics for a definition. */
static void set_def_complexity(CBMDefinition *def, TSNode body, const CBMLangSpec *spec) {
    cbm_complexity_t cx;
    cbm_compute_complexity(body, spec->branching_node_types, &cx);
    def->complexity = cx.cyclomatic;
    def->cognitive = cx.cognitive;
    def->loop_count = cx.loop_count;
    def->loop_depth = cx.loop_depth;
    def->max_access_depth = cx.max_access_depth;
}

/* C++: true when name is a GoogleTest test-definition macro whose
 * invocations parse as function definitions with bare-identifier parameters.
 * Multiple such macros in one file all share the extracted name (e.g. "TEST"),
 * causing qualified-name collisions and node loss (#1266). */
static bool is_cpp_test_macro(const char *name) {
    return strcmp(name, "TEST") == 0 || strcmp(name, "TEST_F") == 0 ||
           strcmp(name, "TEST_P") == 0 || strcmp(name, "TYPED_TEST") == 0 ||
           strcmp(name, "TYPED_TEST_P") == 0;
}

/* Compose a unique name from a GoogleTest-style macro invocation by appending
 * the macro arguments: TEST(Suite, Case) -> "TEST_Suite_Case".
 * Returns an arena-allocated string, or NULL when the parameters cannot be
 * resolved (caller keeps the original name in that case). */
static char *resolve_cpp_test_macro_name(CBMArena *a, const char *macro, TSNode node,
                                         const char *source);

char *cbm_cpp_test_macro_name(CBMArena *a, bool enabled, const char *name, TSNode func_node,
                              const char *source) {
    if (!enabled || !name || !source || ts_node_is_null(func_node) || !is_cpp_test_macro(name)) {
        return NULL;
    }
    return resolve_cpp_test_macro_name(a, name, func_node, source);
}

/* An argument's text without comments and without the blanks around it, in
 * place: `Suite /\* c *\/` reads `Suite`, as the compiler (and the second,
 * preprocessed view) sees it. */
static char *cpp_test_arg_text(char *text) {
    if (!text) {
        return NULL;
    }
    char *w = text;
    for (const char *r = text; *r;) {
        if (r[0] == '/' && r[1] == '*') {
            const char *close = strstr(r + 2, "*/");
            r = close ? close + 2 : r + strlen(r);
            *w++ = ' ';
        } else if (r[0] == '/' && r[1] == '/') {
            while (*r && *r != '\n') {
                r++;
            }
        } else {
            *w++ = *r++;
        }
    }
    *w = '\0';
    while (w > text && (w[-1] == ' ' || w[-1] == '\t' || w[-1] == '\n' || w[-1] == '\r')) {
        *--w = '\0';
    }
    char *start = text;
    while (*start == ' ' || *start == '\t' || *start == '\n' || *start == '\r') {
        start++;
    }
    return start;
}

/* The first two arguments of a GoogleTest-style head `MACRO(a, b) {`: the text
 * of each named parameter, its type node where the grammar gives one (`Suite`
 * parses as a parameter whose type is that name). A comment in the head is an
 * extra of the grammar, not an argument. Returns how many it found, at most
 * two. */
static int cpp_test_macro_args(CBMArena *a, TSNode node, const char *source, const char *args[2]) {
    TSNode params = ts_node_child_by_field_name(node, TS_FIELD("parameters"));
    if (ts_node_is_null(params)) {
        params = find_c_params(node);
    }
    if (ts_node_is_null(params)) {
        return 0;
    }
    int count = 0;
    uint32_t nc = ts_node_named_child_count(params);
    for (uint32_t i = 0; i < nc && count < 2; i++) {
        TSNode child = ts_node_named_child(params, i);
        if (ts_node_is_null(child) || strcmp(ts_node_type(child), "comment") == 0) {
            continue;
        }
        TSNode type_node = ts_node_child_by_field_name(child, TS_FIELD("type"));
        char *text = cpp_test_arg_text(
            cbm_node_text(a, ts_node_is_null(type_node) ? child : type_node, source));
        if (text && text[0]) {
            args[count++] = text;
        }
    }
    return count;
}

static char *resolve_cpp_test_macro_name(CBMArena *a, const char *macro, TSNode node,
                                         const char *source) {
    const char *args[2] = {NULL, NULL};
    int count = cpp_test_macro_args(a, node, source, args);
    if (count == 2) {
        return cbm_arena_sprintf(a, "%s_%s_%s", macro, args[0], args[1]);
    }
    if (count == 1) {
        return cbm_arena_sprintf(a, "%s_%s", macro, args[0]);
    }
    return NULL;
}

#ifdef CBM_ENABLE_TEST_SEAMS
static _Atomic uint64_t g_test_span_work = 0;
void cbm_test_span_test_reset(void) {
    atomic_store_explicit(&g_test_span_work, 0, memory_order_relaxed);
}
uint64_t cbm_test_span_test_work(void) {
    return atomic_load_explicit(&g_test_span_work, memory_order_relaxed);
}
void cbm_test_span_test_count(uint64_t work) {
    atomic_fetch_add_explicit(&g_test_span_work, work, memory_order_relaxed);
}
#define TEST_SPAN_WORK(n) cbm_test_span_test_count(n)
#else
#define TEST_SPAN_WORK(n) ((void)0)
#endif

static int test_span_cmp(const CBMTestSpan *s, uint32_t start, uint32_t end) {
    if (s->start_line != start) {
        return s->start_line < start ? -1 : 1;
    }
    return s->end_line == end ? 0 : (s->end_line < end ? -1 : 1);
}

/* The raw test span (start, end): its index, or -1 when none or two raw tests
 * share it. Binary search. */
static int test_span_at(const CBMTestSpanMap *map, uint32_t start, uint32_t end) {
    int lo = 0;
    int hi = map->count;
    while (lo < hi) { /* the first span not below (start, end) */
        int mid = lo + (hi - lo) / 2;
        TEST_SPAN_WORK(1);
        if (test_span_cmp(&map->spans[mid], start, end) < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo >= map->count || test_span_cmp(&map->spans[lo], start, end) != 0 ||
        (lo + 1 < map->count && test_span_cmp(&map->spans[lo + 1], start, end) == 0)) {
        return -1; /* none, or two raw tests on one span */
    }
    return lo;
}

/* The raw test span a preprocessed-view definition's first and last lines map
 * onto, or -1. */
static int test_span_of(const CBMTestSpanMap *map, TSNode function) {
    uint32_t first = ts_node_start_point(function).row + 1;
    uint32_t last = ts_node_end_point(function).row + 1;
    if (last < first || last > (uint32_t)map->line_count || !map->in_main_file[first] ||
        !map->in_main_file[last]) {
        return -1;
    }
    uint32_t start = map->raw_line_by_line[first];
    uint32_t end = map->raw_line_by_line[last];
    return start && end ? test_span_at(map, start, end) : -1;
}

/* Nodes whose children are still top level: namespace, extern-block and
 * template bodies and the branches of conditionals. */
static bool test_view_container(const char *kind) {
    return strcmp(kind, "namespace_definition") == 0 || strcmp(kind, "declaration_list") == 0 ||
           strcmp(kind, "linkage_specification") == 0 ||
           strcmp(kind, "template_declaration") == 0 || strncmp(kind, "preproc_", 8) == 0;
}

void cbm_test_span_index_view(CBMTestSpanMap *map, CBMArena *a, TSNode root) {
    if (!map) {
        return;
    }
    map->view_defs = NULL;
    map->view_def_count = 0;
    if (map->count <= 0 || !map->raw_line_by_line || !map->in_main_file || !a ||
        ts_node_is_null(root)) {
        return;
    }
    CBMTestViewDef *defs = NULL;
    int count = 0;
    int cap = 0;
    bool failed = false;
    TSTreeCursor cursor = ts_tree_cursor_new(root);
    int depth = 1;
    bool more = ts_tree_cursor_goto_first_child(&cursor);
    while (more && !failed) {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        const char *kind = ts_node_type(node);
        TEST_SPAN_WORK(1);
        if (strcmp(kind, "function_definition") == 0) {
            int span = test_span_of(map, node);
            if (span >= 0 && count == cap) {
                int grown_cap = cap ? cap * 2 : 16;
                CBMTestViewDef *grown =
                    cbm_arena_alloc(a, (size_t)grown_cap * sizeof(CBMTestViewDef));
                if (!grown) {
                    failed = true;
                    break;
                }
                if (count) {
                    memcpy(grown, defs, (size_t)count * sizeof(CBMTestViewDef));
                }
                defs = grown;
                cap = grown_cap;
            }
            if (span >= 0) {
                defs[count++] =
                    (CBMTestViewDef){ts_node_start_byte(node), ts_node_end_byte(node), span};
            }
        } else if (test_view_container(kind) && ts_tree_cursor_goto_first_child(&cursor)) {
            depth++;
            continue;
        }
        while (!(more = ts_tree_cursor_goto_next_sibling(&cursor)) && depth > 1) {
            ts_tree_cursor_goto_parent(&cursor);
            depth--;
        }
    }
    ts_tree_cursor_delete(&cursor);
    int *per_span =
        failed || count == 0 ? NULL : cbm_arena_alloc(a, (size_t)map->count * sizeof(int));
    if (!per_span) {
        return; /* nothing maps, or out of memory: no body is named from a span */
    }
    memset(per_span, 0, (size_t)map->count * sizeof(int));
    for (int i = 0; i < count; i++) {
        per_span[defs[i].span]++;
    }
    for (int i = 0; i < count; i++) {
        if (per_span[defs[i].span] != 1) {
            defs[i].span = -1; /* two definitions of this view on one span: neither */
        }
    }
    map->view_defs = defs;
    map->view_def_count = count;
}

/* The raw test span of an indexed top-level definition of the preprocessed
 * view, or -1: not indexed (not top level, or mapping onto no single raw
 * test), or sharing its span with another such definition. */
static int test_view_def_span(const CBMTestSpanMap *map, TSNode function) {
    if (!map || map->view_def_count <= 0 || ts_node_is_null(function)) {
        return -1;
    }
    uint32_t start = ts_node_start_byte(function);
    int lo = 0;
    int hi = map->view_def_count;
    while (lo < hi) { /* the first indexed definition not before `function` */
        int mid = lo + (hi - lo) / 2;
        TEST_SPAN_WORK(1);
        if (map->view_defs[mid].start_byte < start) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo >= map->view_def_count || map->view_defs[lo].start_byte != start ||
        map->view_defs[lo].end_byte != ts_node_end_byte(function)) {
        return -1; /* not an indexed top-level definition of the view */
    }
    return map->view_defs[lo].span; /* -1 on a shared span */
}

const char *cbm_test_span_owner_qn(const CBMTestSpanMap *map, TSNode function) {
    int span = test_view_def_span(map, function);
    return span >= 0 ? map->spans[span].qualified_name : NULL;
}

/* Record a raw test definition's span for the preprocessed view (in scratch;
 * amortised constant work per test). */
static void record_test_span(CBMExtractCtx *ctx, const CBMDefinition *def) {
    if (ctx->test_span_count == ctx->test_span_cap) {
        int cap = ctx->test_span_cap ? ctx->test_span_cap * 2 : 16;
        CBMArena *scratch = ctx->scratch ? ctx->scratch : ctx->arena;
        CBMTestSpan *grown = cbm_arena_alloc(scratch, (size_t)cap * sizeof(*grown));
        if (!grown) {
            return; /* the second view then names this body from its own head */
        }
        if (ctx->test_span_count) {
            memcpy(grown, ctx->test_spans, (size_t)ctx->test_span_count * sizeof(*grown));
        }
        ctx->test_spans = grown;
        ctx->test_span_cap = cap;
    }
    ctx->test_spans[ctx->test_span_count++] =
        (CBMTestSpan){def->start_line, def->end_line, def->qualified_name};
}

bool cbm_cpp_test_macro_names_on(CBMLanguage language) {
    return language == CBM_LANG_CPP;
}

/* ── Facts no graph property carries (CBMDefTypeFacts) ── */

/* The record of a definition being built, allocated on first use. */
static CBMDefTypeFacts *def_type_facts(CBMArena *a, CBMDefinition *def) {
    if (!def->type_facts) {
        CBMDefTypeFacts *f = (CBMDefTypeFacts *)cbm_arena_alloc(a, sizeof(*f));
        if (!f) {
            return NULL;
        }
        memset(f, 0, sizeof(*f));
        def->type_facts = f;
    }
    return (CBMDefTypeFacts *)def->type_facts;
}

static void def_set_type_params(CBMArena *a, CBMDefinition *def, const char *names) {
    CBMDefTypeFacts *f = names && names[0] ? def_type_facts(a, def) : NULL;
    if (f) {
        f->type_params = names;
    }
}

/* A '|'-joined list of names built in the arena (the grown buffers stay in
 * the arena: at most twice the final size). */
typedef struct {
    CBMArena *a;
    char *buf;
    size_t len;
    size_t cap;
} tf_names_t;

static void tf_names_add(tf_names_t *b, const char *s, size_t n) {
    if (!s || n == 0) {
        return;
    }
    size_t need = b->len + n + 2;
    if (need > b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 64;
        while (cap < need) {
            cap *= 2;
        }
        char *grown = (char *)cbm_arena_alloc(b->a, cap);
        if (!grown) {
            return;
        }
        if (b->len) {
            memcpy(grown, b->buf, b->len);
        }
        b->buf = grown;
        b->cap = cap;
    }
    if (b->len) {
        b->buf[b->len++] = '|';
    }
    memcpy(b->buf + b->len, s, n);
    b->len += n;
    b->buf[b->len] = '\0';
}

static void tf_names_node(tf_names_t *b, TSNode node, const char *source) {
    if (!ts_node_is_null(node)) {
        tf_names_add(b, source + ts_node_start_byte(node),
                     ts_node_end_byte(node) - ts_node_start_byte(node));
    }
}

/* A type parameter's name when the grammar gives it no `name` field: its
 * first type_identifier or identifier child. An unnamed parameter with a
 * default (`template <class = Foo>`) has none: that child is the default
 * type, which read as the name made Box<Bar> substitute Bar for Foo. */
TSNode cbm_type_param_child_name(TSNode param) {
    if (!ts_node_is_null(ts_node_child_by_field_name(param, TS_FIELD("default_type")))) {
        return (TSNode){0};
    }
    uint32_t n = ts_node_named_child_count(param);
    for (uint32_t i = 0; i < n; i++) {
        TSNode ch = ts_node_named_child(param, i);
        const char *k = ts_node_type(ch);
        if (strcmp(k, "type_identifier") == 0 || strcmp(k, "identifier") == 0) {
            return ch;
        }
    }
    return (TSNode){0};
}

/* A template parameter list's names in declaration order, '|'-joined, or NULL.
 * A parameter of a kind in `param_kinds` is named by its `name` field (or
 * cbm_type_param_child_name); any other parameter, or an unnamed one, is
 * `unnamed`, so positions stay aligned with explicit arguments
 * (`f<3, Foo>()` binds Foo to the second name). */
static const char *cpp_type_param_list_names(CBMArena *a, TSNode list, const char *source,
                                             const char **param_kinds, const char *unnamed) {
    tf_names_t b = {.a = a};
    uint32_t n = ts_node_is_null(list) ? 0 : ts_node_named_child_count(list);
    for (uint32_t i = 0; i < n; i++) {
        TSNode param = ts_node_named_child(list, i);
        if (ts_node_is_extra(param)) {
            continue;
        }
        bool typed = cbm_kind_in_set(param, param_kinds);
        TSNode name = typed ? ts_node_child_by_field_name(param, TS_FIELD("name")) : (TSNode){0};
        if (typed && ts_node_is_null(name)) {
            name = cbm_type_param_child_name(param);
        }
        if (!ts_node_is_null(name)) {
            tf_names_node(&b, name, source);
        } else if (unnamed) {
            tf_names_add(&b, unnamed, strlen(unnamed));
        }
    }
    return b.len ? b.buf : NULL;
}

/* C/C++: the parameter names of the template header directly around a def
 * (`template <class TARGET> TARGET &Cast()`), "?" for a non-type or unnamed
 * one; NULL outside a template. */
static const char *cpp_template_param_names(CBMArena *a, TSNode node, const char *source) {
    static const char *param_kinds[] = {"type_parameter_declaration",
                                        "optional_type_parameter_declaration",
                                        "variadic_type_parameter_declaration", NULL};
    TSNode decl =
        strcmp(ts_node_type(node), "template_declaration") == 0 ? node : cbm_node_parent(node);
    if (ts_node_is_null(decl) || strcmp(ts_node_type(decl), "template_declaration") != 0) {
        return NULL;
    }
    TSNode params = ts_node_child_by_field_name(decl, TS_FIELD("parameters"));
    return cpp_type_param_list_names(a, params, source, param_kinds, "?");
}

static void extract_func_def(CBMExtractCtx *ctx, TSNode node, const CBMLangSpec *spec) {
    CBMArena *a = ctx->arena;

    TSNode name_node = cbm_resolve_func_name(node, ctx->language);
    if (ts_node_is_null(name_node)) {
        return;
    }

    char *name = cbm_func_name_node_text(a, name_node, ctx->source, ctx->language);
    if (!name || !name[0] || strcmp(name, "function") == 0) {
        return;
    }

    /* C++: GoogleTest macros (TEST, TEST_F, TEST_P, ...) parse as
     * function definitions whose name resolves to the bare macro identifier.
     * Multiple test cases per file collide on qualified name; derive a unique
     * name from the macro arguments so each gets its own graph node (#1266).
     * The callers of calls in the body are named by the same helper. */
    char *gtest_name = cbm_cpp_test_macro_name(a, cbm_cpp_test_macro_names_on(ctx->language), name,
                                               node, ctx->source);
    bool is_gtest = gtest_name != NULL;
    if (is_gtest) {
        name = gtest_name;
    }

    TSNode func_node = unwrap_template_inner(node, ctx->language);

    CBMDefinition def;
    memset(&def, 0, sizeof(def));

    def.name = name;
    def.qualified_name =
        cbm_fqn_compute_source_lang(a, ctx->project, ctx->rel_path, name, ctx->language);
    /* A free function declared inside a namespace (C++) is qualified by
     * the namespace scope the def walk carries (enclosing_class_qn was extended
     * by is_namespace_scope_kind), so `ns::serialize` is `proj.file.ns.serialize`
     * — without this it collapses to the file scope and namespace-aware
     * resolution (ADL, namespace-function lookup) can never see it. Class methods
     * never reach here (they go through extract_class_methods), so a set
     * enclosing scope here is always a namespace. The out-of-line method path
     * below overrides this for `Ns::Cls::method` definitions.
     * The call-scope side (compute_func_qn in extract_unified.c) qualifies
     * whenever a scope is pushed, so this gate and the scope-push rule must
     * move together, or a call QN names a def QN that was never minted and the
     * edge is dropped at write. */
    if (ctx->enclosing_class_qn && ctx->language == CBM_LANG_CPP) {
        def.qualified_name = cbm_arena_sprintf(a, "%s.%s", ctx->enclosing_class_qn, name);
    }
    def.label = "Function";
    def.file_path = ctx->rel_path;
    def.start_line = ts_node_start_point(node).row + TS_LINE_OFFSET;
    def.end_line = ts_node_end_point(node).row + TS_LINE_OFFSET;
    def.lines = (int)(def.end_line - def.start_line + TS_LINE_OFFSET);
    def.is_exported = def_is_exported(ctx, node, name);
    if (ctx->language == CBM_LANG_RUST &&
        strcmp(ts_node_type(node), "function_signature_item") == 0) {
        def.is_abstract = true;
    }

    // Parameters — use func_node (inner function for templates)
    TSNode params = find_function_params(func_node, ctx->language);
    if (!ts_node_is_null(params)) {
        def.signature = cbm_node_text(a, params, ctx->source);
        def.param_names = extract_param_names(a, params, ctx->source);
        def.param_types = extract_param_types(a, params, ctx->source);
        def.signature_param_types = extract_signature_param_types(
            a, params, ctx->source, ctx->language, &def.signature_param_count);
    }

    // Return type — use func_node (inner function for templates)
    static const char *rt_fields[] = {"return_type", "type", NULL};
    // tree-sitter-c-sharp names a method's return type `returns`.
    static const char *cs_rt_fields[] = {"returns", "type", NULL};
    const char **rt_list = ctx->language == CBM_LANG_CSHARP ? cs_rt_fields : rt_fields;
    for (const char **f = rt_list; *f; f++) {
        TSNode rt = ts_node_child_by_field_name(func_node, *f, (uint32_t)strlen(*f));
        if (!ts_node_is_null(rt)) {
            def.return_type = c_declared_return_type(ctx, func_node, rt);
            def.return_types = extract_return_types(a, rt, ctx->source);
            break;
        }
    }

    // C++: trailing return type (auto f() -> Type)
    if (def.return_type && strcmp(def.return_type, "auto") == 0 && ctx->language == CBM_LANG_CPP) {
        resolve_cpp_trailing_return(a, func_node, ctx->source, &def);
    }

    // C++: out-of-line method definition (`Foo::bar` in a .cc/.cpp). The
    // class body in the header is declaration-only, so without this the
    // definition is recorded as a free Function. Promote it to a Method whose QN
    // is scoped to its class and whose parent_class links it back (matching the
    // class node QN computed the same way) so DEFINES_METHOD edges resolve.
    if (ctx->language == CBM_LANG_CPP &&
        strcmp(ts_node_type(func_node), "function_definition") == 0) {
        char *scope_name = cbm_cpp_out_of_line_parent_class(a, func_node, ctx->source);
        if (scope_name && scope_name[0]) {
            const char *class_qn =
                ctx->enclosing_class_qn
                    ? cbm_arena_sprintf(a, "%s.%s", ctx->enclosing_class_qn, scope_name)
                    : cbm_fqn_compute(a, ctx->project, ctx->rel_path, scope_name);
            const char *last = strrchr(scope_name, '.');
            def.qualified_name = cbm_arena_sprintf(a, "%s.%s", class_qn, name);
            if (!cbm_cpp_file_declares_namespace(ctx, last ? last + 1 : scope_name)) {
                def.label = "Method";
                def.parent_class = class_qn;
            }
        }
    }

    // Decorators
    def.decorators = extract_decorators(a, node, ctx->source, ctx->language, spec);
    if (ctx->language == CBM_LANG_CPP) {
        def_set_type_params(a, &def, cpp_template_param_names(a, node, ctx->source));
    }

    // Rust: cfg-gated twins (#[cfg(windows)] fn f / #[cfg(not(windows))] fn f)
    // keep the plain QN: they are variants of ONE definition, and the graph
    // keeps every twin's span and the union of their bodies' calls on one node
    // (graph_buffer.c, "Definition variants"). #495's lost branch is a variant
    // now; the old per-twin `f#cfg(...)` QNs left the bodies' calls without a
    // source node (calls are scoped to the plain QN).
    if (ctx->language == CBM_LANG_RUST) {
        def.is_test = rust_def_is_test(def.decorators);
    }

    // C++: GoogleTest macros are test functions (#1266).
    if (is_gtest) {
        def.is_test = true;
    }

    // A function/method defined in a file cbm treats as a test file is itself
    // a test, regardless of its own name (tests/helpers/fixtures.c has none
    // of the test_/_test naming conventions, but every function in it is
    // still test code) (#1294). OR'd so the Rust attribute check above, which
    // additionally catches #[test] functions embedded in an otherwise regular
    // .rs file, is never downgraded by this.
    def.is_test = def.is_test || ctx->result->is_test_file;

    // Docstring
    def.docstring = extract_docstring(ctx, node);

    // Complexity
    if (spec->branching_node_types && spec->branching_node_types[0]) {
        set_def_complexity(&def, node, spec);
    }

    // main is always an entry point
    if (strcmp(name, "main") == 0) {
        def.is_entry_point = true;
    }

    cbm_defs_push(&ctx->result->defs, a, def);
    if (is_gtest && !ctx->pp_test_spans && def.qualified_name) {
        record_test_span(ctx, &def);
    }
}

// --- Class definition extraction ---

/* Name of a C# namespace declaration node (block or file-scoped), or NULL. */
static const char *cs_namespace_decl_name(CBMArena *a, TSNode ns, const char *source) {
    TSNode nm = ts_node_child_by_field_name(ns, TS_FIELD("name"));
    if (ts_node_is_null(nm)) {
        return NULL;
    }
    const char *text = cbm_node_text(a, nm, source);
    return text && text[0] ? text : NULL;
}

/* Note the first named file-scoped namespace among top's named children, once per
 * file: asked per type, ts_node_named_child(top, i) steps over the i children
 * before it, and a file of n types paid that for every type. */
static void cs_note_file_namespace(CBMExtractCtx *ctx, TSNode top) {
    ctx->cs_file_ns_top = top.id;
    ctx->cs_file_ns_name = NULL;
    ctx->cs_file_ns_start = 0;
    TSTreeCursor cur = ts_tree_cursor_new(top);
    bool more = ts_tree_cursor_goto_first_child(&cur);
    while (more && !ctx->cs_file_ns_name) {
        cbm_resolve_stats_add(CBM_RESOLVE_STAT_SYNTAX_CHILD_STEPS, 1);
        TSNode c = ts_tree_cursor_current_node(&cur);
        if (ts_node_is_named(c) &&
            strcmp(ts_node_type(c), "file_scoped_namespace_declaration") == 0) {
            ctx->cs_file_ns_name = cs_namespace_decl_name(ctx->arena, c, ctx->source);
            ctx->cs_file_ns_start = ts_node_start_byte(c);
        }
        more = ts_tree_cursor_goto_next_sibling(&cur);
    }
    ts_tree_cursor_delete(&cur);
}

/* Declared namespace of a C# type declaration: every enclosing namespace
 * block (outer to inner) under an optional file-scoped namespace, which the
 * grammar may attach either as an ancestor or as a preceding sibling of the
 * compilation unit's members. "" = the global namespace, NULL = unknown. The
 * file-level namespace_name keeps only the FIRST namespace of a file, which
 * mislabels every type of a multi-namespace file (#2120).
 *
 * "No namespace found" proves the global namespace only for a clean parse:
 * error recovery can dissolve a namespace declaration around a construct the
 * grammar does not know (a `ref partial struct` with members does it), leaving
 * the types after it parented straight under the compilation unit. Calling
 * those global would let them hide every imported type of the same name. */
static const char *cs_type_decl_namespace(CBMExtractCtx *ctx, TSNode node) {
    CBMArena *a = ctx->arena;
    const char *source = ctx->source;
    const char *acc = NULL;
    bool file_scoped = false;
    TSNode top = node;
    for (TSNode cur = cbm_node_parent(node); !ts_node_is_null(cur); cur = cbm_node_parent(cur)) {
        const char *k = ts_node_type(cur);
        bool is_file_scoped = strcmp(k, "file_scoped_namespace_declaration") == 0;
        if (is_file_scoped || strcmp(k, "namespace_declaration") == 0) {
            const char *name = cs_namespace_decl_name(a, cur, source);
            if (name) {
                acc = acc ? cbm_arena_sprintf(a, "%s.%s", name, acc) : name;
            }
            file_scoped = file_scoped || is_file_scoped;
        }
        top = cur;
    }
    if (file_scoped) {
        return acc;
    }
    if (ctx->cs_file_ns_top != top.id) {
        cs_note_file_namespace(ctx, top);
    }
    /* Children come in source order: the first named one precedes this type exactly when
     * some named one does. */
    if (ctx->cs_file_ns_name && ctx->cs_file_ns_start < ts_node_start_byte(node)) {
        const char *name = ctx->cs_file_ns_name;
        return acc ? cbm_arena_sprintf(a, "%s.%s", name, acc) : name;
    }
    if (acc) {
        return acc;
    }
    return ts_node_has_error(top) ? NULL : "";
}

static void extract_class_def(CBMExtractCtx *ctx, TSNode node, const CBMLangSpec *spec) {
    CBMArena *a = ctx->arena;
    const char *kind = ts_node_type(node);
    if (is_c_tag_reference(ctx->language, node, kind)) {
        return;
    }
    /* A C/C++ typedef carries no `name` field (the alias names live in its
     * declarators), so the generic path below always dropped it. */
    if (is_c_declarator_lang(ctx->language) && strcmp(kind, "type_definition") == 0) {
        extract_c_typedef(ctx, node, spec);
        return;
    }
    /* An anonymous C-family enum (`enum { A, B };`, also as a variable's or
     * member's type) has no Enum def to mint, but its enumerators are names of
     * the enclosing scope all the same. Inside a typedef, extract_c_typedef
     * names the enum and emits them. */
    if (c_enum_lang(ctx->language) && strcmp(kind, "enum_specifier") == 0 &&
        ts_node_is_null(ts_node_child_by_field_name(node, TS_FIELD("name")))) {
        if (!doc_kind_is(doc_parent(ctx, node), "type_definition")) {
            extract_enum_members(ctx, node, NULL);
        }
        return;
    }

    TSNode name_node = ts_node_child_by_field_name(node, TS_FIELD("name"));
    if (ts_node_is_null(name_node)) {
        return;
    }

    char *name = cbm_node_text(a, name_node, ctx->source);
    if (!name || !name[0]) {
        return;
    }
    emit_class_def(ctx, node, spec, kind, name);
}

static void emit_class_def(CBMExtractCtx *ctx, TSNode node, const CBMLangSpec *spec,
                           const char *kind, char *name) {
    CBMArena *a = ctx->arena;

    // For nested classes, prefix with enclosing class QN (e.g., Outer.Inner).
    const char *class_qn;
    if (ctx->enclosing_class_qn) {
        class_qn = cbm_arena_sprintf(a, "%s.%s", ctx->enclosing_class_qn, name);
    } else {
        class_qn = cbm_fqn_compute_source_lang(a, ctx->project, ctx->rel_path, name, ctx->language);
    }
    /* C#: `class X` and `class X<T>` are distinct types and may share a file
     * (polly's Policy / Policy<TResult>). A generic type's QN carries its arity
     * in the .NET metadata form, X`1, so the two are two nodes; members and
     * nested types follow from class_qn; `name` stays X. */
    if (ctx->language == CBM_LANG_CSHARP) {
        int arity = cbm_csharp_type_arity(node);
        if (arity > 0) {
            class_qn = cbm_arena_sprintf(a, "%s`%d", class_qn, arity);
        }
    }
    const char *label = class_label_for_kind(kind);
    // Rust: a struct is a distinct kind from a class — emit the precise "Struct"
    // label rather than collapsing it to "Class". C/C++ keep `struct_specifier`
    // → "Class" (a C++ struct is class-like). "Struct" is a type-like container: every
    // type-resolution / registry / IMPLEMENTS / LSP-registrar consumer routes through
    // cbm_label_is_type_like(), so a struct still resolves as a type for its
    // methods, fields, inheritance and impls.
    if (ctx->language == CBM_LANG_RUST && strcmp(kind, "struct_item") == 0) {
        label = "Struct";
    }

    CBMDefinition def;
    memset(&def, 0, sizeof(def));
    def.name = name;
    def.qualified_name = class_qn;
    def.label = label;
    def.file_path = ctx->rel_path;
    def.start_line = ts_node_start_point(node).row + TS_LINE_OFFSET;
    def.end_line = ts_node_end_point(node).row + TS_LINE_OFFSET;
    def.lines = (int)(def.end_line - def.start_line + TS_LINE_OFFSET);
    def.is_exported = def_is_exported(ctx, node, name);
    if (ctx->language == CBM_LANG_CSHARP && !ctx->enclosing_class_qn) {
        def.decl_namespace = cs_type_decl_namespace(ctx, node);
    }
    def.base_classes = extract_base_classes(a, node, ctx->source);
    def.decorators = extract_decorators(a, node, ctx->source, ctx->language, spec);
    def.docstring = extract_docstring(ctx, node);

    cbm_defs_push(&ctx->result->defs, a, def);

    if (strcmp(label, "Enum") == 0) {
        extract_enum_members(ctx, node, class_qn);
    }

    // Extract methods inside the class
    int methods_from = ctx->result->defs.count;
    extract_class_methods(ctx, node, class_qn, spec);

    // Extract typed struct/class fields (for cross-file LSP type resolution)
    int fields_from = ctx->result->defs.count;
    extract_class_fields(ctx, node, class_qn, spec);
    fence_fields_named_like_methods(ctx, methods_from, fields_from);

    // Extract class-level variables (field declarations not already Fields)
    extract_class_variables(ctx, node, class_qn, spec, fields_from);

    // C# 12 primary-constructor parameters: declared on the class line
    // (`class Foo(IBar bar, IBaz baz) : Base { ... }`) and bound to implicit
    // captured fields accessible from any instance member. Tree-sitter c-sharp
    // wraps them inside the hidden _class_declaration_initializer node, so the
    // `parameters` field on class_declaration may not always resolve directly;
    // iterate top-level children for parameter_list as a robust fallback.
    if (ctx->language == CBM_LANG_CSHARP) {
        TSNode primary_params = ts_node_child_by_field_name(node, TS_FIELD("parameters"));
        if (ts_node_is_null(primary_params)) {
            uint32_t total = ts_node_child_count(node);
            for (uint32_t i = 0; i < total; i++) {
                TSNode c = ts_node_child(node, i);
                if (!ts_node_is_null(c) && strcmp(ts_node_type(c), "parameter_list") == 0) {
                    primary_params = c;
                    break;
                }
            }
        }
        if (!ts_node_is_null(primary_params)) {
            uint32_t pcount = ts_node_child_count(primary_params);
            for (uint32_t k = 0; k < pcount; k++) {
                TSNode p = ts_node_child(primary_params, k);
                if (ts_node_is_null(p) || !ts_node_is_named(p)) {
                    continue;
                }
                char *pname = resolve_param_name(a, p, ctx->source);
                if (!pname || !pname[0]) {
                    continue;
                }
                char *ptype = resolve_param_type_text(a, p, ctx->source);
                if (!ptype || !ptype[0]) {
                    continue;
                }
                CBMDefinition pdef;
                memset(&pdef, 0, sizeof(pdef));
                pdef.name = pname;
                pdef.qualified_name = cbm_arena_sprintf(a, "%s.%s", class_qn, pname);
                pdef.label = "Field";
                pdef.file_path = ctx->rel_path;
                pdef.parent_class = class_qn;
                pdef.return_type = ptype;
                pdef.start_line = ts_node_start_point(p).row + TS_LINE_OFFSET;
                pdef.end_line = ts_node_end_point(p).row + TS_LINE_OFFSET;
                pdef.is_exported = false;
                cbm_defs_push(&ctx->result->defs, a, pdef);
            }
        }
    }
}

/* The alias a C typedef declarator introduces: the type_identifier at the end
 * of its pointer / array / function / parenthesized declarator chain
 * (`typedef int (*cmp_fn)(const void *, const void *);` names cmp_fn). The C
 * grammar lexes stdint-style names as primitive_type (`typedef unsigned
 * uint32_t;` in a compat header), so that leaf counts as well. */
static TSNode c_typedef_alias_node(TSNode decl) {
    for (int depth = 0; depth < DECLARATOR_DEPTH_LIMIT && !ts_node_is_null(decl); depth++) {
        const char *dk = ts_node_type(decl);
        if (strcmp(dk, "type_identifier") == 0 || strcmp(dk, "primitive_type") == 0) {
            return decl;
        }
        TSNode inner = ts_node_child_by_field_name(decl, TS_FIELD("declarator"));
        if (ts_node_is_null(inner) && ts_node_named_child_count(decl) > 0) {
            inner = ts_node_named_child(decl, 0);
        }
        decl = inner;
    }
    TSNode null_node = {0};
    return null_node;
}

/* C/C++ `typedef`: one def per alias name its declarators introduce.
 *   typedef struct { ... } Name;    -> the anonymous struct IS Name: Class/Enum
 *                                      Name with its fields / enum members
 *   typedef struct Tag { ... } Tag; -> nothing extra: the struct def Tag (the
 *                                      walk reaches the specifier) is the entity
 *   typedef struct Tag Name;        -> Type Name (alias; the struct is a
 *   typedef struct Tag Tag;            reference, see is_c_tag_reference). An
 *   typedef unsigned int Name;         identity alias of an incomplete struct is
 *   typedef int (*Name)(int);          often the only declaration of an opaque
 *                                      handle type in the repo.
 * The type_definition span and the doc comment above it belong to every alias.
 * QN scheme unchanged: <module>.<Name>, or <enclosing class>.<Name> inside a
 * C++ class body. drop_c_typedefs_shadowed_by_tags then removes an alias whose
 * QN a struct/union/enum definition in the same file holds. */
static void extract_c_typedef(CBMExtractCtx *ctx, TSNode node, const CBMLangSpec *spec) {
    CBMArena *a = ctx->arena;
    TSNode type = ts_node_child_by_field_name(node, TS_FIELD("type"));
    const char *tk = ts_node_is_null(type) ? "" : ts_node_type(type);
    bool tag_kind = strcmp(tk, "struct_specifier") == 0 || strcmp(tk, "union_specifier") == 0 ||
                    strcmp(tk, "enum_specifier") == 0 || strcmp(tk, "class_specifier") == 0;
    bool has_body =
        tag_kind && !ts_node_is_null(ts_node_child_by_field_name(type, TS_FIELD("body")));
    TSNode tag_node = {0};
    if (tag_kind) {
        tag_node = ts_node_child_by_field_name(type, TS_FIELD("name"));
    }
    /* Only a tag DEFINED here makes a same-named alias redundant. */
    const char *tag =
        (ts_node_is_null(tag_node) || !has_body) ? NULL : cbm_node_text(a, tag_node, ctx->source);
    bool anonymous_body = has_body && ts_node_is_null(tag_node);

    TSTreeCursor cursor = ts_tree_cursor_new(node);
    bool more = ts_tree_cursor_goto_first_child(&cursor);
    for (; more; more = ts_tree_cursor_goto_next_sibling(&cursor)) {
        const char *field = ts_tree_cursor_current_field_name(&cursor);
        if (!field || strcmp(field, "declarator") != 0) {
            continue;
        }
        TSNode decl = ts_tree_cursor_current_node(&cursor);
        TSNode alias_node = c_typedef_alias_node(decl);
        char *name = ts_node_is_null(alias_node) ? NULL : cbm_node_text(a, alias_node, ctx->source);
        if (!name || !name[0] || (tag && strcmp(tag, name) == 0)) {
            continue;
        }
        if (anonymous_body && ts_node_eq(decl, alias_node)) {
            /* its doc is the comment above the typedef (doc_anchor_c) */
            emit_class_def(ctx, type, spec, tk, name);
            anonymous_body = false; /* a second plain name is an alias of the first */
            continue;
        }
        CBMDefinition def;
        memset(&def, 0, sizeof(def));
        def.name = name;
        def.qualified_name =
            ctx->enclosing_class_qn
                ? cbm_arena_sprintf(a, "%s.%s", ctx->enclosing_class_qn, name)
                : cbm_fqn_compute_source_lang(a, ctx->project, ctx->rel_path, name, ctx->language);
        def.label = "Type";
        def.file_path = ctx->rel_path;
        def.start_line = ts_node_start_point(node).row + TS_LINE_OFFSET;
        def.end_line = ts_node_end_point(node).row + TS_LINE_OFFSET;
        def.lines = (int)(def.end_line - def.start_line + TS_LINE_OFFSET);
        def.is_exported = cbm_is_exported(name, ctx->language);
        def.docstring = extract_docstring(ctx, node);
        cbm_defs_push(&ctx->result->defs, a, def);
    }
    ts_tree_cursor_delete(&cursor);
    /* No plain declarator named the anonymous enum (`typedef enum {A, B} *p;`):
     * its enumerators are still names of the enclosing scope. */
    if (anonymous_body && c_enum_lang(ctx->language) && strcmp(tk, "enum_specifier") == 0) {
        extract_enum_members(ctx, type, NULL);
    }
}

/* `typedef struct X X;` plus `struct X { ... };` in one file give the alias and
 * the definition one QN, and the later line would win the graph upsert. The
 * definition (fields, enum members, span) is the entity: drop the alias. Only
 * defs from `first` on (this extraction pass) are considered, so the
 * preprocessed rescue pass never filters the raw pass's defs. */
static void drop_c_typedefs_shadowed_by_tags(CBMExtractCtx *ctx, int first) {
    CBMDefArray *defs = &ctx->result->defs;
    bool any_alias = false;
    for (int i = first; i < defs->count && !any_alias; i++) {
        any_alias = defs->items[i].label && strcmp(defs->items[i].label, "Type") == 0;
    }
    if (!any_alias) {
        return;
    }
    CBMHashTable *tags = cbm_ht_create(CBM_SZ_64);
    if (!tags) {
        return;
    }
    for (int i = first; i < defs->count; i++) {
        const CBMDefinition *d = &defs->items[i];
        if (d->label && d->qualified_name &&
            (strcmp(d->label, "Class") == 0 || strcmp(d->label, "Enum") == 0)) {
            cbm_ht_set(tags, d->qualified_name, (void *)d);
        }
    }
    int w = first;
    for (int i = first; i < defs->count; i++) {
        const CBMDefinition *d = &defs->items[i];
        if (d->label && d->qualified_name && strcmp(d->label, "Type") == 0 &&
            cbm_ht_has(tags, d->qualified_name)) {
            continue;
        }
        defs->items[w++] = defs->items[i];
    }
    defs->count = w;
    cbm_ht_free(tags);
}

// Find the body/members node inside a class node
static TSNode find_class_body(TSNode class_node) {
    TSNode body = ts_node_child_by_field_name(class_node, TS_FIELD("body"));
    if (!ts_node_is_null(body)) {
        return body;
    }
    // Fallback: search children for known body node types
    static const char *body_types[] = {"field_declaration_list", "compound_statement", "block",
                                       NULL};
    uint32_t count = ts_node_child_count(class_node);
    for (uint32_t i = 0; i < count; i++) {
        TSNode child = ts_node_child(class_node, i);
        const char *ck = ts_node_type(child);
        for (const char **t = body_types; *t; t++) {
            if (strcmp(ck, *t) == 0) {
                return child;
            }
        }
    }
    TSNode null_node = {0};
    return null_node;
}

// Try to extract method name from a node, with language-specific fallbacks.
static TSNode resolve_method_name(TSNode child, CBMLanguage lang) {
    TSNode name_node = func_name_node(child);
    if (!ts_node_is_null(name_node)) {
        return name_node;
    }

    const char *ck = ts_node_type(child);

    if (((lang == CBM_LANG_C || lang == CBM_LANG_CPP) && strcmp(ck, "function_definition") == 0) ||
        (lang == CBM_LANG_CSHARP && strcmp(ck, "operator_declaration") == 0)) {
        return cbm_resolve_func_name(child, lang);
    }

    TSNode null_node = {0};
    return null_node;
}

// Push a single method definition
static void push_method_def(CBMExtractCtx *ctx, TSNode child, const char *class_qn,
                            const CBMLangSpec *spec, TSNode name_node) {
    CBMArena *a = ctx->arena;

    char *name = cbm_func_name_node_text(a, name_node, ctx->source, ctx->language);
    if (!name || !name[0]) {
        return;
    }
    const char *method_qn = cbm_arena_sprintf(a, "%s.%s", class_qn, name);

    CBMDefinition def;
    memset(&def, 0, sizeof(def));
    def.name = name;
    def.qualified_name = method_qn;
    def.label = "Method";
    def.file_path = ctx->rel_path;
    def.parent_class = class_qn;
    def.start_line = ts_node_start_point(child).row + TS_LINE_OFFSET;
    def.end_line = ts_node_end_point(child).row + TS_LINE_OFFSET;
    def.lines = (int)(def.end_line - def.start_line + TS_LINE_OFFSET);
    def.is_exported = def_is_exported(ctx, child, name);
    if (ctx->language == CBM_LANG_RUST &&
        strcmp(ts_node_type(child), "function_signature_item") == 0) {
        def.is_abstract = true;
    }

    TSNode params = find_function_params(child, ctx->language);
    if (!ts_node_is_null(params)) {
        def.signature = cbm_node_text(a, params, ctx->source);
        def.param_types = extract_param_types(a, params, ctx->source);
        def.signature_param_types = extract_signature_param_types(
            a, params, ctx->source, ctx->language, &def.signature_param_count);
    }

    // Return type (same fields as extract_func_def)
    {
        static const char *rt_fields[] = {"return_type", "type", NULL};
        static const char *cs_rt_fields[] = {"returns", "type", NULL};
        const char **rt_list = ctx->language == CBM_LANG_CSHARP ? cs_rt_fields : rt_fields;
        for (const char **f = rt_list; *f; f++) {
            TSNode rt = ts_node_child_by_field_name(child, *f, (uint32_t)strlen(*f));
            if (!ts_node_is_null(rt)) {
                def.return_type = c_declared_return_type(ctx, child, rt);
                break;
            }
        }
    }

    // C++: trailing return type (auto method() -> Type)
    if (def.return_type && strcmp(def.return_type, "auto") == 0 && ctx->language == CBM_LANG_CPP) {
        resolve_cpp_trailing_return(a, child, ctx->source, &def);
    }

    def.decorators = extract_decorators(a, child, ctx->source, ctx->language, spec);
    if (ctx->language == CBM_LANG_CPP) {
        def_set_type_params(a, &def, cpp_template_param_names(a, child, ctx->source));
    }
    def.docstring = extract_docstring(ctx, child);

    if (spec->branching_node_types && spec->branching_node_types[0]) {
        set_def_complexity(&def, child, spec);
    }

    // A method on a class defined in a test file is itself a test, same as free
    // functions (#1294).
    def.is_test = ctx->result->is_test_file;

    cbm_defs_push(&ctx->result->defs, a, def);
}

/* Members of a class body, flattened through conditional blocks: a method,
 * field or variable inside #if/#ifdef/#else/#elif (cbm_conditional_block_types:
 * C, C++, C#) is still a member of its class, and its
 * #else twin is a variant of the same member (graph_buffer.c, "Definition
 * variants"). One tree cursor: linear in the body's width, no recursion and
 * no conditional depth cap (#2388). */
typedef struct {
    TSTreeCursor cursor;
    const char **conditional;
    int depth; /* conditional blocks entered below the body */
    bool started;
    bool named;
} member_iter_t;

static void member_iter_init(member_iter_t *it, TSNode body, CBMLanguage lang, bool named) {
    it->cursor = ts_tree_cursor_new(body);
    it->conditional = cbm_conditional_block_types(lang);
    it->depth = 0;
    it->started = false;
    it->named = named;
}

static void member_iter_done(member_iter_t *it) {
    ts_tree_cursor_delete(&it->cursor);
}

static bool member_iter_advance(member_iter_t *it) {
    if (!it->started) {
        it->started = true;
        return ts_tree_cursor_goto_first_child(&it->cursor);
    }
    while (!ts_tree_cursor_goto_next_sibling(&it->cursor)) {
        if (it->depth == 0) {
            return false;
        }
        ts_tree_cursor_goto_parent(&it->cursor);
        it->depth--;
    }
    return true;
}

static bool member_iter_next(member_iter_t *it, TSNode *out) {
    for (bool have = member_iter_advance(it); have; have = member_iter_advance(it)) {
        TSNode node = ts_tree_cursor_current_node(&it->cursor);
        while (it->conditional && cbm_kind_in_set(node, it->conditional) &&
               ts_tree_cursor_goto_first_child(&it->cursor)) {
            it->depth++;
            node = ts_tree_cursor_current_node(&it->cursor);
        }
        if (it->conditional && cbm_kind_in_set(node, it->conditional)) {
            continue; /* an empty conditional block holds no member */
        }
        if (it->named && !ts_node_is_named(node)) {
            continue;
        }
        *out = node;
        return true;
    }
    return false;
}

/* True for a C# 14 extension block. The vendored tree-sitter-c-sharp has no
 * `extension` production, so `extension(string text) { ... }` parses as a
 * constructor_declaration named `extension` and nothing flags it: has_error
 * stays 0. A constructor carries its own type's name, so this shape can only be
 * a genuine constructor inside a type literally called `extension` (#2071). */
bool cbm_csharp_is_extension_block(TSNode node, TSNode class_node, const char *source) {
    if (strcmp(ts_node_type(node), "constructor_declaration") != 0) {
        return false;
    }
    TSNode name = resolve_method_name(node, CBM_LANG_CSHARP);
    if (ts_node_is_null(name)) {
        return false;
    }
    const size_t kw_len = sizeof("extension") - 1;
    uint32_t len = ts_node_end_byte(name) - ts_node_start_byte(name);
    if (len != kw_len || strncmp(source + ts_node_start_byte(name), "extension", kw_len) != 0) {
        return false;
    }
    TSNode type_name = ts_node_child_by_field_name(class_node, TS_FIELD("name"));
    if (!ts_node_is_null(type_name)) {
        const char *type_text = source + ts_node_start_byte(type_name);
        uint32_t tlen = ts_node_end_byte(type_name) - ts_node_start_byte(type_name);
        /* A verbatim identifier names the same type: class @extension may
         * declare a genuine constructor spelled extension(). */
        if (tlen > 0 && type_text[0] == '@') {
            type_text++;
            tlen--;
        }
        if (tlen == kw_len && strncmp(type_text, "extension", kw_len) == 0) {
            return false;
        }
    }
    return true;
}

/* Lift the members of a misparsed C# 14 extension block onto the enclosing
 * type. They sit in the block the grammar took for a constructor body, which
 * nothing recurses into, so every one of them was dropped. Methods land there
 * as local_function_statement; a property in the block parses as ERROR and is
 * beyond recovery without a grammar that knows the construct (#2071). */
static void extract_csharp_extension_members(CBMExtractCtx *ctx, TSNode ext_node,
                                             const char *class_qn, const CBMLangSpec *spec) {
    TSNode body = cbm_find_child_by_kind(ext_node, "block");
    if (ts_node_is_null(body)) {
        return;
    }
    member_iter_t it;
    member_iter_init(&it, body, ctx->language, false);
    TSNode member;
    while (member_iter_next(&it, &member)) {
        if (strcmp(ts_node_type(member), "local_function_statement") != 0) {
            continue;
        }
        TSNode name = resolve_method_name(member, ctx->language);
        if (ts_node_is_null(name)) {
            continue;
        }
        push_method_def(ctx, member, class_qn, spec, name);
    }
    member_iter_done(&it);
}

// Extract methods inside a class body
static void extract_class_methods(CBMExtractCtx *ctx, TSNode class_node, const char *class_qn,
                                  const CBMLangSpec *spec) {
    TSNode body = find_class_body(class_node);
    if (ts_node_is_null(body)) {
        return;
    }

    member_iter_t it;
    member_iter_init(&it, body, ctx->language, false);
    TSNode child;
    while (member_iter_next(&it, &child)) {
        /* C# 14 extension block: emit the members it holds as methods of the
         * enclosing type, rather than the block itself as a constructor named
         * `extension` with its members buried in the body (#2071). */
        if (ctx->language == CBM_LANG_CSHARP &&
            cbm_csharp_is_extension_block(child, class_node, ctx->source)) {
            extract_csharp_extension_members(ctx, child, class_qn, spec);
            continue;
        }

        // A member template: the template_declaration's last part is the method.
        TSNode method_node = child;
        uint32_t template_parts = ts_node_named_child_count(child);
        if (ctx->language == CBM_LANG_CPP &&
            strcmp(ts_node_type(child), "template_declaration") == 0 && template_parts > 0) {
            method_node = ts_node_named_child(child, template_parts - 1);
        }

        if (!cbm_kind_in_set(method_node, spec->function_node_types)) {
            continue;
        }

        TSNode name_node = resolve_method_name(method_node, ctx->language);
        if (ts_node_is_null(name_node)) {
            continue;
        }

        push_method_def(ctx, method_node, class_qn, spec, name_node);
    }
    member_iter_done(&it);
}

// --- Rust impl block extraction ---

static void extract_rust_impl(CBMExtractCtx *ctx, TSNode node, const CBMLangSpec *spec) {
    CBMArena *a = ctx->arena;

    TSNode type_node = ts_node_child_by_field_name(node, TS_FIELD("type"));
    if (ts_node_is_null(type_node)) {
        return;
    }

    char *type_name = cbm_node_text(a, type_node, ctx->source);
    if (!type_name || !type_name[0]) {
        return;
    }
    /* Strip generic args from the implementing type: `Buffer<T>` → `Buffer`,
     * `Wrapper<T>` → `Wrapper`. The struct identity is the base name. */
    {
        char *lt = strchr(type_name, '<');
        if (lt) {
            *lt = '\0';
        }
    }

    const char *type_qn = cbm_fqn_compute(a, ctx->project, ctx->rel_path, type_name);

    // Check for "impl Trait for Struct" pattern
    const char *impl_trait = NULL;
    TSNode trait_node = ts_node_child_by_field_name(node, TS_FIELD("trait"));
    if (!ts_node_is_null(trait_node)) {
        char *trait_name = cbm_node_text(a, trait_node, ctx->source);
        /* Strip generic args from the trait: `From<Feet>` → `From`,
         * `Index<usize>` → `Index`, `AsRef<str>` → `AsRef`. Qualified paths
         * like `io::Write` / `fmt::Display` have no `<` and are preserved. */
        if (trait_name) {
            char *lt = strchr(trait_name, '<');
            if (lt) {
                *lt = '\0';
            }
        }
        if (trait_name && trait_name[0]) {
            CBMImplTrait it = {0};
            it.trait_name = trait_name;
            it.struct_name = type_name;
            it.struct_qn = type_qn;
            cbm_impltrait_push(&ctx->result->impl_traits, a, it);
            impl_trait = trait_name;
        }
    }

    // Extract methods inside impl body
    TSNode body = ts_node_child_by_field_name(node, TS_FIELD("body"));
    if (ts_node_is_null(body)) {
        return;
    }

    uint32_t count = ts_node_child_count(body);
    for (uint32_t i = 0; i < count; i++) {
        TSNode child = ts_node_child(body, i);
        if (ts_node_is_null(child)) {
            continue;
        }
        if (!cbm_kind_in_set(child, spec->function_node_types)) {
            continue;
        }

        TSNode name_node = func_name_node(child);
        if (ts_node_is_null(name_node)) {
            continue;
        }

        char *name = cbm_node_text(a, name_node, ctx->source);
        if (!name || !name[0]) {
            continue;
        }

        const char *method_qn = cbm_arena_sprintf(a, "%s.%s", type_qn, name);

        CBMDefinition def;
        memset(&def, 0, sizeof(def));
        def.name = name;
        def.qualified_name = method_qn;
        def.label = "Method";
        def.file_path = ctx->rel_path;
        def.parent_class = type_qn;
        def.impl_trait = impl_trait;
        def.start_line = ts_node_start_point(child).row + TS_LINE_OFFSET;
        def.end_line = ts_node_end_point(child).row + TS_LINE_OFFSET;
        def.is_exported = cbm_is_exported(name, ctx->language);

        TSNode params = ts_node_child_by_field_name(child, TS_FIELD("parameters"));
        if (!ts_node_is_null(params)) {
            def.signature = cbm_node_text(a, params, ctx->source);
            def.param_types = extract_param_types(a, params, ctx->source);
            def.signature_param_types = extract_signature_param_types(
                a, params, ctx->source, ctx->language, &def.signature_param_count);
        }

        // Return type, as extract_func_def reads it for a free `fn`.
        TSNode rt = ts_node_child_by_field_name(child, TS_FIELD("return_type"));
        if (!ts_node_is_null(rt)) {
            def.return_type = cbm_node_text(a, rt, ctx->source);
            def.return_types = extract_return_types(a, rt, ctx->source);
        }

        if (spec->branching_node_types && spec->branching_node_types[0]) {
            set_def_complexity(&def, child, spec);
        }
        def.docstring = extract_docstring(ctx, child);

        cbm_defs_push(&ctx->result->defs, a, def);
    }
}

// --- Variable extraction ---

// Helper to push a Variable definition
static void push_var_def_doc(CBMExtractCtx *ctx, const char *name, TSNode node, const char *doc) {
    if (!name || !name[0] || strcmp(name, "_") == 0) {
        return;
    }
    CBMArena *a = ctx->arena;
    CBMDefinition def;
    memset(&def, 0, sizeof(def));
    def.name = name;
    def.qualified_name =
        cbm_fqn_compute_source_lang(a, ctx->project, ctx->rel_path, name, ctx->language);
    def.label = "Variable";
    def.file_path = ctx->rel_path;
    /* Class-body variables record their declaring class (set by
     * extract_class_variables); the QN stays module-level as before, so this
     * is additive metadata that lets cross-file resolution attach the
     * property to its receiver type. */
    def.parent_class = ctx->var_parent_class;
    def.start_line = ts_node_start_point(node).row + TS_LINE_OFFSET;
    def.end_line = ts_node_end_point(node).row + TS_LINE_OFFSET;
    def.is_exported = cbm_is_exported(name, ctx->language);
    def.docstring = doc;
    cbm_defs_push(&ctx->result->defs, a, def);
}

static void push_var_def(CBMExtractCtx *ctx, const char *name, TSNode node) {
    if (!name || !name[0] || strcmp(name, "_") == 0) {
        return;
    }
    push_var_def_doc(ctx, name, node, extract_member_docstring(ctx, node));
}

// Helper: extract name from a declarator chain (C/C++)
// declaration > init_declarator > declarator (may be pointer_declarator > identifier)
static const char *extract_c_declarator_name(CBMArena *a, TSNode decl, const char *source) {
    // Try "declarator" field on the declaration
    TSNode declarator = ts_node_child_by_field_name(decl, TS_FIELD("declarator"));
    if (ts_node_is_null(declarator)) {
        return NULL;
    }

    // Could be init_declarator wrapping the actual declarator
    const char *dk = ts_node_type(declarator);
    if (strcmp(dk, "init_declarator") == 0) {
        declarator = ts_node_child_by_field_name(declarator, TS_FIELD("declarator"));
        if (ts_node_is_null(declarator)) {
            return NULL;
        }
        dk = ts_node_type(declarator);
    }
    // Unwrap pointer_declarator
    while (strcmp(dk, "pointer_declarator") == 0 || strcmp(dk, "reference_declarator") == 0) {
        declarator = ts_node_child_by_field_name(declarator, TS_FIELD("declarator"));
        if (ts_node_is_null(declarator)) {
            return NULL;
        }
        dk = ts_node_type(declarator);
    }
    if (strcmp(dk, "identifier") == 0) {
        return cbm_node_text(a, declarator, source);
    }
    return NULL;
}

// Helper: extract name from a C# field_declaration (declarator > name)
static const char *extract_cs_field_name(CBMArena *a, TSNode field, const char *source) {
    TSNode declarator = ts_node_child_by_field_name(field, TS_FIELD("declarator"));
    if (ts_node_is_null(declarator)) {
        // Try iterating children for variable_declarator
        uint32_t n = ts_node_named_child_count(field);
        for (uint32_t i = 0; i < n; i++) {
            TSNode child = ts_node_named_child(field, i);
            if (strcmp(ts_node_type(child), "variable_declarator") == 0) {
                declarator = child;
                break;
            }
        }
    }
    if (ts_node_is_null(declarator)) {
        return NULL;
    }
    TSNode name = ts_node_child_by_field_name(declarator, TS_FIELD("name"));
    if (!ts_node_is_null(name)) {
        return cbm_node_text(a, name, source);
    }
    return NULL;
}

/* ── Variable name extractors by language group ─────────────────── */

// C# variable extraction: handle field_declaration with nested variable_declaration.
static void extract_csharp_vars(CBMExtractCtx *ctx, TSNode node, CBMArena *a) {
    const char *fname = extract_cs_field_name(a, node, ctx->source);
    if (fname) {
        push_var_def(ctx, fname, node);
        return;
    }
    /* All declarators have this field as their documentation anchor. Keep one
     * immutable arena string, while each variable retains its own identity. A
     * text that could not be collected whole is no doc of any of them; it is
     * not looked up again per declarator. */
    bool complete = false;
    const char *doc = extract_member_docstring_status(ctx, node, &complete);
    if (!complete) {
        doc = NULL;
    }
    uint32_t n = ts_node_named_child_count(node);
    for (uint32_t i = 0; i < n; i++) {
        TSNode child = ts_node_named_child(node, i);
        if (strcmp(ts_node_type(child), "variable_declaration") != 0) {
            continue;
        }
        uint32_t nc = ts_node_named_child_count(child);
        for (uint32_t j = 0; j < nc; j++) {
            TSNode decl = ts_node_named_child(child, j);
            if (strcmp(ts_node_type(decl), "variable_declarator") == 0) {
                TSNode id = ts_node_child_by_field_name(decl, TS_FIELD("name"));
                if (ts_node_is_null(id)) {
                    id = cbm_find_child_by_kind(decl, "identifier");
                }
                if (!ts_node_is_null(id)) {
                    const char *name = cbm_node_text(a, id, ctx->source);
                    push_var_def_doc(ctx, name, decl, doc);
                }
            }
        }
    }
}

/* Check if a tree-sitter node type is an enum member declaration. */
static bool is_enum_member_kind(const char *kind) {
    return strcmp(kind, "enum_member_declaration") == 0 || strcmp(kind, "enumerator") == 0;
}

/* How an enum's members are named.
 *
 * The member QN is `<enum QN>.<member>`, with one exception: a C-family
 * UNSCOPED enum (c_enum_lang, not `enum class` / `enum struct`). Its enumerators
 * live in the scope that holds the enum, so their QN is `<scope QN>.<member>`
 * and `class_qn` -- NULL for an anonymous enum -- is not a segment. That scope
 * is the module, or in C++ the enclosing namespace or class; a C struct is none
 * (c_enum_scope_is_class). Every C-family enumerator of a named enum carries `parent_class` = the
 * enum's QN, which is what ties a flattened enumerator to its enum. */
typedef struct {
    const char *class_qn; /* the enum's QN; NULL for an anonymous enum */
    bool c_enum;          /* a C-family enum_specifier */
    bool flat;            /* the member QN leaves the enum's name out */
} enum_member_scope_t;

/* One enum member -> a Variable def. `doc_node` is the node whose leading
 * comments document it: the member itself, or the ERROR that opens its slot
 * in a macro-wrapped C list (see extract_c_enum_members). */
static void push_enum_member(CBMExtractCtx *ctx, TSNode member, TSNode doc_node,
                             const enum_member_scope_t *scope) {
    CBMArena *a = ctx->arena;
    TSNode mname = ts_node_child_by_field_name(member, TS_FIELD("name"));
    if (ts_node_is_null(mname)) {
        mname = cbm_find_child_by_kind(member, "identifier");
    }
    if (ts_node_is_null(mname)) {
        return;
    }
    char *member_name = cbm_node_text(a, mname, ctx->source);
    if (!member_name || !member_name[0]) {
        return;
    }
    CBMDefinition mdef;
    memset(&mdef, 0, sizeof(mdef));
    mdef.name = member_name;
    if (!scope->flat) {
        mdef.qualified_name = cbm_arena_sprintf(a, "%s.%s", scope->class_qn, member_name);
    } else if (ctx->enclosing_class_qn && c_enum_scope_is_class(ctx->language)) {
        mdef.qualified_name = cbm_arena_sprintf(a, "%s.%s", ctx->enclosing_class_qn, member_name);
    } else {
        mdef.qualified_name =
            cbm_fqn_compute_source_lang(a, ctx->project, ctx->rel_path, member_name, ctx->language);
    }
    if (scope->c_enum && scope->class_qn) {
        mdef.parent_class = scope->class_qn;
    }
    mdef.label = "Variable";
    mdef.file_path = ctx->rel_path;
    mdef.start_line = ts_node_start_point(member).row + TS_LINE_OFFSET;
    mdef.end_line = ts_node_end_point(member).row + TS_LINE_OFFSET;
    mdef.docstring = extract_member_docstring(ctx, doc_node);
    cbm_defs_push(&ctx->result->defs, a, mdef);
}

typedef struct {
    int depth;     /* parentheses an ERROR child opened and none closed yet */
    bool open;     /* the current slot has no constant yet */
    bool has_head; /* an ERROR opened the current slot: `head` is that node */
    TSNode head;
} c_enum_slot_t;

/* The parentheses and slot separators an ERROR child of the list carries. */
static void c_enum_slot_scan_error(TSNode err, c_enum_slot_t *slot) {
    if (slot->open && !slot->has_head) {
        slot->head = err;
        slot->has_head = true;
    }
    uint32_t n = ts_node_child_count(err);
    for (uint32_t i = 0; i < n; i++) {
        const char *k = ts_node_type(ts_node_child(err, i));
        if (strcmp(k, "(") == 0) {
            slot->depth++;
        } else if (strcmp(k, ")") == 0) {
            if (slot->depth > 0) {
                slot->depth--;
            }
        } else if (strcmp(k, ",") == 0 && slot->depth == 0) {
            slot->open = true;
            slot->has_head = false;
        }
    }
}

/* A C-family enumerator_list under error recovery. A macro in the list --
 *     CURLOPT(CURLOPT_URL, CURLOPTTYPE_STRINGPOINT, 2),
 *     CURLINFO_SPEED CURL_DEPRECATED(7.55.0, "...") = CURLINFO_DOUBLE + 9,
 * -- is not enumerator grammar: the parser keeps every bare identifier it can
 * as an `enumerator` and wraps the rest in ERROR nodes, so macro arguments and
 * value operands come back as constants that do not exist (and, flattened,
 * would take the plain QN of the macro they really are). The constant is the
 * enumerator that OPENS a slot: the first one after `{` or after a `,` outside
 * parentheses. A macro call that opens the slot hands that role to its first
 * argument (the X-macro form), and the comment above the call documents it.
 * A well-formed list has one enumerator per slot, so nothing changes there. */
static void extract_c_enum_members(CBMExtractCtx *ctx, TSNode body,
                                   const enum_member_scope_t *scope) {
    c_enum_slot_t slot = {.depth = 0, .open = true, .has_head = false, .head = body};
    TSTreeCursor cur = ts_tree_cursor_new(body);
    if (ts_tree_cursor_goto_first_child(&cur)) {
        do {
            TSNode child = ts_tree_cursor_current_node(&cur);
            const char *ck = ts_node_type(child);
            if (strcmp(ck, ",") == 0) {
                if (slot.depth == 0) {
                    slot.open = true;
                    slot.has_head = false;
                }
            } else if (strcmp(ck, "ERROR") == 0) {
                c_enum_slot_scan_error(child, &slot);
            } else if (strcmp(ck, "enumerator") == 0 && slot.open) {
                push_enum_member(ctx, child, slot.has_head ? slot.head : child, scope);
                slot.open = false;
            }
        } while (ts_tree_cursor_goto_next_sibling(&cur));
    }
    ts_tree_cursor_delete(&cur);
}

/* Extract enum members as Variable nodes. */
static void extract_enum_members(CBMExtractCtx *ctx, TSNode node, const char *class_qn) {
    TSNode body = find_class_body(node);
    if (ts_node_is_null(body)) {
        return;
    }
    enum_member_scope_t scope = {.class_qn = class_qn, .c_enum = false, .flat = false};
    scope.c_enum = c_enum_lang(ctx->language) && strcmp(ts_node_type(node), "enum_specifier") == 0;
    scope.flat = scope.c_enum && (!class_qn || !c_enum_is_scoped(node));
    if (scope.c_enum) {
        extract_c_enum_members(ctx, body, &scope);
        return;
    }
    uint32_t mc = ts_node_named_child_count(body);
    for (uint32_t mi = 0; mi < mc; mi++) {
        TSNode member = ts_node_named_child(body, mi);
        if (is_enum_member_kind(ts_node_type(member))) {
            push_enum_member(ctx, member, member, &scope);
        }
    }
}

/* The name of a language without a rule of its own: name field → C-declarator
 * → first identifier. */
static void extract_var_names_generic(CBMExtractCtx *ctx, TSNode node) {
    CBMArena *a = ctx->arena;
    TSNode name_node = ts_node_child_by_field_name(node, TS_FIELD("name"));
    if (!ts_node_is_null(name_node)) {
        push_var_def(ctx, cbm_node_text(a, name_node, ctx->source), node);
        return;
    }
    const char *cname = extract_c_declarator_name(a, node, ctx->source);
    if (cname) {
        push_var_def(ctx, cname, node);
        return;
    }
    uint32_t n = ts_node_named_child_count(node);
    for (uint32_t i = 0; i < n; i++) {
        TSNode child = ts_node_named_child(node, i);
        if (strcmp(ts_node_type(child), "identifier") == 0) {
            push_var_def(ctx, cbm_node_text(a, child, ctx->source), node);
            return;
        }
    }
}

/* ── Variable name extraction dispatcher ────────────────────────── */

static void extract_var_names(CBMExtractCtx *ctx, TSNode node) {
    CBMArena *a = ctx->arena;
    switch (ctx->language) {
    case CBM_LANG_CSHARP:
        extract_csharp_vars(ctx, node, a);
        break;
    case CBM_LANG_CPP:
    case CBM_LANG_C: {
        const char *vname = extract_c_declarator_name(a, node, ctx->source);
        if (vname) {
            push_var_def(ctx, vname, node);
        }
        break;
    }
    case CBM_LANG_RUST: {
        TSNode name_node = ts_node_child_by_field_name(node, TS_FIELD("name"));
        if (!ts_node_is_null(name_node)) {
            push_var_def(ctx, cbm_node_text(a, name_node, ctx->source), node);
        }
        break;
    }
    default:
        extract_var_names_generic(ctx, node);
        break;
    }
}

static void extract_variables(CBMExtractCtx *ctx, TSNode root, const CBMLangSpec *spec) {
    if (!spec->variable_node_types || !spec->variable_node_types[0]) {
        return;
    }

    // `root` is the file's root node (the sole caller passes ctx->root), so it
    // is the parent of every top-level child and the module-level check is
    // invariant across the loop — hoist it out (and it's now O(1) via _p).
    // NB: this short-circuit relies on `root` always being the file root; if a
    // future caller passes a non-root node, restore the per-child check.
    if (!cbm_is_module_level_p(root, ctx->language)) {
        return;
    }

    // Iterate top-level children via a cursor (O(n) total) instead of
    // ts_node_child(root, i) per index, which is O(i) each → O(n²) on files
    // with tens of thousands of top-level statements (e.g. generated/fixture
    // files).
    TSTreeCursor cursor = ts_tree_cursor_new(root);
    if (ts_tree_cursor_goto_first_child(&cursor)) {
        do {
            TSNode child = ts_tree_cursor_current_node(&cursor);

            if (cbm_kind_in_set(child, spec->variable_node_types)) {
                extract_var_names(ctx, child);
                continue;
            }

            // Unwrap wrapper nodes
            const char *ck = ts_node_type(child);
            if (strcmp(ck, "expression_statement") == 0 || strcmp(ck, "statement") == 0) {
                // Check inner named children for variable types
                uint32_t nc = ts_node_named_child_count(child);
                for (uint32_t j = 0; j < nc; j++) {
                    TSNode inner = ts_node_named_child(child, j);
                    if (cbm_kind_in_set(inner, spec->variable_node_types)) {
                        extract_var_names(ctx, inner);
                    }
                }
            }
        } while (ts_tree_cursor_goto_next_sibling(&cursor));
    }
    ts_tree_cursor_delete(&cursor);
}

// Extract typed struct/class fields for cross-file LSP resolution (C/C++/C#/Rust)
// Creates "Field" label definitions with return_type set to the field's type text.
// These are later collected by DefsToLSPDefs to build FieldDefs pipe-separated strings.
// Check if a field_declaration has a function-pointer declarator chain.
static bool is_func_ptr_field(TSNode field) {
    TSNode decl = ts_node_child_by_field_name(field, TS_FIELD("declarator"));
    for (int depth = 0; depth < C_RETURN_WALK_DEPTH && !ts_node_is_null(decl); depth++) {
        if (strcmp(ts_node_type(decl), "function_declarator") == 0) {
            return true;
        }
        TSNode inner = ts_node_child_by_field_name(decl, TS_FIELD("declarator"));
        if (ts_node_is_null(inner)) {
            uint32_t nc = ts_node_named_child_count(decl);
            for (uint32_t k = 0; k < nc; k++) {
                inner = ts_node_named_child(decl, k);
                if (!ts_node_is_null(inner)) {
                    break;
                }
            }
        }
        decl = inner;
    }
    return false;
}

/* ── C-family member declarations ───────────────────────────────────
 * `type declarator, declarator;` in a struct/union/class body. Each declarator
 * is one member: its name is the identifier at the bottom of the declarator,
 * its type everything around that identifier. */

/* The name of one member declarator, or a null node when the declarator is not
 * a data member. A member FUNCTION declaration has the same field_declaration
 * + function_declarator shape as a pointer-to-function member; the two differ
 * in what the function_declarator wraps: `(*open)` is a parenthesized pointer
 * declarator, `resize` (or `(resize)`) a name. */
static TSNode c_member_declarator_name(TSNode decl) {
    TSNode null_node = {0};
    bool need_pointer = false;
    for (int depth = 0; depth < C_FIELD_DECL_WALK_DEPTH && !ts_node_is_null(decl); depth++) {
        const char *kind = ts_node_type(decl);
        if (strcmp(kind, "field_identifier") == 0 || strcmp(kind, "identifier") == 0) {
            return need_pointer ? null_node : decl;
        }
        TSNode inner = ts_node_child_by_field_name(decl, TS_FIELD("declarator"));
        bool first_child = false;
        if (strcmp(kind, "function_declarator") == 0) {
            if (ts_node_is_null(inner) ||
                strcmp(ts_node_type(inner), "parenthesized_declarator") != 0) {
                return null_node; /* a member function declaration */
            }
            need_pointer = true;
        } else if (strstr(kind, "pointer_declarator") != NULL ||
                   strcmp(kind, "reference_declarator") == 0) {
            need_pointer = false;
        } else if (strcmp(kind, "attributed_declarator") == 0) {
            first_child = true; /* the declarator, then its attributes */
        } else if (strcmp(kind, "array_declarator") != 0 &&
                   strcmp(kind, "parenthesized_declarator") != 0) {
            return null_node; /* operator, destructor, qualified name, ... */
        }
        if (ts_node_is_null(inner)) {
            /* No `declarator` field: a parenthesized declarator holds it last
             * (after an optional calling-convention modifier), a reference
             * declarator as its only named child. */
            uint32_t named = ts_node_named_child_count(decl);
            for (uint32_t k = 0; k < named; k++) {
                TSNode cand = ts_node_named_child(decl, first_child ? k : named - SKIP_ONE - k);
                if (strcmp(ts_node_type(cand), "comment") != 0) {
                    inner = cand;
                    break;
                }
            }
        }
        decl = inner;
    }
    return null_node;
}

/* Type of one member declarator: the canonical prefix a return type gets from
 * c_rt_render (cv-qualifiers, base type, pointer/reference markers), then the
 * declarator that is left with the member name cut out, which is how C spells
 * an abstract declarator: `int [8]`, `char *[4]`, `void (*)(int fd)`.
 * Whitespace runs in that remainder collapse to one space; a `|` in it (the
 * separator of the field list the cross-file registry is fed) drops it. */
static char *c_member_type_text(CBMExtractCtx *ctx, TSNode field, TSNode type_node, TSNode decl,
                                TSNode name_node) {
    CBMArena *a = ctx->arena;
    const char *src = ctx->source;
    TSNode rest = decl;
    c_rt_out_t out = {NULL, 0};
    (void)c_rt_render(&out, field, type_node, decl, src, &rest);
    uint32_t rest_start = ts_node_is_null(rest) ? 0 : ts_node_start_byte(rest);
    uint32_t rest_end = ts_node_is_null(rest) ? 0 : ts_node_end_byte(rest);
    uint32_t cut_start = ts_node_start_byte(name_node);
    uint32_t cut_end = ts_node_end_byte(name_node);
    /* prefix + one separating space + remainder + NUL */
    char *buf = (char *)cbm_arena_alloc(a, out.len + (size_t)(rest_end - rest_start) + PAIR_LEN);
    if (!buf) {
        return cbm_node_text(a, type_node, src);
    }
    out.buf = buf;
    out.len = 0;
    (void)c_rt_render(&out, field, type_node, decl, src, NULL);
    size_t prefix_len = out.len;
    size_t n = prefix_len;
    bool pending_space = n > 0 && buf[n - SKIP_ONE] != '*' && buf[n - SKIP_ONE] != '&';
    bool wrote_rest = false;
    for (uint32_t i = rest_start; i < rest_end; i++) {
        if (i >= cut_start && i < cut_end) {
            continue;
        }
        char c = src[i];
        if (c == '|') {
            n = prefix_len;
            break;
        }
        if (c == ' ' || c == '\n' || c == '\r' || c == '\t') {
            pending_space = pending_space || wrote_rest;
            continue;
        }
        if (pending_space) {
            buf[n++] = ' ';
            pending_space = false;
        }
        buf[n++] = c;
        wrote_rest = true;
    }
    buf[n] = '\0';
    return buf;
}

/* True when `field` is a C-family member declaration: a type and at least one
 * declarator. An anonymous struct/union member has no declarator and is left
 * to the caller. */
static bool is_c_member_declaration(CBMExtractCtx *ctx, TSNode field) {
    if (!is_c_declarator_lang(ctx->language) ||
        strcmp(ts_node_type(field), "field_declaration") != 0) {
        return false;
    }
    return !ts_node_is_null(ts_node_child_by_field_name(field, TS_FIELD("type"))) &&
           !ts_node_is_null(ts_node_child_by_field_name(field, TS_FIELD("declarator")));
}

/* A member whose type is a macro invocation (`ql_head(tcache_slow_t)
 * tcache_ql;`). The C grammar reads the type as a macro_type_specifier; the
 * C++ grammar, which every header gets, reads `(tcache_slow_t)` as a
 * parenthesized declarator and leaves the member's real name in an ERROR node
 * behind it. Returns that name, or a null node for any other shape. */
static TSNode c_macro_typed_member_name(TSNode decl) {
    TSNode null_node = {0};
    if (strcmp(ts_node_type(decl), "parenthesized_declarator") != 0) {
        return null_node;
    }
    TSNode err = ts_node_next_sibling(decl);
    if (ts_node_is_null(err) || strcmp(ts_node_type(err), "ERROR") != 0 ||
        ts_node_named_child_count(err) != SKIP_ONE) {
        return null_node;
    }
    TSNode name = ts_node_named_child(err, 0);
    const char *kind = ts_node_type(name);
    if (strcmp(kind, "identifier") != 0 && strcmp(kind, "field_identifier") != 0) {
        return null_node;
    }
    return name;
}

/* One Field per data-member declarator of a C-family member declaration. */
static void extract_c_member_fields(CBMExtractCtx *ctx, TSNode field, const char *class_qn,
                                    const CBMLangSpec *spec) {
    CBMArena *a = ctx->arena;
    TSNode type_node = ts_node_child_by_field_name(field, TS_FIELD("type"));
    uint32_t nc = ts_node_child_count(field);
    for (uint32_t i = 0; i < nc; i++) {
        const char *field_name = ts_node_field_name_for_child(field, i);
        if (!field_name || strcmp(field_name, "declarator") != 0) {
            continue;
        }
        TSNode decl = ts_node_child(field, i);
        char *name = NULL;
        char *type_text = NULL;
        TSNode macro_name = c_macro_typed_member_name(decl);
        if (!ts_node_is_null(macro_name)) {
            /* The type is the macro invocation: the `type` node through the
             * misread declarator. */
            uint32_t start = ts_node_start_byte(type_node);
            uint32_t end = ts_node_end_byte(decl);
            name = cbm_node_text(a, macro_name, ctx->source);
            type_text = end > start ? cbm_arena_strndup(a, ctx->source + start, end - start) : NULL;
        } else {
            TSNode name_node = c_member_declarator_name(decl);
            if (ts_node_is_null(name_node)) {
                continue;
            }
            name = cbm_node_text(a, name_node, ctx->source);
            type_text = c_member_type_text(ctx, field, type_node, decl, name_node);
        }
        if (!name || !name[0] || !type_text || !type_text[0]) {
            continue;
        }
        CBMDefinition def;
        memset(&def, 0, sizeof(def));
        def.name = name;
        def.qualified_name = cbm_arena_sprintf(a, "%s.%s", class_qn, name);
        def.label = "Field";
        def.file_path = ctx->rel_path;
        def.parent_class = class_qn;
        def.return_type = type_text;
        def.start_line = ts_node_start_point(field).row + TS_LINE_OFFSET;
        def.end_line = ts_node_end_point(field).row + TS_LINE_OFFSET;
        def.is_exported = cbm_is_exported(name, ctx->language);
        def.decorators = extract_decorators(a, field, ctx->source, ctx->language, spec);
        cbm_defs_push(&ctx->result->defs, a, def);
    }
}

// Resolve the name node for a field declaration, unwrapping C pointer/array declarators.
static TSNode resolve_field_name_node(TSNode child) {
    TSNode name_node = ts_node_child_by_field_name(child, TS_FIELD("declarator"));
    if (ts_node_is_null(name_node)) {
        name_node = ts_node_child_by_field_name(child, TS_FIELD("name"));
    }
    if (ts_node_is_null(name_node)) {
        TSNode null_node = {0};
        return null_node;
    }
    const char *nk = ts_node_type(name_node);
    /* The declarator holds the initializer too; its name is the declarator's own
     * name field */
    if (strcmp(nk, "variable_declarator") == 0) {
        TSNode inner = ts_node_child_by_field_name(name_node, TS_FIELD("name"));
        if (!ts_node_is_null(inner)) {
            return inner;
        }
    }
    if (strcmp(nk, "pointer_declarator") == 0 || strcmp(nk, "array_declarator") == 0) {
        TSNode inner = ts_node_child_by_field_name(name_node, TS_FIELD("declarator"));
        if (!ts_node_is_null(inner)) {
            return inner;
        }
        TSNode null_node = {0};
        return null_node;
    }
    return name_node;
}

static void extract_class_fields(CBMExtractCtx *ctx, TSNode class_node, const char *class_qn,
                                 const CBMLangSpec *spec) {
    if (!spec->field_node_types || !spec->field_node_types[0]) {
        return;
    }

    TSNode body = find_class_body(class_node);
    if (ts_node_is_null(body)) {
        return;
    }

    CBMArena *a = ctx->arena;
    member_iter_t it;
    member_iter_init(&it, body, ctx->language, true);
    TSNode child;
    while (member_iter_next(&it, &child)) {
        if (!cbm_kind_in_set(child, spec->field_node_types)) {
            continue;
        }

        if (is_c_member_declaration(ctx, child)) {
            extract_c_member_fields(ctx, child, class_qn, spec);
            continue;
        }

        if (is_func_ptr_field(child)) {
            continue;
        }

        /* Locate the field's "type" + name node. Two shapes:
         *   - direct (Rust/C/C++):
         *       field_declaration .type=identifier .declarator=variable_declarator(.name)
         *   - nested (C#):
         *       field_declaration > variable_declaration(.type=identifier,
         *                                               variable_declarator(.name))
         * For the nested case, the child has no "type" field directly. Detect by
         * walking named children for a variable_declaration. */
        TSNode type_node = ts_node_child_by_field_name(child, TS_FIELD("type"));
        TSNode empty_node = {0};
        TSNode name_node = ts_node_is_null(type_node) ? empty_node : resolve_field_name_node(child);

        if (ts_node_is_null(type_node)) {
            uint32_t cnc = ts_node_named_child_count(child);
            for (uint32_t k = 0; k < cnc; k++) {
                TSNode inner = ts_node_named_child(child, k);
                if (strcmp(ts_node_type(inner), "variable_declaration") != 0) {
                    continue;
                }
                type_node = ts_node_child_by_field_name(inner, TS_FIELD("type"));
                /* Find first variable_declarator child for the name. */
                uint32_t nc = ts_node_named_child_count(inner);
                for (uint32_t j = 0; j < nc; j++) {
                    TSNode vd = ts_node_named_child(inner, j);
                    if (strcmp(ts_node_type(vd), "variable_declarator") == 0) {
                        TSNode nm = ts_node_child_by_field_name(vd, TS_FIELD("name"));
                        if (!ts_node_is_null(nm)) {
                            name_node = nm;
                            break;
                        }
                    }
                }
                break;
            }
        }

        if (ts_node_is_null(type_node)) {
            continue;
        }
        char *type_text = cbm_node_text(a, type_node, ctx->source);
        if (!type_text || !type_text[0]) {
            continue;
        }

        if (ts_node_is_null(name_node)) {
            continue;
        }

        char *name = cbm_node_text(a, name_node, ctx->source);
        if (!name || !name[0]) {
            continue;
        }

        const char *field_qn = cbm_arena_sprintf(a, "%s.%s", class_qn, name);

        CBMDefinition def;
        memset(&def, 0, sizeof(def));
        def.name = name;
        def.qualified_name = field_qn;
        def.label = "Field";
        def.file_path = ctx->rel_path;
        def.parent_class = class_qn;
        def.return_type = type_text;
        def.start_line = ts_node_start_point(child).row + TS_LINE_OFFSET;
        def.end_line = ts_node_end_point(child).row + TS_LINE_OFFSET;
        def.is_exported = def_is_exported(ctx, child, name);
        /* Field attributes — same extraction the class and method paths run. */
        def.decorators = extract_decorators(a, child, ctx->source, ctx->language, spec);
        def.docstring = extract_member_docstring(ctx, child);

        cbm_defs_push(&ctx->result->defs, a, def);
    }
    member_iter_done(&it);
}

static int cmp_cstr_ptr(const void *pa, const void *pb) {
    return strcmp(*(const char *const *)pa, *(const char *const *)pb);
}

// A field and a method of one class body may share a name, and the graph keeps one node per
// qualified name, so one of them was lost. The field then takes the qualified name
// `<Owner>.<name>#field` (the `base#suffix` fence of `#macro`; the registry still files it under
// its plain name). Only a collision in the same body renames, so every other field keeps its name.
// The body's methods are the defs [methods_from, fields_from), its fields [fields_from, count); a
// sorted copy of the method names keeps a large class linear-logarithmic.
static void fence_fields_named_like_methods(CBMExtractCtx *ctx, int methods_from, int fields_from) {
    CBMDefinition *defs = ctx->result->defs.items;
    int fields_to = ctx->result->defs.count;
    if (fields_from >= fields_to || methods_from >= fields_from) {
        return;
    }
    const char **qns = (const char **)cbm_arena_alloc(
        ctx->arena, (size_t)(fields_from - methods_from) * sizeof(const char *));
    if (!qns) {
        return;
    }
    size_t n = 0;
    for (int i = methods_from; i < fields_from; i++) {
        if (defs[i].qualified_name && strcmp(defs[i].label, "Method") == 0) {
            qns[n++] = defs[i].qualified_name;
        }
    }
    if (n == 0) {
        return;
    }
    qsort(qns, n, sizeof(qns[0]), cmp_cstr_ptr);
    for (int i = fields_from; i < fields_to; i++) {
        const char *qn = defs[i].qualified_name;
        if (qn && strcmp(defs[i].label, "Field") == 0 &&
            bsearch(&qn, qns, n, sizeof(qns[0]), cmp_cstr_ptr)) {
            char *fenced = cbm_arena_sprintf(ctx->arena, "%s#field", qn);
            if (fenced) {
                defs[i].qualified_name = fenced;
            }
        }
    }
}

// Extract class-level variables (field declarations inside class bodies).
// A declaration that extract_class_fields already made a Field (the defs from
// `fields_from` on) is not minted again: C# lists the same kind as field and
// variable, and the second copy was a Variable with the module's qualified name.
static void extract_class_variables(CBMExtractCtx *ctx, TSNode class_node, const char *class_qn,
                                    const CBMLangSpec *spec, int fields_from) {
    if (!spec->variable_node_types || !spec->variable_node_types[0]) {
        return;
    }

    TSNode body = find_class_body(class_node);
    if (ts_node_is_null(body)) {
        return;
    }

    /* the Fields of this body, in body order: walked alongside the children */
    int fields_to = ctx->result->defs.count;
    int fi = fields_from;

    /* Record the declaring class on every variable minted from this body (see
     * push_var_def_doc); saved/restored so module-level minting stays bare. */
    const char *saved_parent = ctx->var_parent_class;
    ctx->var_parent_class = class_qn;
    member_iter_t it;
    member_iter_init(&it, body, ctx->language, true);
    TSNode child;
    while (member_iter_next(&it, &child)) {
        if (!cbm_kind_in_set(child, spec->variable_node_types)) {
            continue;
        }
        int line = (int)ts_node_start_point(child).row + TS_LINE_OFFSET;
        while (fi < fields_to && (strcmp(ctx->result->defs.items[fi].label, "Field") != 0 ||
                                  (int)ctx->result->defs.items[fi].start_line < line)) {
            fi++;
        }
        if (fi < fields_to && (int)ctx->result->defs.items[fi].start_line == line &&
            spec->field_node_types && cbm_kind_in_set(child, spec->field_node_types)) {
            continue; /* already a Field of this class */
        }
        extract_var_names(ctx, child);
    }
    member_iter_done(&it);
    ctx->var_parent_class = saved_parent;
}

// --- Module node + main walk ---

// Iterative walk_defs — explicit stack with enclosing class context per frame.
typedef struct {
    TSNode node;
    const char *enclosing_class_qn; // saved context for class nesting
} walk_defs_frame_t;

/* #668: walk_defs previously used a fixed `walk_defs_frame_t stack[4096]` — a
 * single ~160 KB C-stack frame. That overflowed small thread stacks (the
 * pre-2026-03 Windows 1 MB main thread) on the definitions pass, and its
 * `top < 4096` push guards SILENTLY DROPPED every top-level definition past
 * 4096. It became a growable stack bounded by an 8M-frame ceiling
 * (env CBM_WALK_DEFS_MAX) that still stopped pushing once reached — and since
 * children are pushed last-to-first, a file wider than the ceiling lost its
 * FIRST definitions. No work cap may decide graph content, so there is no
 * ceiling: the stack doubles on demand, and only an allocation failure stops
 * the walk. That failure is loud — logged at error level and reported as a
 * per-file extract error (result->has_error) — never a silent partial file. */
typedef struct {
    walk_defs_frame_t *data;
    int top;
    int cap;
    const char *path; // for the error log on allocation failure (may be NULL)
    bool failed;      // growth failed: pending frames dropped, walk drains
    /* The per-file traversal scratch (ctx->scratch) when there is one: frames
     * then come from memory the thread reuses file after file, where a malloc
     * of 256 frames per file was 28 k allocations and 255 MB never written on
     * the Go corpus (waste sanitizer, 2026-09-17). Growth copies into a
     * doubled buffer and abandons the old one to the arena, like TSNodeStack.
     * NULL: the memory core (class EXTRACT), released by the walk. */
    CBMArena *arena;
} wd_stack_t;

enum { WD_STACK_INITIAL = 256 };

/* Double `s` (or give it its first WD_STACK_INITIAL frames). Returns false,
 * after logging, when the doubled size is not representable or cannot be
 * allocated; the old buffer is left intact so the walk can still release it. */
static bool wd_grow(wd_stack_t *s) {
    walk_defs_frame_t *nd = NULL;
    int ncap = WD_STACK_INITIAL;
    bool fits = true;
    if (s->cap > 0) {
        fits = s->cap <= INT_MAX / 2;
        ncap = fits ? s->cap * 2 : s->cap;
    }
    fits = fits && (size_t)ncap <= SIZE_MAX / sizeof(walk_defs_frame_t);
    if (fits) {
        size_t bytes = (size_t)ncap * sizeof(walk_defs_frame_t);
        if (s->arena) {
            nd = (walk_defs_frame_t *)cbm_arena_alloc(s->arena, bytes);
            if (nd && s->top > 0) {
                memcpy(nd, s->data, (size_t)s->top * sizeof(walk_defs_frame_t));
            }
        } else {
            nd = (walk_defs_frame_t *)cbm_realloc(CBM_MEM_CLASS_EXTRACT, s->data, bytes);
        }
    }
    if (!nd) {
        char pending[24];
        snprintf(pending, sizeof(pending), "%d", s->top);
        cbm_log_error("extract.walk_stack_alloc_failed", "walker", "walk_defs", "pending", pending,
                      "path", s->path ? s->path : "");
        return false;
    }
    s->data = nd;
    s->cap = ncap;
    return true;
}

static void wd_push(wd_stack_t *s, TSNode node, const char *enclosing_qn) {
    if (s->failed) {
        return;
    }
    if (s->top >= s->cap && !wd_grow(s)) {
        /* Drop every pending frame so the walk_defs loop drains and exits;
         * walk_defs then marks the file's result as an extract error. */
        s->failed = true;
        s->top = 0;
        return;
    }
    s->data[s->top++] = (walk_defs_frame_t){node, enclosing_qn};
}

/* Push all children of `node` in REVERSE order (so they pop in source order)
 * using a LINEAR traversal. Index-based ts_node_child(i) is O(i) per call in
 * tree-sitter, so a reverse index loop is O(n^2) per node — a file whose
 * root has ~580k flat siblings needed ~1.7e11 child-iterator steps and hung
 * extraction for hours. Collect the children
 * FORWARD with a TSTreeCursor (O(1) amortized per step) into a scratch
 * buffer, then push in reverse. Small nodes keep the direct index loop —
 * no cursor/buffer overhead on the overwhelmingly common case. */
enum { WD_CURSOR_MIN_CHILDREN = 64 };

/* Collect all `cc` children of `node` linearly via a TSTreeCursor into a
 * malloc'd array (caller frees). Returns NULL for small nodes and on OOM —
 * the caller then uses indexed ts_node_child access, which is fine (and
 * cheaper) at small child counts and merely quadratic-but-correct on OOM. */
static TSNode *wd_collect_children(TSNode node, uint32_t cc) {
    if (cc < WD_CURSOR_MIN_CHILDREN) {
        return NULL;
    }
    TSNode *buf = (TSNode *)malloc((size_t)cc * sizeof(TSNode));
    if (!buf) {
        return NULL;
    }
    TSTreeCursor cur = ts_tree_cursor_new(node);
    uint32_t got = 0;
    if (ts_tree_cursor_goto_first_child(&cur)) {
        do {
            buf[got++] = ts_tree_cursor_current_node(&cur);
        } while (got < cc && ts_tree_cursor_goto_next_sibling(&cur));
    }
    ts_tree_cursor_delete(&cur);
    if (got != cc) {
        /* Defensive: cursor and child_count disagree — fall back to indexed. */
        free(buf);
        return NULL;
    }
    return buf;
}

static void wd_free_children(TSNode *kids) {
    free(kids);
}

static void wd_push_children_reverse(wd_stack_t *s, TSNode node, const char *enclosing_qn) {
    uint32_t cc = ts_node_child_count(node);
    if (cc == 0) {
        return;
    }
    TSNode *kids = wd_collect_children(node, cc);
    for (int i = (int)cc - SKIP_CHAR; i >= 0; i--) {
        wd_push(s, kids ? kids[i] : ts_node_child(node, (uint32_t)i), enclosing_qn);
    }
    wd_free_children(kids);
}

/* 1-based line of the `}` that closes the `{` at `open`, or 0 when it does not
 * close before `limit`. Counts only the first branch of every #if group (the
 * first-branch projection rule of the C rescue in cbm.c): `#ifdef X struct {
 * #else union { #endif` opens one brace, not two. Comments, string and char
 * literals are skipped; dropped branches are ignored wholesale. */
enum { C_BRACE_PP_DEPTH = 64 };

static bool c_brace_directive_is(const char *p, const char *e, const char *w) {
    size_t n = strlen(w);
    return (size_t)(e - p) >= n && strncmp(p, w, n) == 0 &&
           ((size_t)(e - p) == n || !isalpha((unsigned char)p[n]));
}

static uint32_t c_matching_brace_line(const char *src, uint32_t open, uint32_t limit,
                                      uint32_t open_row) {
    uint8_t branch[C_BRACE_PP_DEPTH];
    uint8_t keep[C_BRACE_PP_DEPTH];
    int pp = 0;
    int depth = 0;
    uint32_t row = open_row;
    bool line_start = false;
    for (uint32_t i = open; i < limit; i++) {
        char c = src[i];
        if (c == '\n') {
            row++;
            line_start = true;
            continue;
        }
        if (line_start && (c == ' ' || c == '\t')) {
            continue;
        }
        if (line_start && c == '#') {
            const char *p = src + i + 1;
            const char *e = src + limit;
            while (p < e && (*p == ' ' || *p == '\t')) {
                p++;
            }
            if (c_brace_directive_is(p, e, "if") || c_brace_directive_is(p, e, "ifdef") ||
                c_brace_directive_is(p, e, "ifndef")) {
                if (pp >= C_BRACE_PP_DEPTH) {
                    return 0;
                }
                const char *q = p + 2;
                while (q < e && isalpha((unsigned char)*q)) {
                    q++;
                }
                while (q < e && (*q == ' ' || *q == '\t')) {
                    q++;
                }
                bool zero = c_brace_directive_is(p, e, "if") && q < e && *q == '0' &&
                            (q + 1 >= e || !isalnum((unsigned char)q[1]));
                branch[pp] = 0;
                keep[pp] = zero ? 1 : 0;
                pp++;
            } else if (c_brace_directive_is(p, e, "elif") || c_brace_directive_is(p, e, "else") ||
                       c_brace_directive_is(p, e, "elifdef") ||
                       c_brace_directive_is(p, e, "elifndef")) {
                if (pp > 0) {
                    branch[pp - 1] = branch[pp - 1] < UINT8_MAX ? branch[pp - 1] + 1 : UINT8_MAX;
                } else {
                    /* the next branch of a group opened before the brace: drop
                     * everything up to that group's #endif */
                    branch[0] = 1;
                    keep[0] = 0;
                    pp = 1;
                }
            } else if (c_brace_directive_is(p, e, "endif") && pp > 0) {
                pp--;
            }
            /* skip the directive's logical line, backslash continuations included */
            for (;;) {
                while (i + 1 < limit && src[i + 1] != '\n') {
                    i++;
                }
                if (i + 1 < limit && src[i] == '\\') {
                    i++; /* onto the continued line's newline */
                    row++;
                    continue;
                }
                break;
            }
            continue;
        }
        line_start = false;
        bool active = true;
        for (int k = 0; k < pp && active; k++) {
            active = branch[k] == keep[k];
        }
        if (!active) {
            continue;
        }
        if (c == '/' && i + 1 < limit && src[i + 1] == '*') {
            for (i += 2; i + 1 < limit && !(src[i] == '*' && src[i + 1] == '/'); i++) {
                row += src[i] == '\n';
            }
            i++;
            continue;
        }
        if (c == '/' && i + 1 < limit && src[i + 1] == '/') {
            while (i + 1 < limit && src[i + 1] != '\n') {
                i++;
            }
            continue;
        }
        if (c == '"' || c == '\'') {
            for (i++; i < limit && src[i] != c && src[i] != '\n'; i++) {
                if (src[i] == '\\' && i + 1 < limit) {
                    i++;
                    row += src[i] == '\n';
                }
            }
            if (i < limit && src[i] == '\n') {
                i--; /* unterminated literal: let the loop count the newline */
            }
            continue;
        }
        if (c == '{') {
            depth++;
        } else if (c == '}' && --depth == 0) {
            return row + TS_LINE_OFFSET;
        }
    }
    return 0;
}

/* tree-sitter can give up on a whole region and leave a definition head as loose
 * ERROR tokens: `struct task_struct {` in the kernel's include-guarded sched.h is
 * never recovered as a struct_specifier, so the type had no definition node (its
 * only nodes were references, now dropped by is_c_tag_reference). The tokens
 * `struct|union|class|enum NAME {` can only start a definition of NAME; recover it
 * with its span up to the matching brace (members stay with the ERROR region). */
static void recover_c_error_tag_heads(CBMExtractCtx *ctx, TSNode error_node) {
    CBMArena *a = ctx->arena;
    /* One linear cursor pass with a three-token window: a file-level ERROR can
     * hold every top-level token of the file as a flat sibling, where indexed
     * child access is quadratic (see wd_collect_children). */
    TSTreeCursor cursor = ts_tree_cursor_new(error_node);
    TSNode win[3];
    memset(win, 0, sizeof(win));
    uint32_t seen = 0;
    /* Once one head never closes, later heads in this region will not either:
     * do not rescan to the region end for each of them. */
    bool unclosed = false;
    bool more = ts_tree_cursor_goto_first_child(&cursor);
    for (; more; more = ts_tree_cursor_goto_next_sibling(&cursor)) {
        win[0] = win[1];
        win[1] = win[2];
        win[2] = ts_tree_cursor_current_node(&cursor);
        if (++seen < 3) {
            continue;
        }
        TSNode kw = win[0];
        TSNode name_node = win[1];
        TSNode brace = win[2];
        if (ts_node_is_named(kw)) {
            continue;
        }
        const char *k = ts_node_type(kw);
        bool is_enum = strcmp(k, "enum") == 0;
        if (!is_enum && strcmp(k, "struct") != 0 && strcmp(k, "union") != 0 &&
            strcmp(k, "class") != 0) {
            continue;
        }
        if (strcmp(ts_node_type(name_node), "type_identifier") != 0 || ts_node_is_named(brace) ||
            strcmp(ts_node_type(brace), "{") != 0) {
            continue;
        }
        char *name = cbm_node_text(a, name_node, ctx->source);
        if (!name || !name[0]) {
            continue;
        }
        uint32_t end_line = unclosed ? 0
                                     : c_matching_brace_line(ctx->source, ts_node_start_byte(brace),
                                                             ts_node_end_byte(error_node),
                                                             ts_node_start_point(brace).row);
        unclosed = end_line == 0;
        CBMDefinition def;
        memset(&def, 0, sizeof(def));
        def.name = name;
        def.qualified_name =
            ctx->enclosing_class_qn
                ? cbm_arena_sprintf(a, "%s.%s", ctx->enclosing_class_qn, name)
                : cbm_fqn_compute_source_lang(a, ctx->project, ctx->rel_path, name, ctx->language);
        def.label = is_enum ? "Enum" : "Class";
        def.file_path = ctx->rel_path;
        def.start_line = ts_node_start_point(kw).row + TS_LINE_OFFSET;
        def.end_line = end_line ? end_line : ts_node_end_point(error_node).row + TS_LINE_OFFSET;
        def.lines = (int)(def.end_line - def.start_line + TS_LINE_OFFSET);
        def.is_exported = cbm_is_exported(name, ctx->language);
        /* The doc comment sits before the ERROR node when the head opens it. */
        def.docstring = extract_docstring(ctx, seen == 3 ? error_node : kw);
        cbm_defs_push(&ctx->result->defs, a, def);
    }
    ts_tree_cursor_delete(&cursor);
}

// Push nested class nodes from a class body container onto the defs stack.
// Iteratively walks into wrapper nodes (field_declaration, template_declaration).
static void push_nested_class_nodes(TSNode body, const CBMLangSpec *spec, wd_stack_t *s,
                                    const char *enclosing_qn, const CBMExtractCtx *ctx) {
    TSNodeStack nc_stack;
    ts_nstack_init(&nc_stack, ctx, NESTED_CLASS_STACK_CAP);
    ts_nstack_push(&nc_stack, body);

    while (nc_stack.count > 0) {
        TSNode cur = ts_nstack_pop(&nc_stack);
        uint32_t nc = ts_node_child_count(cur);
        /* Linear child access for wide class bodies (see wd_collect_children). */
        TSNode *kids = wd_collect_children(cur, nc);
        for (int i = (int)nc - SKIP_CHAR; i >= 0; i--) {
            TSNode child = kids ? kids[i] : ts_node_child(cur, (uint32_t)i);
            if (cbm_kind_in_set(child, spec->class_node_types)) {
                wd_push(s, child, enclosing_qn);
            } else {
                const char *ck = ts_node_type(child);
                /* A nested class inside #if/#else is still nested here. */
                if (strcmp(ck, "field_declaration") == 0 ||
                    strcmp(ck, "template_declaration") == 0 || strcmp(ck, "declaration") == 0 ||
                    cbm_kind_in_set(child, cbm_conditional_block_types(spec->language))) {
                    ts_nstack_push(&nc_stack, child);
                }
            }
        }
        free(kids);
    }
}

// Check if a C++ template_declaration wraps a class/struct/union (not a function).
static bool is_template_class_node(TSNode node, CBMLanguage lang) {
    if (lang != CBM_LANG_CPP || strcmp(ts_node_type(node), "template_declaration") != 0) {
        return false;
    }
    uint32_t nc = ts_node_named_child_count(node);
    for (uint32_t i = 0; i < nc; i++) {
        const char *ck = ts_node_type(ts_node_named_child(node, i));
        if (strcmp(ck, "class_specifier") == 0 || strcmp(ck, "struct_specifier") == 0 ||
            strcmp(ck, "union_specifier") == 0) {
            return true;
        }
    }
    return false;
}

// Compute the enclosing class/namespace QN for a scoped node.
static const char *compute_class_qn(CBMExtractCtx *ctx, TSNode node, const char *saved_enclosing) {
    TSNode name_node = ts_node_child_by_field_name(node, TS_FIELD("name"));
    if (!ts_node_is_null(name_node)) {
        char *cname = cbm_node_text(ctx->arena, name_node, ctx->source);
        /* C#: the enclosing scope of a generic type's members and nested
         * types is X`1, the QN emit_class_def gives the type (#3357). */
        int arity = ctx->language == CBM_LANG_CSHARP ? cbm_csharp_type_arity(node) : 0;
        if (cname && cname[0] && arity > 0) {
            cname = cbm_arena_sprintf(ctx->arena, "%s`%d", cname, arity);
        }
        if (cname && cname[0]) {
            if (saved_enclosing) {
                return cbm_arena_sprintf(ctx->arena, "%s.%s", saved_enclosing, cname);
            }
            return cbm_fqn_compute_source_lang(ctx->arena, ctx->project, ctx->rel_path, cname,
                                               ctx->language);
        }
    }
    return saved_enclosing;
}

// Push nested class children from a class body container onto the walk stack.
static void push_class_body_children(TSNode node, const CBMLangSpec *spec, wd_stack_t *s,
                                     const char *new_enclosing, const CBMExtractCtx *ctx) {
    /* The same body selection as method extraction: a body it does not recognize
     * would be walked again below, and its methods extracted a second time as
     * free functions. */
    TSNode body = find_class_body(node);
    if (!ts_node_is_null(body)) {
        push_nested_class_nodes(body, spec, s, new_enclosing, ctx);
        return;
    }

    // No body found — push all children directly
    wd_push_children_reverse(s, node, new_enclosing);
}

// C/C++ preprocessor macros become Macro nodes (#375), in the languages of
// cbm_is_c_preprocessor_lang:
//   #define SIMPLE 1          -> preproc_def
//   #define FN(x) (2 * (x))   -> preproc_function_def
// The name is the `name` field; a function-like macro's parameter list is kept
// as the signature. The macro body (a preproc_arg) is not descended into.
// The QN is `<module>.<NAME>#macro` (CBM_MACRO_QN_SUFFIX): macros have a
// namespace of their own, so a rename macro (`#define XXH32 XXH_NAME2(...)`) or
// an #else stand-in (`#define match(c, m) TRUE`) never competes with the
// function, type or enumerator of the same name for one node.
static void extract_c_macro_def(CBMExtractCtx *ctx, TSNode node) {
    CBMArena *a = ctx->arena;
    TSNode name_node = ts_node_child_by_field_name(node, TS_FIELD("name"));
    if (ts_node_is_null(name_node)) {
        return;
    }
    char *name = cbm_node_text(a, name_node, ctx->source);
    if (!name || !name[0]) {
        return;
    }

    const char *plain_qn = cbm_fqn_compute(a, ctx->project, ctx->rel_path, name);
    if (!plain_qn) {
        return;
    }

    CBMDefinition def;
    memset(&def, 0, sizeof(def));
    def.name = name;
    def.qualified_name = cbm_arena_sprintf(a, "%s" CBM_MACRO_QN_SUFFIX, plain_qn);
    def.label = "Macro";
    def.file_path = ctx->rel_path;
    def.start_line = ts_node_start_point(node).row + TS_LINE_OFFSET;
    def.end_line = ts_node_end_point(node).row + TS_LINE_OFFSET;
    def.lines = (int)(def.end_line - def.start_line + TS_LINE_OFFSET);
    def.is_exported = true; // macros have no translation-unit scoping — globally visible

    TSNode params = ts_node_child_by_field_name(node, TS_FIELD("parameters"));
    if (!ts_node_is_null(params)) {
        def.signature = cbm_node_text(a, params, ctx->source);
    }
    def.docstring = extract_member_docstring(ctx, node);

    cbm_defs_push(&ctx->result->defs, a, def);
}

static void walk_defs(CBMExtractCtx *ctx, TSNode root, const CBMLangSpec *spec) {
    wd_stack_t s = {0};
    s.path = ctx->rel_path;
    s.arena = ctx->scratch;
    wd_push(&s, root, ctx->enclosing_class_qn);

    while (s.top > 0) {
        walk_defs_frame_t frame = s.data[--s.top];
        TSNode node = frame.node;
        ctx->enclosing_class_qn = frame.enclosing_class_qn;
        const char *kind = ts_node_type(node);
        /* C/C++: a definition head left as loose ERROR tokens (additive —
         * descent below still visits the region's parsed subtrees). */
        if (is_c_declarator_lang(ctx->language) && strcmp(kind, "ERROR") == 0) {
            recover_c_error_tag_heads(ctx, node);
        }

        if (cbm_is_c_preprocessor_lang(ctx->language) &&
            (strcmp(kind, "preproc_def") == 0 || strcmp(kind, "preproc_function_def") == 0)) {
            // Gated to full/advanced index modes — macros dominate extraction on
            // macro-dense codebases (e.g. the Linux kernel). See #375.
            if (cbm_macro_extraction_enabled()) {
                extract_c_macro_def(ctx, node);
            }
            continue; // the macro body is a preproc_arg — nothing more to extract
        }
        if (cbm_kind_in_set(node, spec->function_node_types)) {
            if (!is_template_class_node(node, ctx->language)) {
                extract_func_def(ctx, node, spec);

                continue;
            }
        }

        if (ctx->language == CBM_LANG_RUST && strcmp(kind, "impl_item") == 0) {
            extract_rust_impl(ctx, node, spec);
            continue;
        }

        /* A namespace extends the enclosing scope (so members are QN-qualified by
         * it) without being a def itself. Push its children (its declaration_list
         * body and any nested namespaces) under the extended scope so each member
         * is walked normally — functions AND classes, unlike a class body which
         * routes methods through extract_class_methods. Do NOT emit a def or run
         * the class/func paths on the namespace node itself. Without the
         * namespace in the QN, namespace-aware resolution (C++ ADL) is starved. */
        if (cbm_is_namespace_scope_kind(ctx->language, kind)) {
            const char *new_enclosing = compute_class_qn(ctx, node, frame.enclosing_class_qn);
            wd_push_children_reverse(&s, node, new_enclosing);
            continue;
        }

        if (cbm_kind_in_set(node, spec->class_node_types)) {
            extract_class_def(ctx, node, spec);
            const char *new_enclosing = compute_class_qn(ctx, node, frame.enclosing_class_qn);
            push_class_body_children(node, spec, &s, new_enclosing, ctx);
            continue;
        }

        /* Default descent — THE hot loop: a file whose root has hundreds of
         * thousands of flat siblings lands here every visit, so linear child
         * collection is mandatory (see wd_push_children_reverse). */
        wd_push_children_reverse(&s, node, frame.enclosing_class_qn);
    }
    if (!s.arena) {
        cbm_free(CBM_MEM_CLASS_EXTRACT, s.data);
    }
    if (s.failed) {
        ctx->result->has_error = true;
        ctx->result->error_msg = "definitions walk: stack allocation failed";
    }
}

void cbm_extract_definitions_without_module(CBMExtractCtx *ctx) {
    const CBMLangSpec *spec = cbm_lang_spec(ctx->language);
    if (!spec) {
        return;
    }

    // Walk AST for function/class definitions
    if (is_c_declarator_lang(ctx->language)) {
        int first = ctx->result->defs.count;
        walk_defs(ctx, ctx->root, spec);
        drop_c_typedefs_shadowed_by_tags(ctx, first);
    } else {
        walk_defs(ctx, ctx->root, spec);
    }

    // Extract module-level variables
    extract_variables(ctx, ctx->root, spec);
}

void cbm_extract_definitions(CBMExtractCtx *ctx) {
    const CBMLangSpec *spec = cbm_lang_spec(ctx->language);
    if (!spec) {
        return;
    }

    CBMArena *a = ctx->arena;

    // Create module node (always first definition)
    CBMDefinition mod;
    memset(&mod, 0, sizeof(mod));
    mod.name = ctx->rel_path;
    mod.qualified_name = ctx->module_qn;
    mod.label = "Module";
    mod.file_path = ctx->rel_path;
    mod.start_line = FIRST_LINE;
    mod.end_line = ts_node_end_point(ctx->root).row + TS_LINE_OFFSET;
    mod.is_exported = true;
    mod.is_test = ctx->result->is_test_file;
    cbm_defs_push(&ctx->result->defs, a, mod);
    ctx->result->module_doc = extract_module_doc(ctx);

    cbm_extract_definitions_without_module(ctx);
}
