#include "helpers.h"
#include "foundation/arena.h" // CBMArena, cbm_arena_alloc/strdup/strndup/sprintf
#include "cbm.h"              // CBMExtractCtx, CBMLanguage, CBM_LANG_*
#include "lang_specs.h"
#include "tree_sitter/api.h" // TSNode, ts_node_*
#include "foundation/constants.h"
#include "foundation/compat.h"   // CBM_TLS
#include "foundation/log.h"      // cbm_log_error -- walker stack allocation failure
#include "foundation/mem_core.h" // cbm_alloc/cbm_realloc/cbm_free -- walker stacks
#include <stdlib.h>              // calloc/free for the symbol-set cache

#include <stdint.h> // uint32_t, SIZE_MAX
#include <limits.h> // INT_MAX
#include <string.h>
#include <ctype.h>
#include <stdio.h>

enum {
    INIT_FILE_LEN = 8,  /* strlen("__init__") */
    INDEX_FILE_LEN = 5, /* strlen("index") */
};

/* Prefix length helper for strncmp with string literals. */
#define SLEN(s) (sizeof(s) - SKIP_ONE)

// --- Substring search ---

// memmem: first occurrence of `needle` within `haystack`, or NULL.
static const void *mem_find(const void *haystack, size_t haystack_len, const void *needle,
                            size_t needle_len) {
    if (needle_len == 0) {
        return (const void *)haystack;
    }
    if (needle_len > haystack_len) {
        return NULL;
    }
    const char *h = (const char *)haystack;
    size_t last = haystack_len - needle_len;
    for (size_t i = 0; i <= last; i++) {
        if (memcmp(h + i, needle, needle_len) == 0) {
            return (const void *)(h + i);
        }
    }
    return NULL;
}

// --- Node text extraction ---

char *cbm_node_text(CBMArena *a, TSNode node, const char *source) {
    uint32_t start = ts_node_start_byte(node);
    uint32_t end = ts_node_end_byte(node);
    if (end <= start) {
        return cbm_arena_strdup(a, "");
    }
    return cbm_arena_strndup(a, source + start, end - start);
}

static const char *rust_keywords[] = {
    "as",        "async",        "await",    "break",         "const",  "continue",
    "crate",     "dyn",          "else",     "enum",          "extern", "false",
    "fn",        "for",          "if",       "impl",          "in",     "let",
    "loop",      "match",        "mod",      "move",          "mut",    "pub",
    "ref",       "return",       "self",     "Self",          "static", "struct",
    "super",     "trait",        "true",     "type",          "unsafe", "use",
    "where",     "while",        "abstract", "become",        "box",    "do",
    "final",     "macro",        "override", "priv",          "try",    "typeof",
    "unsized",   "virtual",      "yield",    "Some",          "None",   "Ok",
    "Err",       "Vec",          "String",   "Box",           "Rc",     "Arc",
    "Option",    "Result",       "println",  "eprintln",      "format", "write",
    "writeln",   "print",        "eprint",   "panic",         "assert", "assert_eq",
    "assert_ne", "debug_assert", "todo",     "unimplemented", "cfg",    "derive",
    "test",      "allow",        "deny",     "warn",          "forbid", "deprecated",
    NULL};

static const char *generic_keywords[] = {
    "true",     "false",     "null",      "nil",    "None",   "undefined", "void",    "if",
    "else",     "for",       "while",     "do",     "switch", "case",      "default", "break",
    "continue", "return",    "throw",     "try",    "catch",  "finally",   "class",   "struct",
    "enum",     "interface", "trait",     "impl",   "import", "export",    "package", "module",
    "use",      "require",   "include",   "new",    "delete", "this",      "self",    "super",
    "public",   "private",   "protected", "static", "const",  "var",       "let",     "function",
    "def",      "fn",        "func",      "fun",    "proc",   "sub",       "method",  "async",
    "await",    "yield",     NULL};

// True when `label` names a type-like container definition (see cbm.h). Single
// source of truth for the type-resolution / registry / IMPLEMENTS / LSP-type
// consumers — adding a label here updates them all.
bool cbm_label_is_type_like(const char *label) {
    if (!label) {
        return false;
    }
    return strcmp(label, "Class") == 0 || strcmp(label, "Struct") == 0 ||
           strcmp(label, "Interface") == 0 || strcmp(label, "Enum") == 0 ||
           strcmp(label, "Type") == 0 || strcmp(label, "Trait") == 0;
}

int cbm_csharp_type_arity(TSNode node) {
    TSNode tps = ts_node_child_by_field_name(node, TS_FIELD("type_parameters"));
    if (ts_node_is_null(tps)) {
        tps = cbm_find_child_by_kind(node, "type_parameter_list");
    }
    int arity = 0;
    uint32_t tpc = ts_node_is_null(tps) ? 0 : ts_node_named_child_count(tps);
    for (uint32_t t = 0; t < tpc; t++) {
        arity += strcmp(ts_node_type(ts_node_named_child(tps, t)), "type_parameter") == 0;
    }
    return arity;
}

size_t cbm_csharp_plain_base_len(const char *base) {
    const char *tick = base ? strrchr(base, '`') : NULL;
    if (!tick || tick == base) {
        return 0;
    }
    const char *digits = tick + SKIP_ONE;
    size_t n = strspn(digits, "0123456789");
    return n > 0 && digits[n] == '\0' ? (size_t)(tick - base) : 0;
}

/* The type arguments `<...>` opening at `lt`: their count (the first, then one
 * per top-level comma) into *arity; returns the character after the matching `>`, or the end of
 * the text when it is unbalanced. */
static const char *csharp_skip_type_args(const char *lt, int *arity) {
    int depth = 0;
    *arity = 0;
    for (const char *p = lt; *p; p++) {
        if (*p == '<' || *p == '(' || *p == '[') {
            *arity += depth == 0; /* the opening `<`: the first argument */
            depth++;
        } else if (*p == '>' || *p == ')' || *p == ']') {
            if (--depth == 0) {
                return p + SKIP_ONE;
            }
        } else if (*p == ',' && depth == SKIP_ONE) {
            (*arity)++;
        }
    }
    return lt + strlen(lt);
}

const char *cbm_csharp_arity_name(CBMArena *a, const char *text) {
    if (!text || !strchr(text, '<')) {
        return text;
    }
    /* A closed `<T>` (3 characters) becomes "`1" (2), so the result is never
     * longer; an unclosed trailing `<` could be, and gives NULL below. */
    size_t cap = strlen(text) + SKIP_ONE;
    char *out = (char *)cbm_arena_alloc(a, cap);
    if (!out) {
        return NULL;
    }
    size_t w = 0;
    for (const char *p = text; *p;) {
        if (*p != '<') {
            out[w++] = *p++;
            continue;
        }
        int arity = 0;
        p = csharp_skip_type_args(p, &arity);
        int n = snprintf(out + w, cap - w, "`%d", arity);
        if (n < 0 || (size_t)n >= cap - w) {
            return NULL;
        }
        w += (size_t)n;
    }
    out[w] = '\0';
    return out;
}

// True when `label` belongs in the cross-file name registry (see cbm.h). Single
// source of truth for every registry-seeding site — full, parallel and
// incremental pipelines MUST admit the same set or an incremental re-resolve
// diverges from a clean full reindex.
bool cbm_label_is_registry_symbol(const char *label) {
    if (!label) {
        return false;
    }
    /* "Constant" is a named, file-scope-transcending symbol exactly like
     * Variable. It is deliberately NOT type-like (cbm_label_is_type_like): a
     * constant must never satisfy an inheritance, impl-receiver or semantic-type
     * lookup. */
    return strcmp(label, "Function") == 0 || strcmp(label, "Method") == 0 ||
           cbm_label_is_type_like(label) || strcmp(label, "Variable") == 0 ||
           strcmp(label, "Constant") == 0 || strcmp(label, "Field") == 0;
}

bool cbm_is_keyword(const char *name, CBMLanguage lang) {
    if (!name || !name[0]) {
        return true;
    }

    const char **keywords;
    switch (lang) {
    case CBM_LANG_RUST:
        keywords = rust_keywords;
        break;
    default:
        keywords = generic_keywords;
        break;
    }

    for (const char **kw = keywords; *kw; kw++) {
        if (strcmp(name, *kw) == 0) {
            return true;
        }
    }
    return false;
}

// --- Export detection ---

bool cbm_is_exported(const char *name, CBMLanguage lang) {
    if (!name || !name[0]) {
        return false;
    }
    switch (lang) {
    case CBM_LANG_CSHARP:
        return (name[0] >= 'A' && name[0] <= 'Z');
    default:
        return true;
    }
}

// --- Test file detection ---

static bool has_suffix(const char *str, const char *suffix) {
    size_t slen = strlen(str);
    size_t xlen = strlen(suffix);
    if (xlen > slen) {
        return false;
    }
    return strcmp(str + slen - xlen, suffix) == 0;
}

static bool has_prefix(const char *str, const char *prefix) {
    return strncmp(str, prefix, strlen(prefix)) == 0;
}

// Extract basename from path
static const char *path_basename(const char *path) {
    const char *last = strrchr(path, '/');
    return last ? last + SKIP_ONE : path;
}

// Does path[0..dir_end) hold the directory segment(s) `seg` ("tests/")?
static bool path_has_dir_segment(const char *path, size_t dir_end, const char *seg,
                                 size_t seg_len) {
    for (size_t i = 0; i + seg_len <= dir_end; i++) {
        if ((i == 0 || path[i - SKIP_ONE] == '/') && memcmp(path + i, seg, seg_len) == 0) {
            return true;
        }
    }
    return false;
}

// True when path[0..dir_end) contains a conventional test directory
// (__tests__/, tests/, test/, spec/, src/integrationTest/).
static bool path_in_test_dir(const char *path, size_t dir_end) {
    if (dir_end == 0) {
        return false;
    }
    return mem_find(path, dir_end, "__tests__/", SLEN("__tests__/")) != NULL ||
           path_has_dir_segment(path, dir_end, "tests/", SLEN("tests/")) ||
           path_has_dir_segment(path, dir_end, "test/", SLEN("test/")) ||
           path_has_dir_segment(path, dir_end, "spec/", SLEN("spec/")) ||
           path_has_dir_segment(path, dir_end, "src/integrationTest/",
                                SLEN("src/integrationTest/"));
}

bool cbm_is_test_file(const char *rel_path, CBMLanguage lang) {
    if (!rel_path) {
        return false;
    }
    const char *base = path_basename(rel_path);
    size_t dir_end = (size_t)(base - rel_path);

    /* Directory-based, language-agnostic (#1294, #1556). */
    if (path_in_test_dir(rel_path, dir_end)) {
        return true;
    }

    switch (lang) {
    case CBM_LANG_RUST:
        // Rust tests are typically mod tests inside the file, but test files too
        return has_suffix(base, "_test.rs") || has_prefix(base, "test_");
    case CBM_LANG_CSHARP:
        return has_suffix(base, "Tests.cs") || has_suffix(base, "Test.cs");
    case CBM_LANG_CPP:
    case CBM_LANG_C:
        return has_suffix(base, "_test.c") || has_suffix(base, "_test.cc") ||
               has_suffix(base, "_test.cpp") || has_prefix(base, "test_");
    default:
        return false;
    }
}

// --- AST traversal helpers ---

TSNode cbm_find_child_by_kind(TSNode parent, const char *kind) {
    uint32_t count = ts_node_child_count(parent);
    for (uint32_t i = 0; i < count; i++) {
        TSNode child = ts_node_child(parent, i);
        if (strcmp(ts_node_type(child), kind) == 0) {
            return child;
        }
    }
    TSNode null_node = {0};
    return null_node;
}

int cbm_find_children_by_kind(TSNode parent, const char *kind, TSNode *out, int max) {
    int n = 0;
    uint32_t count = ts_node_child_count(parent);
    for (uint32_t i = 0; i < count && n < max; i++) {
        TSNode child = ts_node_child(parent, i);
        if (strcmp(ts_node_type(child), kind) == 0) {
            out[n++] = child;
        }
    }
    return n;
}

/* ── Node-type classification: TSSymbol bitset acceleration ───────────────
 * cbm_kind_in_set is called for nearly every AST node (function/class/call/
 * import/branching sets), so a linear strcmp over the type-name array is a hot
 * path. tree-sitter already assigns each node type a small integer TSSymbol, so
 * we precompute — per (language, type-array) — a bitset of the matching symbol
 * ids and test ts_node_symbol() in O(1) with no string work.
 *
 * The cache is THREAD-LOCAL: extraction workers are independent threads, so a
 * per-thread cache needs no locking and is trivially correct. Bitsets are built
 * once per (lang, array) per thread from static spec arrays (bounded, stable).
 * Any type name that fails to resolve to a symbol disables the bitset for that
 * set (exact=false) and we fall back to the exact strcmp behavior — so the
 * result is always identical to the original, only faster. */
static bool kind_in_set_strcmp(TSNode node, const char *const *types) {
    const char *kind = ts_node_type(node);
    for (const char *const *t = types; *t; t++) {
        if (strcmp(kind, *t) == 0) {
            return true;
        }
    }
    return false;
}

typedef struct {
    const TSLanguage *lang;   /* NULL = empty slot */
    const char *const *types; /* identity key (static spec array pointer) */
    uint64_t *bits;           /* symbol bitset; NULL when exact==false */
    uint32_t nsyms;           /* ts_language_symbol_count(lang) */
    bool exact;               /* false → every name resolved; use strcmp fallback */
} ks_slot_t;

enum { KS_SLOTS = 512, KS_SLOT_MASK = 511, KS_PROBE = 8 };
static CBM_TLS ks_slot_t ks_cache[KS_SLOTS];

static ks_slot_t *ks_build(const TSLanguage *lang, const char *const *types, ks_slot_t *s) {
    s->lang = lang;
    s->types = types;
    s->bits = NULL;
    s->nsyms = 0;
    s->exact = false;
    uint32_t nsyms = ts_language_symbol_count(lang);
    if (nsyms == 0) {
        return s; /* fall back to strcmp */
    }
    uint64_t *bits = calloc(((size_t)nsyms + 63) / 64, sizeof(uint64_t));
    if (!bits) {
        return s;
    }
    bool all_resolved = true;
    for (const char *const *t = types; *t; t++) {
        uint32_t len = (uint32_t)strlen(*t);
        /* A name may be a named node type or an anonymous token ("for", "&&"):
         * set whichever symbol(s) exist so ts_node_symbol matches either. */
        TSSymbol sn = ts_language_symbol_for_name(lang, *t, len, true);
        TSSymbol sa = ts_language_symbol_for_name(lang, *t, len, false);
        bool any = false;
        if (sn != 0 && sn < nsyms) {
            bits[sn >> 6] |= (uint64_t)1 << (sn & 63);
            any = true;
        }
        if (sa != 0 && sa < nsyms) {
            bits[sa >> 6] |= (uint64_t)1 << (sa & 63);
            any = true;
        }
        if (!any) {
            all_resolved = false; /* unknown name → can't represent exactly */
        }
    }
    if (!all_resolved) {
        free(bits);
        return s; /* exact stays false */
    }
    s->bits = bits;
    s->nsyms = nsyms;
    s->exact = true;
    return s;
}

/* Find or build the cache slot for (lang, types). Returns NULL only if the
 * thread-local table is saturated at this hash (extremely rare → strcmp). */
static ks_slot_t *ks_get(const TSLanguage *lang, const char *const *types) {
    uintptr_t h = ((uintptr_t)types >> 4) ^ ((uintptr_t)lang >> 3) ^ ((uintptr_t)types >> 13);
    for (int probe = 0; probe < KS_PROBE; probe++) {
        ks_slot_t *s = &ks_cache[(size_t)(h + (uintptr_t)probe) & KS_SLOT_MASK];
        if (s->lang == NULL) {
            return ks_build(lang, types, s);
        }
        if (s->lang == lang && s->types == types) {
            return s;
        }
    }
    return NULL;
}

bool cbm_kind_in_set(TSNode node, const char **types) {
    if (!types || !types[0]) {
        return false;
    }
    const TSLanguage *lang = ts_node_language(node);
    if (lang) {
        ks_slot_t *s = ks_get(lang, (const char *const *)types);
        if (s && s->exact && s->bits) {
            TSSymbol sym = ts_node_symbol(node);
            return sym < s->nsyms && (((s->bits[sym >> 6] >> (sym & 63)) & 1U) != 0);
        }
    }
    return kind_in_set_strcmp(node, (const char *const *)types);
}

bool cbm_is_namespace_scope_kind(CBMLanguage lang, const char *kind) {
    if (!kind) {
        return false;
    }
    if (lang == CBM_LANG_CPP) {
        return strcmp(kind, "namespace_definition") == 0;
    }
    return false;
}

/* Free the calling thread's node-type bitset cache (the calloc'd `bits` arrays
 * that cbm_kind_in_set builds lazily). The cache is thread-local, so each worker
 * thread and the main thread must call this at teardown (worker exit / process
 * exit) for LeakSanitizer to report no leak. Safe if no cache was ever built. */
void cbm_kind_in_set_free_cache(void) {
    for (int i = 0; i < KS_SLOTS; i++) {
        free(ks_cache[i].bits);
        ks_cache[i].bits = NULL;
        ks_cache[i].lang = NULL;
        ks_cache[i].types = NULL;
        ks_cache[i].nsyms = 0;
        ks_cache[i].exact = false;
    }
}

bool cbm_walk_stack_reserve(void **items, int *cap, int need, size_t elem_size,
                            const void *inline_buf, const char *walker) {
    if (need <= *cap) {
        return true;
    }
    size_t new_cap = (size_t)*cap;
    while (new_cap < (size_t)need) {
        new_cap *= 2;
    }
    void *grown = NULL;
    if (new_cap <= (size_t)INT_MAX && new_cap <= SIZE_MAX / elem_size) {
        if (*items == inline_buf) {
            grown = cbm_alloc(CBM_MEM_CLASS_EXTRACT, new_cap * elem_size);
            if (grown) {
                memcpy(grown, inline_buf, (size_t)*cap * elem_size);
            }
        } else {
            grown = cbm_realloc(CBM_MEM_CLASS_EXTRACT, *items, new_cap * elem_size);
        }
    }
    if (!grown) {
        char pending[24];
        snprintf(pending, sizeof(pending), "%d", need);
        cbm_log_error("extract.walk_stack_alloc_failed", "walker", walker, "pending", pending);
        return false;
    }
    *items = grown;
    *cap = (int)new_cap;
    return true;
}

void cbm_walk_stack_release(void *items, const void *inline_buf) {
    if (items != inline_buf) {
        cbm_free(CBM_MEM_CLASS_EXTRACT, items);
    }
}

// On-stack first chunk of the walker stacks. Normal functions never leave it;
// only a pending set this large (a very wide or deep body) spills to the heap.
enum { WALK_STACK_INLINE = 512 };

// Loop node-type names across tree-sitter grammars, for loop-nesting depth.
bool cbm_is_loop_node_type(const char *kind) {
    static const char *const loops[] = {"for_statement",
                                        "while_statement",
                                        "do_statement",
                                        "foreach_statement",
                                        "for_range_loop",
                                        "for_expression",
                                        "while_expression",
                                        "loop_expression",
                                        "for",
                                        "while",
                                        NULL};
    for (const char *const *l = loops; *l; l++) {
        if (strcmp(kind, *l) == 0) {
            return true;
        }
    }
    return false;
}

// Is `kind` a chained member/subscript access node? Language-agnostic generic
// set covering the common grammars; used only for the structural "access depth"
// smell, so unmatched grammars simply report 0 (never wrong, just silent).
static bool is_member_access_node(const char *kind) {
    static const char *const access[] = {"field_expression",  "member_access_expression",
                                         "attribute",         "subscript_expression",
                                         "index_expression",  "element_access_expression",
                                         "scoped_identifier", NULL};
    for (const char *const *a = access; *a; a++) {
        if (strcmp(kind, *a) == 0) {
            return true;
        }
    }
    return false;
}

// One traversal computing cyclomatic + cognitive + loop-nesting + access-depth
// metrics. Each frame carries its branch-, loop- and access-nesting depth so
// every metric (cognitive Campbell penalty, loop_depth polynomial-degree proxy,
// max chained access depth) is produced in a single walk.
void cbm_compute_complexity(TSNode node, const char **branching_types, cbm_complexity_t *out) {
    out->cyclomatic = 0;
    out->cognitive = 0;
    out->loop_count = 0;
    out->loop_depth = 0;
    out->max_access_depth = 0;
    if (!branching_types) {
        return;
    }
    struct cx_frame {
        TSNode node;
        int bdepth;
        int ldepth;
        int adepth;
    };
    struct cx_frame inline_stack[WALK_STACK_INLINE];
    struct cx_frame *stack = inline_stack;
    int cap = WALK_STACK_INLINE;
    int top = 0;
    stack[top].node = node;
    stack[top].bdepth = 0;
    stack[top].ldepth = 0;
    stack[top].adepth = 0;
    top++;
    while (top > 0) {
        struct cx_frame f = stack[--top];
        const char *kind = ts_node_type(f.node);
        bool is_branch = false;
        for (const char **t = branching_types; *t; t++) {
            if (strcmp(kind, *t) == 0) {
                is_branch = true;
                break;
            }
        }
        int child_b = f.bdepth;
        int child_l = f.ldepth;
        /* Chained member/subscript access: a.b.c.d nests as access(access(access(a))),
         * so each consecutive access node deepens the chain; non-access nodes reset it. */
        int child_a = 0;
        if (ts_node_is_named(f.node) && is_member_access_node(kind)) {
            child_a = f.adepth + 1;
            if (child_a > out->max_access_depth) {
                out->max_access_depth = child_a;
            }
        }
        if (is_branch) {
            out->cyclomatic++;
            out->cognitive += 1 + f.bdepth; /* +1 plus nesting penalty (Campbell) */
            child_b = f.bdepth + 1;
        }
        /* Only *named* nodes count as loops. In the C grammars the
         * loop's `for`/`while` keyword is an anonymous child token whose node
         * type literally equals "for"/"while"; without this guard each loop is
         * counted twice and nesting depth is inflated by one. */
        if (ts_node_is_named(f.node) && cbm_is_loop_node_type(kind)) {
            out->loop_count++;
            int d = f.ldepth + 1;
            if (d > out->loop_depth) {
                out->loop_depth = d;
            }
            child_l = d;
        }
        uint32_t n = ts_node_child_count(f.node);
        if (!cbm_walk_stack_reserve((void **)&stack, &cap, top + (int)n, sizeof(struct cx_frame),
                                    inline_stack, "compute_complexity")) {
            out->cyclomatic = CBM_WALK_METRIC_UNAVAILABLE;
            out->cognitive = CBM_WALK_METRIC_UNAVAILABLE;
            out->loop_count = CBM_WALK_METRIC_UNAVAILABLE;
            out->loop_depth = CBM_WALK_METRIC_UNAVAILABLE;
            out->max_access_depth = CBM_WALK_METRIC_UNAVAILABLE;
            break;
        }
        for (int i = (int)n - SKIP_ONE; i >= 0; i--) {
            stack[top].node = ts_node_child(f.node, (uint32_t)i);
            stack[top].bdepth = child_b;
            stack[top].ldepth = child_l;
            stack[top].adepth = child_a;
            top++;
        }
    }
    cbm_walk_stack_release(stack, inline_stack);
}

// --- Enclosing function detection ---

// Check if a node type is a terminal C declarator name.
static bool is_c_terminal_name(const char *dk) {
    return strcmp(dk, "identifier") == 0 || strcmp(dk, "field_identifier") == 0 ||
           strcmp(dk, "operator_name") == 0 || strcmp(dk, "operator_cast") == 0 ||
           strcmp(dk, "destructor_name") == 0;
}

// Resolve name from a C++ qualified_identifier/scoped_identifier.
static TSNode resolve_qualified_name(TSNode decl) {
    static const char *name_kinds[] = {"operator_name", "operator_cast",    "destructor_name",
                                       "identifier",    "field_identifier", NULL};
    for (TSNode inner = ts_node_child_by_field_name(decl, TS_FIELD("name"));
         !ts_node_is_null(inner) && (strcmp(ts_node_type(inner), "qualified_identifier") == 0 ||
                                     strcmp(ts_node_type(inner), "scoped_identifier") == 0);
         inner = ts_node_child_by_field_name(decl, TS_FIELD("name"))) {
        decl = inner;
    }
    for (const char **k = name_kinds; *k; k++) {
        TSNode found = cbm_find_child_by_kind(decl, *k);
        if (!ts_node_is_null(found)) {
            return found;
        }
    }
    TSNode null_node = {0};
    return null_node;
}

bool cbm_c_qualifier_is_recovered(TSNode qid) {
    if (ts_node_is_null(qid)) {
        return false;
    }
    uint32_t nc = ts_node_child_count(qid);
    for (uint32_t i = 0; i < nc; i++) {
        TSNode c = ts_node_child(qid, i);
        if (!ts_node_is_named(c) && strcmp(ts_node_type(c), "::") == 0) {
            return ts_node_is_missing(c);
        }
    }
    return false;
}

/* A function DEFINITION's parameter list: empty, `(void)`, or every parameter
 * named (variadic `...` allowed). A function-like macro invocation that only
 * looks like a declarator — `TEST_BEGIN(test_name)`, whose one "parameter" is
 * an untyped identifier read as a type — fails this, so its macro name is never
 * mistaken for the defined function's name. */
static bool c_params_name_every_parameter(TSNode params) {
    enum { MAX_PARAMS_CHECKED = 64 }; /* indexed child access: keep it small */
    uint32_t nc = ts_node_named_child_count(params);
    if (nc > MAX_PARAMS_CHECKED) {
        return false;
    }
    for (uint32_t i = 0; i < nc; i++) {
        TSNode p = ts_node_named_child(params, i);
        const char *pk = ts_node_type(p);
        if (strcmp(pk, "comment") == 0 || strcmp(pk, "variadic_parameter") == 0) {
            continue;
        }
        if (!ts_node_is_null(ts_node_child_by_field_name(p, TS_FIELD("declarator")))) {
            continue;
        }
        /* `(void)`: the one parameter is an unnamed primitive type. */
        TSNode type = ts_node_child_by_field_name(p, TS_FIELD("type"));
        if (nc != 1 || ts_node_is_null(type) || strcmp(ts_node_type(type), "primitive_type") != 0) {
            return false;
        }
    }
    return true;
}

TSNode cbm_c_recovered_func_name(TSNode func_declarator) {
    TSNode null_node = {0};
    if (ts_node_is_null(func_declarator) ||
        strcmp(ts_node_type(func_declarator), "function_declarator") != 0) {
        return null_node;
    }
    TSNode params = ts_node_child_by_field_name(func_declarator, TS_FIELD("parameters"));
    if (ts_node_is_null(params) || !c_params_name_every_parameter(params)) {
        return null_node;
    }
    TSNode err = ts_node_prev_sibling(params);
    if (ts_node_is_null(err) || strcmp(ts_node_type(err), "ERROR") != 0) {
        return null_node;
    }
    /* Only the macro-prefix shape: the ERROR holds nothing but bare identifiers
     * (the real name, possibly after further attribute macros). Any other token
     * means the region is not a declaration this rule can vouch for. */
    enum { MAX_PREFIX_TOKENS = 4 };
    uint32_t nc = ts_node_child_count(err);
    if (nc == 0 || nc > MAX_PREFIX_TOKENS) {
        return null_node;
    }
    TSNode last = null_node;
    for (uint32_t i = 0; i < nc; i++) {
        TSNode c = ts_node_child(err, i);
        const char *ck = ts_node_type(c);
        if (strcmp(ck, "identifier") != 0 && strcmp(ck, "type_identifier") != 0) {
            return null_node;
        }
        last = c;
    }
    return last;
}

// Macro-wrapped definition name — see the header for the full rationale (#946).
TSNode cbm_c_macro_wrapped_name_node(TSNode decl) {
    TSNode null_node = {0};
    if (ts_node_is_null(decl) || strcmp(ts_node_type(decl), "function_declarator") != 0) {
        return null_node;
    }
    TSNode macro = ts_node_child_by_field_name(decl, TS_FIELD("declarator"));
    if (ts_node_is_null(macro) || strcmp(ts_node_type(macro), "function_declarator") != 0) {
        return null_node;
    }
    // The macro itself is a plain or class-qualified name: FNAME / Cls::__API_HOOK.
    TSNode macro_name = ts_node_child_by_field_name(macro, TS_FIELD("declarator"));
    const char *mk = ts_node_is_null(macro_name) ? "" : ts_node_type(macro_name);
    if (strcmp(mk, "identifier") != 0 && strcmp(mk, "qualified_identifier") != 0) {
        return null_node;
    }
    // Exactly one argument, and that argument is a bare name: the grammar reads
    // it as a parameter whose type is the name, with no declarator or qualifier.
    // A multi-argument wrapper does not say which argument names the function.
    TSNode args = ts_node_child_by_field_name(macro, TS_FIELD("parameters"));
    if (ts_node_is_null(args) || ts_node_named_child_count(args) != SKIP_ONE) {
        return null_node;
    }
    TSNode arg = ts_node_named_child(args, 0);
    if (strcmp(ts_node_type(arg), "parameter_declaration") != 0 ||
        ts_node_named_child_count(arg) != SKIP_ONE) {
        return null_node;
    }
    TSNode name = ts_node_child_by_field_name(arg, TS_FIELD("type"));
    const char *nk = ts_node_is_null(name) ? "" : ts_node_type(name);
    if (strcmp(nk, "type_identifier") != 0 && strcmp(nk, "identifier") != 0) {
        return null_node;
    }
    return name;
}

// Resolve function name from C/C++ declarator chain. Shared canonical
// implementation — see the header for the full rationale (#438).
TSNode cbm_resolve_c_declarator_name_node(TSNode func_node) {
    TSNode decl = ts_node_child_by_field_name(func_node, TS_FIELD("declarator"));
    /* Set once a recovered `RetT::name` qualifier was stepped through: on that
     * path the C++ grammar names the function with a type_identifier. */
    bool recovered = false;
    for (int depth = 0; depth < CBM_DECLARATOR_DEPTH_LIMIT && !ts_node_is_null(decl); depth++) {
        const char *dk = ts_node_type(decl);
        if (is_c_terminal_name(dk) || (recovered && strcmp(dk, "type_identifier") == 0)) {
            return decl;
        }
        if (strcmp(dk, "function_declarator") == 0) {
            TSNode real = cbm_c_recovered_func_name(decl);
            if (!ts_node_is_null(real)) {
                return real;
            }
        }
        if (strcmp(dk, "qualified_identifier") == 0 || strcmp(dk, "scoped_identifier") == 0) {
            if (cbm_c_qualifier_is_recovered(decl)) {
                /* `API RetT name(...)`: the "scope" is the return type, the name
                 * side carries the real declarator chain. */
                decl = ts_node_child_by_field_name(decl, TS_FIELD("name"));
                recovered = true;
                continue;
            }
            return resolve_qualified_name(decl);
        }
        /* #946: `FNAME(first)(void)` names the def `first`, not `FNAME` — every
         * definition wrapped by the same macro otherwise shares one QN. */
        TSNode wrapped = cbm_c_macro_wrapped_name_node(decl);
        if (!ts_node_is_null(wrapped)) {
            return wrapped;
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
    TSNode null_node = {0};
    return null_node;
}

/* The C-declarator grammars: same set cbm_resolve_func_name routes through
 * cbm_resolve_c_declarator_name_node. */
static bool c_declarator_lang(CBMLanguage lang) {
    return lang == CBM_LANG_C || lang == CBM_LANG_CPP;
}

bool cbm_c_reserved_func_name(const char *name) {
    /* Statement/operator keywords: error recovery over preprocessor-split code
     * reads `else if (a) (b) {` as a definition `else if(...) {...}`. */
    static const char *const kw[] = {"if",       "else", "for",     "while",   "do",
                                     "switch",   "case", "default", "return",  "break",
                                     "continue", "goto", "sizeof",  "typedef", NULL};
    if (!name) {
        return false;
    }
    for (const char *const *k = kw; *k; k++) {
        if (strcmp(name, *k) == 0) {
            return true;
        }
    }
    return false;
}

bool cbm_is_c_preprocessor_lang(CBMLanguage lang) {
    return lang == CBM_LANG_C || lang == CBM_LANG_CPP;
}

// Convert a resolved function/method name node to its name string. Most nodes
// map directly to their text, but a C++ conversion-operator's `operator_cast`
// node spans the full "operator bool() const" — this grammar folds the parameter
// list and cv-qualifiers into the node. The method's name is only the
// "operator <type>" prefix, so truncate at the first '(' and trim trailing
// space. Without this the conversion operator is indexed as "operator bool()
// const", and a member lookup for "operator bool" (the implicit call in
// `if (obj)`) misses.
char *cbm_func_name_node_text(CBMArena *a, TSNode name_node, const char *source, CBMLanguage lang) {
    char *text = cbm_node_text(a, name_node, source);
    /* A C keyword is never a function name: the definition is an error-recovery
     * artifact. No name means no def and no call scope (calls inside fall back
     * to the enclosing scope), the same as any unnamed definition. */
    if (text && c_declarator_lang(lang) && cbm_c_reserved_func_name(text)) {
        return NULL;
    }
    if (text && strcmp(ts_node_type(name_node), "operator_cast") == 0) {
        char *paren = strchr(text, '(');
        if (paren) {
            while (paren > text && (paren[-1] == ' ' || paren[-1] == '\t')) {
                paren--;
            }
            *paren = '\0';
        }
    }
    /* C# `operator +` is named by its token alone, an anonymous node; any other C# name
     * is a named node. Spelled like C++'s `operator+` and `operator bool`, here so the
     * def name and the call-scope QN cannot disagree. */
    if (text && lang == CBM_LANG_CSHARP && !ts_node_is_named(name_node)) {
        bool word = text[0] >= 'a' && text[0] <= 'z'; /* operator true, operator false */
        return cbm_arena_sprintf(a, "operator%s%s", word ? " " : "", text);
    }
    return text;
}

// --- Module-level detection ---

static const char *module_parents_rust[] = {"source_file", "mod_item", NULL};

static const char *module_parents_csharp[] = {"compilation_unit", "class_declaration",
                                              "namespace_declaration", NULL};

static const char *module_parents_c[] = {"translation_unit", NULL};

// Get the module-level parent type list of a language.
static const char **get_module_parents(CBMLanguage lang) {
    switch (lang) {
    case CBM_LANG_RUST:
        return module_parents_rust;
    case CBM_LANG_CSHARP:
        return module_parents_csharp;
    case CBM_LANG_C:
    case CBM_LANG_CPP:
        return module_parents_c;
    default:
        return NULL;
    }
}

/* Variant that takes the node's parent DIRECTLY. The callers in
 * extract_defs.c iterate a known parent's children, so they already
 * have the parent — passing it here avoids ts_node_parent(node), which
 * is O(n) per call (tree-sitter nodes carry no parent pointer; the
 * parent is found by rescanning from the root). On a pathologically
 * large file (e.g. a 583k-line generated/fixture file with tens of
 * thousands of top-level statements) the old per-child ts_node_parent
 * made extraction O(n²) and effectively hung. */
bool cbm_is_module_level_p(TSNode parent, CBMLanguage lang) {
    if (ts_node_is_null(parent)) {
        return false;
    }
    const char *pk = ts_node_type(parent);

    const char **parents = get_module_parents(lang);
    if (parents) {
        for (const char **p = parents; *p; p++) {
            if (strcmp(pk, *p) == 0) {
                return true;
            }
        }
    }
    return false;
}

// --- FQN computation ---
// project + path_parts_dotted + name. Mirrors src/pipeline/fqn.c.

// Internal helper: find extension start in basename (returns length without ext)
static size_t strip_ext_len(const char *s, size_t len) {
    for (size_t i = len; i > 0; i--) {
        if (s[i - SKIP_ONE] == '.') {
            /* A dot at the very start of a filename segment (index 0, or right
             * after a '/') is a DOTFILE marker (".clang-format"), NOT an
             * extension separator. Stripping there leaves an empty stem whose
             * module QN collides with the parent directory/project root. Keep
             * the whole name as the stem; the leading dot is dropped later in
             * append_path_segments. */
            if (i - SKIP_ONE == 0 || s[i - SKIP_ONE - SKIP_ONE] == '/') {
                return len;
            }
            return i - SKIP_ONE;
        }
        if (s[i - SKIP_ONE] == '/') {
            break;
        }
    }
    return len;
}

// Check if a path part should be skipped (__init__, index).
static bool should_skip_fqn_part(const char *part, size_t part_len, bool is_last, bool has_name) {
    if (!is_last || !has_name) {
        return false;
    }
    if (part_len == INIT_FILE_LEN && memcmp(part, "__init__", INIT_FILE_LEN) == 0) {
        return true;
    }
    if (part_len == INDEX_FILE_LEN && memcmp(part, "index", INDEX_FILE_LEN) == 0) {
        return true;
    }
    return false;
}

// Append dotted path segments from rel_path (extension-stripped) to output buffer.
static char *append_path_segments(char *out, const char *rel_path, size_t plen, bool has_name) {
    const char *start = rel_path;
    const char *end_ptr = rel_path + plen;
    while (start < end_ptr) {
        const char *slash = (const char *)memchr(start, '/', end_ptr - start);
        const char *part_end = slash ? slash : end_ptr;
        size_t part_len = (size_t)(part_end - start);

        if (part_len > 0) {
            bool is_last = (part_end == end_ptr);
            if (!should_skip_fqn_part(start, part_len, is_last, has_name)) {
                /* Drop a leading '.' from a dotfile / hidden-dir segment
                 * (".github" -> "github"). Otherwise the QN
                 * separator '.' plus the segment's own leading '.' produce a
                 * malformed "proj..github" double-dot, and a root dotfile's empty
                 * stem collides with the project QN. */
                const char *seg = start;
                size_t seg_len = part_len;
                if (seg[0] == '.') {
                    seg++;
                    seg_len--;
                }
                if (seg_len > 0) {
                    *out++ = '.';
                    memcpy(out, seg, seg_len);
                    out += seg_len;
                }
            }
        }
        start = part_end + SKIP_ONE;
    }
    return out;
}

char *cbm_fqn_compute(CBMArena *a, const char *project, const char *rel_path, const char *name) {
    if (!project)
        project = "";
    if (!rel_path)
        rel_path = "";
    size_t proj_len = strlen(project);
    size_t path_len = strlen(rel_path);
    size_t name_len = name ? strlen(name) : 0;

    size_t max_len = proj_len + SKIP_ONE + path_len + SKIP_ONE + name_len + SKIP_ONE;
    char *buf = (char *)cbm_arena_alloc(a, max_len);
    if (!buf) {
        return NULL;
    }

    char *out = buf;
    memcpy(out, project, proj_len);
    out += proj_len;

    size_t plen = strip_ext_len(rel_path, path_len);
    out = append_path_segments(out, rel_path, plen, name && name_len > 0);

    if (name && name_len > 0) {
        *out++ = '.';
        memcpy(out, name, name_len);
        out += name_len;
    }
    *out = '\0';
    return buf;
}

char *cbm_fqn_module(CBMArena *a, const char *project, const char *rel_path) {
    return cbm_fqn_compute(a, project, rel_path, NULL);
}

char *cbm_fqn_module_source_lang(CBMArena *a, const char *project, const char *rel_path,
                                 CBMLanguage lang) {
    (void)lang;
    return cbm_fqn_module(a, project, rel_path);
}

char *cbm_fqn_compute_source_lang(CBMArena *a, const char *project, const char *rel_path,
                                  const char *name, CBMLanguage lang) {
    (void)lang;
    return cbm_fqn_compute(a, project, rel_path, name);
}

char *cbm_fqn_folder(CBMArena *a, const char *project, const char *rel_dir) {
    // project.dir1.dir2
    size_t proj_len = strlen(project);
    size_t dir_len = strlen(rel_dir);
    size_t max_len = proj_len + SKIP_ONE + dir_len + SKIP_ONE;
    char *buf = (char *)cbm_arena_alloc(a, max_len);
    if (!buf) {
        return NULL;
    }

    char *out = buf;
    memcpy(out, project, proj_len);
    out += proj_len;

    if (dir_len > 0 && !(dir_len == SKIP_ONE && rel_dir[0] == '.')) {
        const char *start = rel_dir;
        const char *end_ptr = rel_dir + dir_len;
        while (start < end_ptr) {
            const char *slash = (const char *)memchr(start, '/', end_ptr - start);
            const char *part_end = slash ? slash : end_ptr;
            size_t part_len = (size_t)(part_end - start);
            if (part_len > 0) {
                *out++ = '.';
                memcpy(out, start, part_len);
                out += part_len;
            }
            start = part_end + SKIP_ONE;
        }
    }
    *out = '\0';
    return buf;
}
