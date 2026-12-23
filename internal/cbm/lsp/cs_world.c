/*
 * cs_world.c — see cs_world.h. The facts of a file are lines of tab-separated fields:
 *   U flags alias target scope                       a using directive; flags: g global, s static;
 *                                                    scope: the namespace block it stands in
 *   T kind[p][r] outer ns name tparams limits bases  a type; outer: its number among the T lines, -1 for none;
 *                                                    ns "?": lost to a parse error; p: partial; r: ns recovered
 *   M kind[x] type name result params tparams limits a member of the type with that number: m method,
 *                                                    c constructor, f field, property or event; x: extension;
 *                                                    p: primary constructor
 */
#include "cs_world.h"
#include "../helpers.h"
#include "lsp_work.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const CsType cs_unknown = {.kind = CS_UNKNOWN, .decl = -1};
const CsType cs_library = {.kind = CS_EXTERNAL, .decl = -1, .name = {"", 0}};

bool cs_str_eq(CsStr a, const char *b) {
    return a.s && strncmp(a.s, b, (size_t)a.n) == 0 && b[a.n] == '\0';
}

CsStr cs_str(const char *s) {
    return (CsStr){s, (int)strlen(s)};
}

static CsStr trimmed(CsStr s) {
    while (s.n > 0 && (unsigned char)s.s[0] <= ' ') {
        s.s++;
        s.n--;
    }
    while (s.n > 0 && (unsigned char)s.s[s.n - 1] <= ' ') {
        s.n--;
    }
    return s;
}

/* ── facts ─────────────────────────────────────────────────────── */

typedef struct {
    CBMArena *a;
    const char *src;
    char *buf;
    size_t len, cap;
    int types;
    bool failed;
    bool damaged; /* the tree has errors: a namespace may be missing from it */
} Facts;

static void put(Facts *f, const char *s, size_t n) {
    if (f->len + n + 1 > f->cap) {
        size_t cap = (f->cap ? f->cap * 2 : 4096) + n;
        char *grown = realloc(f->buf, cap);
        if (!grown) {
            f->failed = true;
            return;
        }
        f->buf = grown;
        f->cap = cap;
    }
    if (n > 0) {
        memcpy(f->buf + f->len, s, n);
    }
    f->len += n;
    f->buf[f->len] = '\0';
}

static void put_text(Facts *f, const char *s) {
    put(f, s, strlen(s));
}

/* Source text as part of a field: a comment or a run of white space becomes one space. */
static void put_code(Facts *f, uint32_t from, uint32_t to) {
    const char *s = f->src;
    bool space = false;
    bool any = false;
    for (uint32_t i = from; i < to; i++) {
        if (s[i] == '/' && i + 1 < to && s[i + 1] == '/') {
            while (i < to && s[i] != '\n') {
                i++;
            }
            space = true;
        } else if (s[i] == '/' && i + 1 < to && s[i + 1] == '*') {
            i += 2;
            while (i + 1 < to && !(s[i] == '*' && s[i + 1] == '/')) {
                i++;
            }
            i++;
            space = true;
        } else if ((unsigned char)s[i] <= ' ') {
            space = true;
        } else {
            if (space && any) {
                put(f, " ", 1);
            }
            put(f, s + i, 1);
            space = false;
            any = true;
        }
    }
}

static void put_node(Facts *f, TSNode n) {
    if (!ts_node_is_null(n)) {
        put_code(f, ts_node_start_byte(n), ts_node_end_byte(n));
    }
}

static bool is(TSNode n, const char *kind) {
    return !ts_node_is_null(n) && strcmp(ts_node_type(n), kind) == 0;
}

static TSNode field(TSNode n, const char *name) {
    return ts_node_child_by_field_name(n, name, (uint32_t)strlen(name));
}

static TSNode child_of_kind(TSNode n, const char *kind) {
    uint32_t count = ts_node_child_count(n);
    for (uint32_t i = 0; i < count; i++) {
        TSNode c = ts_node_child(n, i);
        if (is(c, kind)) {
            return c;
        }
    }
    return (TSNode){0};
}

static bool has_modifier(Facts *f, TSNode n, const char *word) {
    uint32_t count = ts_node_child_count(n);
    size_t len = strlen(word);
    for (uint32_t i = 0; i < count; i++) {
        TSNode c = ts_node_child(n, i);
        if (is(c, "modifier") && ts_node_end_byte(c) - ts_node_start_byte(c) == len &&
            memcmp(f->src + ts_node_start_byte(c), word, len) == 0) {
            return true;
        }
    }
    return false;
}

static void put_tparams(Facts *f, TSNode decl) {
    TSNode list = child_of_kind(decl, "type_parameter_list");
    if (ts_node_is_null(list)) {
        return;
    }
    uint32_t count = ts_node_named_child_count(list);
    bool any = false;
    for (uint32_t i = 0; i < count; i++) {
        TSNode p = ts_node_named_child(list, i);
        TSNode name = field(p, "name");
        if (is(p, "type_parameter") && !ts_node_is_null(name)) {
            put(f, ",", any ? 1 : 0);
            put_node(f, name);
            any = true;
        }
    }
}

/* "T:IFoo;U:Bar": the first constraint of each parameter that names a type. */
static void put_limits(Facts *f, TSNode decl) {
    uint32_t count = ts_node_named_child_count(decl);
    bool any = false;
    for (uint32_t i = 0; i < count; i++) {
        TSNode clause = ts_node_named_child(decl, i);
        if (!is(clause, "type_parameter_constraints_clause")) {
            continue;
        }
        uint32_t parts = ts_node_named_child_count(clause);
        for (uint32_t k = 1; k < parts; k++) {
            TSNode type = field(ts_node_named_child(clause, k), "type");
            if (!ts_node_is_null(type)) {
                put(f, ";", any ? 1 : 0);
                put_node(f, ts_node_named_child(clause, 0));
                put(f, ":", 1);
                put_node(f, type);
                any = true;
                break;
            }
        }
    }
}

static void put_member(Facts *f, const char *kind, int type, TSNode name, TSNode result, TSNode decl) {
    char head[40];
    snprintf(head, sizeof(head), "M\t%s\t%d\t", kind, type);
    put_text(f, head);
    put_node(f, name);
    put(f, "\t", 1);
    put_node(f, result);
    put(f, "\t", 1);
    if (!ts_node_is_null(decl)) {
        put_node(f, child_of_kind(decl, "parameter_list"));
        put(f, "\t", 1);
        put_tparams(f, decl);
        put(f, "\t", 1);
        put_limits(f, decl);
    } else {
        put(f, "\t\t", 2);
    }
    put(f, "\n", 1);
}

static bool blank_before(const char *src, uint32_t at) {
    while (at > 0 && src[at - 1] != '\n') {
        at--;
        if (src[at] != ' ' && src[at] != '\t') {
            return false;
        }
    }
    return true;
}

static bool dotted_char(char c) {
    return c == '.' || c == '_' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

/* The namespace a parse error dissolved: the last one the text opens before the type. */
static CsStr namespace_before(Facts *f, uint32_t at) {
    static const char word[] = "namespace ";
    enum { WORD = sizeof(word) - 1 };
    CsStr found = {NULL, 0};
    for (uint32_t i = 0; i + WORD < at; i++) {
        if (f->src[i] != 'n' || memcmp(f->src + i, word, WORD) != 0 || !blank_before(f->src, i)) {
            continue;
        }
        uint32_t from = i + WORD;
        uint32_t to = from;
        while (to < at && dotted_char(f->src[to])) {
            to++;
        }
        if (to > from) {
            found = (CsStr){f->src + from, (int)(to - from)};
        }
        i = to;
    }
    return found;
}

static void facts_type(Facts *f, TSNode n, int outer, CsStr ns, bool ns_known, int depth);

/* C# 14 `extension(Foo x) { ... }` parses as a constructor whose body holds local functions. */
static void facts_extension_block(Facts *f, TSNode block, TSNode receiver, int type) {
    uint32_t count = ts_node_named_child_count(block);
    for (uint32_t i = 0; i < count; i++) {
        TSNode fn = ts_node_named_child(block, i);
        if (!is(fn, "local_function_statement")) {
            continue;
        }
        char head[40];
        snprintf(head, sizeof(head), "M\tmx\t%d\t", type);
        put_text(f, head);
        put_node(f, field(fn, "name"));
        put(f, "\t", 1);
        put_node(f, field(fn, "type"));
        put_text(f, "\t(this ");
        put_code(f, ts_node_start_byte(receiver) + 1, ts_node_end_byte(receiver) - 1);
        TSNode own = field(fn, "parameters");
        if (!ts_node_is_null(own) && ts_node_named_child_count(own) > 0) {
            put_text(f, ", ");
            put_code(f, ts_node_start_byte(own) + 1, ts_node_end_byte(own) - 1);
        }
        put_text(f, ")\t");
        put_tparams(f, fn);
        put(f, "\t", 1);
        put_limits(f, fn);
        put(f, "\n", 1);
    }
}

static bool is_type_decl(const char *kind) {
    return strcmp(kind, "class_declaration") == 0 || strcmp(kind, "struct_declaration") == 0 ||
           strcmp(kind, "record_declaration") == 0 || strcmp(kind, "interface_declaration") == 0 ||
           strcmp(kind, "enum_declaration") == 0 || strcmp(kind, "delegate_declaration") == 0;
}

/* A node that only wraps declarations: a condition of the preprocessor or a parse error. */
static bool is_wrapper(const char *kind) {
    return strncmp(kind, "preproc_if", 10) == 0 || strncmp(kind, "preproc_el", 10) == 0 ||
           strcmp(kind, "ERROR") == 0 || strcmp(kind, "declaration_list") == 0;
}

static void facts_variables(Facts *f, TSNode n, int type) {
    TSNode vars = child_of_kind(n, "variable_declaration");
    if (ts_node_is_null(vars)) {
        return;
    }
    uint32_t count = ts_node_named_child_count(vars);
    for (uint32_t i = 0; i < count; i++) {
        TSNode v = ts_node_named_child(vars, i);
        if (is(v, "variable_declarator")) {
            put_member(f, "f", type, field(v, "name"), field(vars, "type"), (TSNode){0});
        }
    }
}

static void facts_primary_params(Facts *f, TSNode decl, TSNode list, int type) {
    char head[40];
    snprintf(head, sizeof(head), "M\tcp\t%d\t", type);
    put_text(f, head);
    put_node(f, field(decl, "name"));
    put_text(f, "\t\t");
    put_node(f, list);
    put_text(f, "\t\t\n");
    uint32_t count = ts_node_named_child_count(list);
    for (uint32_t i = 0; i < count; i++) {
        TSNode p = ts_node_named_child(list, i);
        if (is(p, "parameter") && !ts_node_is_null(field(p, "name"))) {
            put_member(f, "f", type, field(p, "name"), field(p, "type"), (TSNode){0});
        }
    }
}

enum { FACTS_MAX_DEPTH = 200 };

static void facts_method(Facts *f, TSNode n, int type) {
    TSNode params = child_of_kind(n, "parameter_list");
    TSNode first = ts_node_is_null(params) ? params : child_of_kind(params, "parameter");
    bool extension = !ts_node_is_null(first) && has_modifier(f, first, "this");
    TSNode result = field(n, "returns");
    put_member(f, extension ? "mx" : "m", type, field(n, "name"),
               ts_node_is_null(result) ? field(n, "type") : result, n);
}

static void facts_constructor(Facts *f, TSNode n, int type) {
    TSNode block = child_of_kind(n, "block");
    TSNode params = child_of_kind(n, "parameter_list");
    TSNode name = field(n, "name");
    bool extension = !ts_node_is_null(name) && ts_node_end_byte(name) - ts_node_start_byte(name) == 9 &&
                     memcmp(f->src + ts_node_start_byte(name), "extension", 9) == 0;
    if (extension && !ts_node_is_null(block) && !ts_node_is_null(params)) {
        facts_extension_block(f, block, params, type);
    } else {
        put_member(f, "c", type, name, (TSNode){0}, n);
    }
}

static void facts_members(Facts *f, TSNode body, int type, int depth) {
    if (ts_node_is_null(body) || depth > FACTS_MAX_DEPTH) {
        return;
    }
    TSTreeCursor cur = ts_tree_cursor_new(body);
    bool more = ts_tree_cursor_goto_first_child(&cur);
    for (; more; more = ts_tree_cursor_goto_next_sibling(&cur)) {
        TSNode n = ts_tree_cursor_current_node(&cur);
        const char *k = ts_node_type(n);
        if (strcmp(k, "method_declaration") == 0) {
            facts_method(f, n, type);
        } else if (strcmp(k, "constructor_declaration") == 0) {
            facts_constructor(f, n, type);
        } else if (strcmp(k, "property_declaration") == 0 || strcmp(k, "event_declaration") == 0) {
            put_member(f, "f", type, field(n, "name"), field(n, "type"), (TSNode){0});
        } else if (strcmp(k, "indexer_declaration") == 0) {
            char head[40];
            snprintf(head, sizeof(head), "M\tf\t%d\tthis[]\t", type);
            put_text(f, head);
            put_node(f, field(n, "type"));
            put_text(f, "\t\t\t\n");
        } else if (strcmp(k, "field_declaration") == 0 || strcmp(k, "event_field_declaration") == 0) {
            facts_variables(f, n, type);
        } else if (is_type_decl(k)) {
            facts_type(f, n, type, (CsStr){NULL, 0}, true, depth + 1);
        } else if (is_wrapper(k)) {
            facts_members(f, n, type, depth + 1);
        }
    }
    ts_tree_cursor_delete(&cur);
}

static void put_bases(Facts *f, TSNode decl) {
    TSNode bases = child_of_kind(decl, "base_list");
    if (ts_node_is_null(bases)) {
        return;
    }
    uint32_t count = ts_node_named_child_count(bases);
    bool any = false;
    for (uint32_t i = 0; i < count; i++) {
        TSNode b = ts_node_named_child(bases, i);
        if (is(b, "argument_list") || ts_node_is_extra(b)) {
            continue; /* the arguments of a primary constructor's base */
        }
        TSNode type = b;
        if (is(b, "primary_constructor_base_type")) {
            type = field(b, "type");
            type = ts_node_is_null(type) ? ts_node_named_child(b, 0) : type;
        }
        put(f, "|", any ? 1 : 0);
        put_node(f, type);
        any = true;
    }
}

static char type_kind(TSNode n) {
    const char *k = ts_node_type(n);
    if (k[0] != 'r') {
        return k[0]; /* class, struct, interface, enum, delegate */
    }
    return ts_node_is_null(child_of_kind(n, "struct")) ? CS_DECL_CLASS : CS_DECL_STRUCT;
}

static void facts_type(Facts *f, TSNode n, int outer, CsStr ns, bool ns_known, int depth) {
    TSNode name = field(n, "name");
    if (ts_node_is_null(name) || depth > FACTS_MAX_DEPTH) {
        return;
    }
    char kind = type_kind(n);
    int self = f->types++;
    bool recovered = outer < 0 && !ns_known;
    if (recovered) {
        ns = namespace_before(f, ts_node_start_byte(n));
        ns_known = ns.n > 0;
    }
    char head[40];
    snprintf(head, sizeof(head), "T\t%c%s%s\t%d\t", kind, has_modifier(f, n, "partial") ? "p" : "",
             recovered ? "r" : "", outer);
    put_text(f, head);
    if (outer < 0 && !ns_known) {
        put(f, "?", 1);
    } else {
        put(f, ns.s ? ns.s : "", (size_t)ns.n);
    }
    put(f, "\t", 1);
    put_node(f, name);
    put(f, "\t", 1);
    put_tparams(f, n);
    put(f, "\t", 1);
    put_limits(f, n);
    put(f, "\t", 1);
    if (kind != CS_DECL_ENUM) {
        put_bases(f, n);
    }
    put(f, "\n", 1);
    if (kind == CS_DECL_DELEGATE) {
        snprintf(head, sizeof(head), "M\tm\t%d\tInvoke\t", self);
        put_text(f, head);
        put_node(f, field(n, "type"));
        put(f, "\t", 1);
        put_node(f, child_of_kind(n, "parameter_list"));
        put_text(f, "\t\t\n");
        return;
    }
    TSNode primary = child_of_kind(n, "parameter_list");
    if (!ts_node_is_null(primary)) {
        facts_primary_params(f, n, primary, self);
    }
    if (kind != CS_DECL_ENUM) {
        facts_members(f, field(n, "body"), self, depth + 1);
    }
}

static void facts_using(Facts *f, TSNode n, CsStr scope) {
    uint32_t count = ts_node_child_count(n);
    bool global = false;
    bool is_static = false;
    TSNode target = {0};
    TSNode alias = field(n, "name");
    for (uint32_t i = 0; i < count; i++) {
        TSNode c = ts_node_child(n, i);
        const char *k = ts_node_type(c);
        global = global || strcmp(k, "global") == 0;
        is_static = is_static || strcmp(k, "static") == 0;
        if (ts_node_is_named(c) && (ts_node_is_null(alias) || !ts_node_eq(c, alias))) {
            target = c;
        }
    }
    if (ts_node_is_null(target)) {
        return;
    }
    put_text(f, "U\t");
    put_text(f, global ? "g" : "");
    put_text(f, is_static ? "s" : "");
    put(f, "\t", 1);
    put_node(f, alias);
    put(f, "\t", 1);
    put_node(f, target);
    put(f, "\t", 1);
    put(f, scope.s ? scope.s : "", (size_t)scope.n);
    put(f, "\n", 1);
}

static void facts_scope(Facts *f, TSNode n, CsStr ns, int depth) {
    if (ts_node_is_null(n) || depth > FACTS_MAX_DEPTH) {
        return;
    }
    TSTreeCursor cur = ts_tree_cursor_new(n);
    bool more = ts_tree_cursor_goto_first_child(&cur);
    for (; more; more = ts_tree_cursor_goto_next_sibling(&cur)) {
        TSNode c = ts_tree_cursor_current_node(&cur);
        const char *k = ts_node_type(c);
        if (strcmp(k, "using_directive") == 0) {
            facts_using(f, c, ns);
        } else if (strcmp(k, "namespace_declaration") == 0 || strcmp(k, "file_scoped_namespace_declaration") == 0) {
            TSNode name = field(c, "name");
            if (ts_node_is_null(name)) {
                continue;
            }
            uint32_t from = ts_node_start_byte(name);
            CsStr own = {f->src + from, (int)(ts_node_end_byte(name) - from)};
            if (ns.n > 0) {
                const char *full = cbm_arena_sprintf(f->a, "%.*s.%.*s", ns.n, ns.s, own.n, own.s);
                own = full ? cs_str(full) : own;
            }
            if (k[0] == 'f') {
                ns = own; /* it covers the declarations after it */
                facts_scope(f, c, ns, depth + 1);
            } else {
                facts_scope(f, field(c, "body"), own, depth + 1);
            }
        } else if (is_type_decl(k)) {
            facts_type(f, c, -1, ns, ns.n > 0 || !f->damaged, depth + 1);
        } else if (is_wrapper(k)) {
            facts_scope(f, c, ns, depth + 1);
        }
    }
    ts_tree_cursor_delete(&cur);
}

const char *cbm_cs_collect_facts(CBMArena *a, const char *source, TSNode root) {
    Facts f = {.a = a, .src = source, .damaged = ts_node_has_error(root)};
    put(&f, "", 0);
    facts_scope(&f, root, (CsStr){NULL, 0}, 0);
    char *text = f.failed ? NULL : cbm_arena_strndup(a, f.buf, f.len);
    free(f.buf);
    return text;
}

void cs_generic_names(CBMArena *a, const char *source, TSNode decl, const char **tparams, const char **limits) {
    Facts f = {.a = a, .src = source};
    put_tparams(&f, decl);
    size_t split = f.len;
    put_limits(&f, decl);
    char *text = f.failed ? NULL : cbm_arena_strndup(a, f.buf ? f.buf : "", split);
    *tparams = text ? text : "";
    text = f.failed ? NULL : cbm_arena_strndup(a, f.buf ? f.buf + split : "", f.len - split);
    *limits = text ? text : "";
    free(f.buf);
}

/* ── hashing ───────────────────────────────────────────────────── */

#define HASH_SEED 0x811C9DC5u

static unsigned hash_str(CsStr s, unsigned h) {
    for (int i = 0; i < s.n; i++) {
        h = (h ^ (unsigned char)s.s[i]) * 16777619u;
    }
    return h ^ (h >> 15);
}

static unsigned slot_of(const CsWorld *w, CsStr s) {
    return hash_str(s, HASH_SEED) & w->mask;
}

static unsigned member_slot(const CsWorld *w, int decl, CsStr name) {
    return hash_str(name, HASH_SEED + (unsigned)decl * 2654435761u) & w->mask;
}

int cs_file_by_module(const CsWorld *w, const char *module) {
    for (int i = w->file_by_module[slot_of(w, cs_str(module))]; i > 0; i = w->file_next[i - 1]) {
        if (strcmp(w->files[i - 1].module, module) == 0) {
            return i - 1;
        }
    }
    return -1;
}

int cs_decl_by_qn(const CsWorld *w, const char *qn) {
    for (int i = w->decl_by_qn[slot_of(w, cs_str(qn))]; i > 0; i = w->decl_qn_next[i - 1]) {
        if (strcmp(w->decls[i - 1].qn, qn) == 0) {
            return i - 1;
        }
    }
    return -1;
}

int cs_ns_find(const CsWorld *w, CsStr name) {
    for (int i = w->ns_by_name[slot_of(w, name)]; i > 0; i = w->ns_next[i - 1]) {
        if (cs_str_eq(name, w->ns_names[i - 1])) {
            return i - 1;
        }
    }
    return CS_NS_NONE;
}

static int same_name_decl(const CsWorld *w, int i, CsStr name) {
    while (i >= 0 && !cs_str_eq(name, w->decls[i].name)) {
        CBM_LSP_WORK(1);
        i = w->decls[i].next_name;
    }
    return i;
}

static int first_decl(const CsWorld *w, CsStr name) {
    return same_name_decl(w, w->decl_by_name[slot_of(w, name)] - 1, name);
}

static int next_decl(const CsWorld *w, int i, CsStr name) {
    return same_name_decl(w, w->decls[i].next_name, name);
}

static int same_key_member(const CsWorld *w, int i, int decl, CsStr name) {
    while (i >= 0 && (w->members[i].decl != decl || !cs_str_eq(name, w->members[i].name))) {
        CBM_LSP_WORK(1);
        i = w->members[i].next_same;
    }
    return i;
}

int cs_first_member(const CsWorld *w, int decl, CsStr name) {
    return same_key_member(w, w->member_by_key[member_slot(w, decl, name)] - 1, decl, name);
}

int cs_next_member(const CsWorld *w, int i, CsStr name) {
    return same_key_member(w, w->members[i].next_same, w->members[i].decl, name);
}

static int same_name_method(const CsWorld *w, int i, CsStr name) {
    while (i >= 0 && !cs_str_eq(name, w->members[i].name)) {
        CBM_LSP_WORK(1);
        i = w->members[i].next_name;
    }
    return i;
}

int cs_first_method(const CsWorld *w, CsStr name) {
    return same_name_method(w, w->method_by_name[slot_of(w, name)] - 1, name);
}

int cs_next_method(const CsWorld *w, int i, CsStr name) {
    return same_name_method(w, w->members[i].next_name, name);
}

int cs_nearness(const char *a, const char *b) {
    int same = 0;
    for (; *a && *a == *b; a++, b++) {
        same += *a == '.';
    }
    return same + (*a == *b || (*a == '.' && !*b) || (*b == '.' && !*a));
}

/* ── building the world ────────────────────────────────────────── */

static int add_ns(CsWorld *w, CBMArena *a, CsStr name) {
    if (name.n == 0) {
        return 0;
    }
    int found = cs_ns_find(w, name);
    if (found >= 0) {
        return found;
    }
    int dot = name.n - 1;
    while (dot > 0 && name.s[dot] != '.') {
        dot--;
    }
    int parent = add_ns(w, a, (CsStr){name.s, dot});
    int i = w->ns_count++;
    w->ns_names[i] = cbm_arena_strndup(a, name.s, (size_t)name.n);
    w->ns_parent[i] = parent;
    unsigned slot = slot_of(w, name);
    w->ns_next[i] = w->ns_by_name[slot];
    w->ns_by_name[slot] = i + 1;
    return i;
}

static int count_items(const char *text) {
    int n = text[0] ? 1 : 0;
    for (; *text; text++) {
        n += *text == ',';
    }
    return n;
}

/* Cut the next tab-separated field of a line. */
static const char *cut(char **p) {
    char *from = *p;
    char *to = from;
    while (*to && *to != '\t') {
        to++;
    }
    *p = *to ? to + 1 : to;
    *to = '\0';
    return from;
}

static void read_type(CsWorld *w, CBMArena *a, int file, int first, char *p) {
    int self = w->decl_count++;
    CsDecl *d = &w->decls[self];
    const char *kind = cut(&p);
    int outer = atoi(cut(&p));
    const char *ns = cut(&p);
    d->kind = kind[0];
    d->partial = strchr(kind, 'p') != NULL;
    d->recovered = strchr(kind, 'r') != NULL;
    d->file = file;
    d->outer = outer < 0 ? -1 : first + outer;
    d->ns = outer >= 0 ? CS_NS_NONE : ns[0] == '?' ? CS_NS_UNKNOWN : add_ns(w, a, cs_str(ns));
    if (d->ns >= 0) {
        w->ns_has_types[d->ns] = true;
    }
    d->name = cut(&p);
    d->tparams = cut(&p);
    d->limits = cut(&p);
    d->bases_text = cut(&p);
    d->arity = count_items(d->tparams);
    const char *owner = outer >= 0 ? w->decls[d->outer].qn : w->files[file].module;
    const char *qn = d->arity ? cbm_arena_sprintf(a, "%s.%s`%d", owner, d->name, d->arity)
                              : cbm_arena_sprintf(a, "%s.%s", owner, d->name);
    d->qn = qn ? qn : "";
    d->next_part = self;
    unsigned slot = slot_of(w, cs_str(d->name));
    d->next_name = w->decl_by_name[slot] - 1;
    w->decl_by_name[slot] = self + 1;
    slot = slot_of(w, cs_str(d->qn));
    w->decl_qn_next[self] = w->decl_by_qn[slot];
    w->decl_by_qn[slot] = self + 1;
}

static void read_member(CsWorld *w, int first, char *p) {
    int self = w->member_count++;
    CsMember *m = &w->members[self];
    const char *kind = cut(&p);
    m->kind = kind[0];
    m->extension = kind[1] == 'x';
    m->primary = kind[1] == 'p';
    m->decl = first + atoi(cut(&p));
    m->name = cut(&p);
    m->type = cut(&p);
    m->params = cut(&p);
    m->tparams = cut(&p);
    m->limits = cut(&p);
    m->next_name = -1;
    unsigned slot = member_slot(w, m->decl, cs_str(m->name));
    m->next_same = w->member_by_key[slot] - 1;
    w->member_by_key[slot] = self + 1;
    if (m->kind == CS_MEMBER_METHOD) {
        slot = slot_of(w, cs_str(m->name));
        m->next_name = w->method_by_name[slot] - 1;
        w->method_by_name[slot] = self + 1;
    }
    CBM_LSP_WORK(1);
}

static void read_using(CsWorld *w, CBMArena *a, int file, char *p) {
    CsUsing *u = &w->usings[w->using_count++];
    const char *flags = cut(&p);
    const char *alias = cut(&p);
    u->alias = alias[0] ? alias : NULL;
    u->target = cut(&p);
    u->scope = add_ns(w, a, cs_str(cut(&p)));
    u->global = flags[0] == 'g';
    u->is_static = strchr(flags, 's') != NULL;
    u->ns = CS_NS_NONE;
    u->decl = -1;
    u->file = file;
}

static void read_facts(CsWorld *w, CBMArena *a, const char *module, const char *facts) {
    int file = w->file_count++;
    w->files[file] = (CsFile){.module = module, .first_using = w->using_count};
    unsigned slot = slot_of(w, cs_str(module));
    w->file_next[file] = w->file_by_module[slot];
    w->file_by_module[slot] = file + 1;
    int first = w->decl_count;
    char *p = cbm_arena_strdup(a, facts);
    while (p && *p) {
        char *end = strchr(p, '\n');
        if (!end) {
            break;
        }
        *end = '\0';
        if (p[0] == 'T') {
            read_type(w, a, file, first, p + 2);
        } else if (p[0] == 'M') {
            read_member(w, first, p + 2);
        } else if (p[0] == 'U') {
            read_using(w, a, file, p + 2);
        }
        p = end + 1;
    }
    w->files[file].using_count = w->using_count - w->files[file].first_using;
}

/* What each using directive opens. */
static void bind_usings(CsWorld *w, CBMArena *a) {
    for (int i = 0; i < w->using_count; i++) {
        CsUsing *u = &w->usings[i];
        CsPlace top = {.file = u->file, .ns = 0, .decl = -1};
        CsStr target = cs_str(u->target);
        if (target.n > 8 && strncmp(target.s, "global::", 8) == 0) {
            target.s += 8;
            target.n -= 8;
        }
        u->ns = cs_ns_find(w, target);
        if (u->ns < 0) {
            const CsType *t = cs_project_type(w, a, &top, target);
            u->decl = t ? t->decl : -1;
        }
        if (u->global) {
            w->globals[w->global_count++] = i;
        }
    }
}

static int count_dots(const char *s) {
    int n = 0;
    for (; *s; s++) {
        n += *s == '.';
    }
    return n;
}

static bool same_partial_type(const CsWorld *w, int i, int k) {
    const CsDecl *d = &w->decls[i];
    const CsDecl *o = &w->decls[k];
    if (!o->partial || o->arity != d->arity || o->ns != d->ns || d->ns == CS_NS_UNKNOWN ||
        strcmp(o->name, d->name) != 0) {
        return false;
    }
    if (d->ns == CS_NS_NONE) { /* nested: the outer types are parts of one type */
        return d->outer == o->outer || same_partial_type(w, d->outer, o->outer);
    }
    if (d->ns == 0) { /* without a namespace only a file of the same folder holds another part */
        const char *here = w->files[d->file].module;
        return cs_nearness(here, w->files[o->file].module) >= count_dots(here);
    }
    return true;
}

/* Join the parts of each partial type into a ring. */
static void bind_parts(CsWorld *w) {
    for (int i = 0; i < w->decl_count; i++) {
        CsDecl *d = &w->decls[i];
        /* The chain leads to earlier types only, whose own parts are joined already. */
        for (int k = d->partial ? d->next_name : -1; k >= 0; k = w->decls[k].next_name) {
            if (same_partial_type(w, i, k)) {
                d->next_part = w->decls[k].next_part;
                w->decls[k].next_part = i;
                break;
            }
        }
    }
}

static void bind_bases(CsWorld *w, CBMArena *a) {
    for (int i = 0; i < w->decl_count; i++) {
        CsDecl *d = &w->decls[i];
        if (!d->bases_text[0]) {
            continue;
        }
        int count = 1;
        for (const char *p = d->bases_text; *p; p++) {
            count += *p == '|';
        }
        const CsType **list = cbm_arena_alloc(a, (size_t)count * sizeof(*list));
        if (!list) {
            return;
        }
        CsPlace at = {.file = d->file, .decl = i};
        for (int k = i; k >= 0; k = w->decls[k].outer) {
            at.ns = w->decls[k].ns;
        }
        int n = 0;
        for (const char *p = d->bases_text; *p;) {
            const char *end = strchr(p, '|');
            int len = end ? (int)(end - p) : (int)strlen(p);
            list[n++] = cs_type_of_text(w, a, &at, (CsStr){p, len});
            p += len + (end != NULL);
        }
        d->bases = list;
        d->base_count = n;
    }
}

static bool is_facts(const CBMLSPDef *d) {
    return d->label && strcmp(d->label, CBM_CS_FACTS_LABEL) == 0 && d->embedded_types && d->qualified_name;
}

static int compare_modules(const void *left, const void *right) {
    return strcmp((*(const CBMLSPDef *const *)left)->qualified_name, (*(const CBMLSPDef *const *)right)->qualified_name);
}

CsWorld *cbm_cs_build_world(CBMArena *a, const CBMLSPDef *defs, int def_count) {
    int files = 0;
    int types = 0;
    int members = 0;
    int usings = 0;
    int dots = 0;
    for (int i = 0; i < def_count; i++) {
        if (!is_facts(&defs[i])) {
            continue;
        }
        files++;
        const char *line = defs[i].embedded_types;
        for (const char *p = line; *p; p++) {
            if (*p == '\n') {
                line = p + 1;
            } else if (p == line) {
                types += *p == 'T';
                members += *p == 'M';
                usings += *p == 'U';
            }
            dots += *p == '.' && (*line == 'T' || *line == 'U');
        }
    }
    CsWorld *w = cbm_arena_calloc(a, sizeof(*w));
    if (!w) {
        return NULL;
    }
    unsigned slots = 64;
    while (slots < (unsigned)(types + members)) {
        slots *= 2;
    }
    w->mask = slots - 1;
    int namespaces = types + usings + dots + 1;
#define NEW(field, count) (w->field = cbm_arena_calloc(a, ((size_t)(count) + 1) * sizeof(*w->field)))
    bool ok = NEW(files, files) && NEW(file_next, files) && NEW(decls, types) && NEW(decl_qn_next, types) &&
              NEW(members, members) && NEW(usings, usings) && NEW(globals, usings) && NEW(ns_names, namespaces) &&
              NEW(ns_parent, namespaces) && NEW(ns_next, namespaces) && NEW(ns_has_types, namespaces) && NEW(decl_by_name, slots) &&
              NEW(decl_by_qn, slots) && NEW(member_by_key, slots) && NEW(method_by_name, slots) &&
              NEW(ns_by_name, slots) && NEW(file_by_module, slots);
#undef NEW
    if (!ok) {
        return NULL;
    }
    w->ns_names[0] = "";
    w->ns_parent[0] = -1;
    w->ns_count = 1;
    /* In the order of their names: an update hands the files over in another order than a full index, and the first
     * of two equals must stay the first. */
    const CBMLSPDef **order = malloc(((size_t)files + 1) * sizeof(*order));
    if (!order) {
        return NULL;
    }
    int count = 0;
    for (int i = 0; i < def_count; i++) {
        if (is_facts(&defs[i])) {
            order[count++] = &defs[i];
        }
    }
    qsort(order, (size_t)count, sizeof(*order), compare_modules);
    for (int i = 0; i < count; i++) {
        read_facts(w, a, order[i]->qualified_name, order[i]->embedded_types);
    }
    free(order);
    bind_usings(w, a);
    bind_parts(w);
    bind_bases(w, a);
    return w;
}

/* ── looking names up ──────────────────────────────────────────── */

/* A global using holds for the files of its folder and below. */
static bool global_reaches(const CsWorld *w, const CsUsing *u, int file) {
    const char *from = w->files[u->file].module;
    const char *dot = strrchr(from, '.');
    size_t n = dot ? (size_t)(dot - from) + 1 : 0;
    return u->file != file && strncmp(from, w->files[file].module, n) == 0;
}

/* The k-th using a file may see, NULL after the last. */
static const CsUsing *using_at(const CsWorld *w, int file, int k) {
    static const CsUsing none = {.ns = CS_NS_NONE, .decl = -1, .target = ""};
    const CsFile *f = &w->files[file];
    if (k < f->using_count) {
        return &w->usings[f->first_using + k];
    }
    k -= f->using_count;
    if (k >= w->global_count) {
        return NULL;
    }
    const CsUsing *u = &w->usings[w->globals[k]];
    return global_reaches(w, u, file) ? u : &none;
}

int cs_static_using(const CsWorld *w, int file, int *k) {
    const CsUsing *u;
    while (file >= 0 && (u = using_at(w, file, *k)) != NULL) {
        (*k)++;
        if (u->decl >= 0 && !u->alias) {
            return u->decl;
        }
    }
    return -1;
}

const char *cs_library_static(const CsWorld *w, int file) {
    const char *found = NULL;
    const CsUsing *u;
    for (int k = 0; file >= 0 && (u = using_at(w, file, k)) != NULL; k++) {
        if (!u->alias && u->is_static && u->decl < 0) {
            if (found) {
                return NULL;
            }
            const char *dot = strrchr(u->target, '.');
            found = dot ? dot + 1 : u->target;
        }
    }
    return found;
}

/* From the inside out: the members of each enclosing namespace, then what the `using` directives in it open. */
int cs_ns_rank(const CsWorld *w, int file, int from_ns, int ns) {
    int from = from_ns < 0 ? 0 : from_ns;
    int rank = -1;
    int level = 0;
    for (int n = from; n >= 0; n = w->ns_parent[n], level++) {
        if (n == ns) {
            rank = 2 * level;
            break;
        }
    }
    const CsUsing *u;
    for (int k = 0; file >= 0 && (u = using_at(w, file, k)) != NULL; k++) {
        if (u->ns != ns || u->alias) {
            continue;
        }
        level = 0;
        int n = from;
        while (n >= 0 && n != u->scope) {
            n = w->ns_parent[n];
            level++;
        }
        if (n >= 0 && (rank < 0 || 2 * level + 1 < rank)) {
            rank = 2 * level + 1;
        }
    }
    return rank;
}

const CsType *cs_new_type(CBMArena *a, CsKind kind, int decl, CsStr name, const CsType *const *args, int argc) {
    CsType *t = cbm_arena_alloc(a, sizeof(*t));
    if (!t) {
        return &cs_unknown;
    }
    *t = (CsType){.kind = kind, .decl = decl, .name = name, .args = args, .argc = args ? argc : 0};
    return t;
}

const CsType *cs_external(CBMArena *a, const char *name, const CsType *arg) {
    const CsType **args = arg ? cbm_arena_alloc(a, sizeof(*args)) : NULL;
    if (args) {
        args[0] = arg;
    }
    return cs_new_type(a, CS_EXTERNAL, -1, cs_str(name), args, args ? 1 : 0);
}

int cs_item_index(const char *list, CsStr name) {
    int i = 0;
    for (const char *p = list; p && *p; i++) {
        const char *end = strchr(p, ',');
        int len = end ? (int)(end - p) : (int)strlen(p);
        if (len == name.n && memcmp(p, name.s, (size_t)len) == 0) {
            return i;
        }
        p += len + (end != NULL);
    }
    return -1;
}

const CsType *cs_substitute(CBMArena *a, const CsType *t, const char *tparams, const CsType *const *args, int argc) {
    if (!t || argc == 0 || !tparams || !tparams[0]) {
        return t;
    }
    if (t->kind == CS_PARAM) {
        int i = cs_item_index(tparams, t->name);
        return i >= 0 && i < argc && args[i] ? args[i] : t;
    }
    const CsType **list = NULL;
    for (int i = 0; i < t->argc; i++) {
        const CsType *arg = cs_substitute(a, t->args[i], tparams, args, argc);
        if (arg != t->args[i] && !list) {
            list = cbm_arena_alloc(a, (size_t)t->argc * sizeof(*list));
            if (!list) {
                return t;
            }
            memcpy(list, t->args, (size_t)t->argc * sizeof(*list));
        }
        if (list) {
            list[i] = arg;
        }
    }
    if (!list) {
        return t;
    }
    CsType *made = cbm_arena_alloc(a, sizeof(*made));
    if (!made) {
        return t;
    }
    *made = *t;
    made->args = list;
    return made;
}

/* A type nested in `decl`, in another part of it or in one of its bases. */
static int nested_type(const CsWorld *w, int decl, CsStr name, int arity, int depth) {
    enum { MAX_BASES = 12 };
    if (depth > MAX_BASES) {
        return -1;
    }
    bool declared = false;
    for (int i = first_decl(w, name); i >= 0; i = next_decl(w, i, name)) {
        if (w->decls[i].arity != arity || w->decls[i].outer < 0) {
            continue;
        }
        declared = true;
        int part = decl;
        do {
            if (w->decls[i].outer == part) {
                return i;
            }
            part = w->decls[part].next_part;
        } while (part != decl);
    }
    if (!declared) {
        return -1;
    }
    int part = decl;
    do {
        const CsDecl *d = &w->decls[part];
        for (int b = 0; b < d->base_count; b++) {
            if (d->bases[b]->kind == CS_PROJECT && d->bases[b]->decl != decl) {
                int found = nested_type(w, d->bases[b]->decl, name, arity, depth + 1);
                if (found >= 0) {
                    return found;
                }
            }
        }
        part = d->next_part;
    } while (part != decl);
    return -1;
}

/* The top-level type `name` in a namespace the place sees, the nearest file first among equals. */
static int visible_type(const CsWorld *w, const CsPlace *at, CsStr name, int arity) {
    int best = -1;
    int best_rank = 0;
    int best_near = 0;
    int lost = -1;
    int lost_count = 0;
    const char *here = at->file >= 0 ? w->files[at->file].module : "";
    for (int i = first_decl(w, name); i >= 0; i = next_decl(w, i, name)) {
        const CsDecl *d = &w->decls[i];
        if (d->arity != arity || d->outer >= 0) {
            continue;
        }
        if (d->ns == CS_NS_UNKNOWN) {
            lost = i;
            lost_count++;
            continue;
        }
        int rank = cs_ns_rank(w, at->file, at->ns, d->ns);
        if (rank < 0) {
            continue;
        }
        /* A type whose namespace is a guess gives way; then the nearer file; then the first. */
        int near = cs_nearness(here, w->files[d->file].module) - (d->recovered ? 1000 : 0);
        if (best < 0 || rank < best_rank || (rank == best_rank && near >= best_near)) {
            best = i;
            best_rank = rank;
            best_near = near;
        }
    }
    return best >= 0 ? best : lost_count == 1 ? lost : -1;
}

/* A type of a namespace given in full. */
static int type_in_ns(const CsWorld *w, const CsPlace *at, int ns, CsStr name, int arity) {
    int best = -1;
    int best_near = -1000;
    for (int i = first_decl(w, name); i >= 0; i = next_decl(w, i, name)) {
        const CsDecl *d = &w->decls[i];
        if (d->arity != arity || d->ns != ns) {
            continue;
        }
        int near = at->file >= 0 ? cs_nearness(w->files[at->file].module, w->files[d->file].module) : 0;
        near -= d->recovered ? 1000 : 0;
        if (near >= best_near) {
            best = i;
            best_near = near;
        }
    }
    return best;
}

int cs_ns_at(const CsWorld *w, const CsPlace *at, CsStr name) {
    for (int n = at->ns; n > 0; n = w->ns_parent[n]) {
        char full[512];
        int len = snprintf(full, sizeof(full), "%s.%.*s", w->ns_names[n], name.n, name.s);
        if (len > 0 && len < (int)sizeof(full)) {
            int found = cs_ns_find(w, (CsStr){full, len});
            if (found >= 0) {
                return found;
            }
        }
    }
    return cs_ns_find(w, name);
}

bool cs_ns_hides(const CsWorld *w, const CsPlace *at, CsStr name, int decl) {
    int rank = w->decls[decl].outer >= 0 ? 0 : cs_ns_rank(w, at->file, at->ns, w->decls[decl].ns);
    for (int n = at->ns < 0 ? 0 : at->ns; n >= 0 && rank > 0; n = w->ns_parent[n], rank -= 2) {
        char full[512];
        int len = snprintf(full, sizeof(full), "%s%s%.*s", w->ns_names[n], n > 0 ? "." : "", name.n, name.s);
        int found = len > 0 && len < (int)sizeof(full) ? cs_ns_find(w, (CsStr){full, len}) : CS_NS_NONE;
        if (found >= 0 && w->ns_has_types[found]) {
            return true;
        }
    }
    return false;
}

static const CsType *limit_of(const CsWorld *w, CBMArena *a, const CsPlace *at, const char *limits, CsStr name) {
    for (const char *p = limits; *p;) {
        const char *end = strchr(p, ';');
        int len = end ? (int)(end - p) : (int)strlen(p);
        if (len > name.n && p[name.n] == ':' && memcmp(p, name.s, (size_t)name.n) == 0) {
            /* Outside the place's own parameters: a constraint may name another parameter. */
            CsPlace outside = {.file = at->file, .ns = at->ns, .decl = -1};
            return cs_type_of_text(w, a, &outside, (CsStr){p + name.n + 1, len - name.n - 1});
        }
        p += len + (end != NULL);
    }
    return NULL;
}

static const CsType *type_param(const CsWorld *w, CBMArena *a, const CsPlace *at, CsStr name) {
    const char *limits = NULL;
    if (at->member && cs_item_index(at->member->tparams, name) >= 0) {
        limits = at->member->limits;
    }
    for (int d = at->decl; d >= 0 && !limits; d = w->decls[d].outer) {
        if (cs_item_index(w->decls[d].tparams, name) >= 0) {
            limits = w->decls[d].limits;
        }
    }
    if (!limits) {
        return NULL;
    }
    const CsType *limit = limit_of(w, a, at, limits, name);
    const CsType **args = limit ? cbm_arena_alloc(a, sizeof(*args)) : NULL;
    if (args) {
        args[0] = limit;
    }
    return cs_new_type(a, CS_PARAM, -1, name, args, args ? 1 : 0);
}

static const CsType *project(const CsWorld *w, CBMArena *a, int decl, const CsType *const *args, int argc) {
    return cs_new_type(a, CS_PROJECT, decl, cs_str(w->decls[decl].name), args, argc);
}

/* A simple name: NULL when no type of the project has it here. */
static const CsType *simple_type(const CsWorld *w, CBMArena *a, const CsPlace *at, CsStr name,
                                 const CsType *const *args, int argc) {
    for (int d = at->decl; d >= 0; d = w->decls[d].outer) {
        if (w->decls[d].arity == argc && cs_str_eq(name, w->decls[d].name)) {
            return project(w, a, d, args, argc);
        }
        int found = nested_type(w, d, name, argc, 0);
        if (found >= 0) {
            return project(w, a, found, args, argc);
        }
    }
    const CsUsing *u;
    for (int k = 0; argc == 0 && at->file >= 0 && (u = using_at(w, at->file, k)) != NULL; k++) {
        if (u->alias && cs_str_eq(name, u->alias) && !cs_str_eq(name, u->target)) {
            CsStr target = cs_str(u->target);
            /* The target is a full name: it sees no other `using`, itself least of all. */
            CsPlace top = {.file = -1, .ns = 0, .decl = -1};
            return strchr(u->target, '.') || strchr(u->target, '<') || strchr(u->target, '(')
                       ? cs_type_of_text(w, a, &top, target)
                       : NULL;
        }
    }
    int found = visible_type(w, at, name, argc);
    for (int k = 0, decl; found < 0 && (decl = cs_static_using(w, at->file, &k)) >= 0;) {
        found = nested_type(w, decl, name, argc, 0);
    }
    return found >= 0 ? project(w, a, found, args, argc) : NULL;
}

/* A reader of type texts. */
typedef struct {
    const CsWorld *w;
    CBMArena *a;
    const CsPlace *at;
    const char *p, *end;
    int depth;
} TypeText;

static void skip_space(TypeText *r) {
    while (r->p < r->end && (unsigned char)*r->p <= ' ') {
        r->p++;
    }
}

static bool word_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '@' ||
           (unsigned char)c >= 128;
}

static CsStr read_word(TypeText *r) {
    skip_space(r);
    const char *from = r->p;
    while (r->p < r->end && word_char(*r->p)) {
        r->p++;
    }
    return (CsStr){from, (int)(r->p - from)};
}

static const CsType *read_type_text(TypeText *r);

enum { MAX_ARGS = 24, MAX_TYPE_DEPTH = 24 };

static const CsType *const *keep_types(CBMArena *a, const CsType **list, int n) {
    const CsType **kept = n > 0 ? cbm_arena_alloc(a, (size_t)n * sizeof(*kept)) : NULL;
    if (kept) {
        memcpy(kept, list, (size_t)n * sizeof(*kept));
    }
    return kept;
}

/* `<A, B>` after a name; also `<,>`, whose arguments are unknown. */
static int read_type_args(TypeText *r, const CsType *const **out) {
    const CsType *list[MAX_ARGS];
    int n = 0;
    *out = NULL;
    skip_space(r);
    if (r->p >= r->end || *r->p != '<') {
        return 0;
    }
    r->p++;
    while (r->p < r->end) {
        skip_space(r);
        const CsType *t = &cs_unknown;
        if (r->p < r->end && *r->p != ',' && *r->p != '>') {
            t = read_type_text(r);
        }
        if (n < MAX_ARGS) {
            list[n++] = t;
        }
        while (r->p < r->end && *r->p != ',' && *r->p != '>') {
            r->p++;
        }
        if (r->p >= r->end || *r->p++ == '>') {
            break;
        }
    }
    *out = keep_types(r->a, list, n);
    return *out ? n : 0;
}

static const CsType *read_tuple(TypeText *r) {
    const CsType *list[MAX_ARGS];
    CsStr names[MAX_ARGS];
    int n = 0;
    r->p++;
    while (r->p < r->end && *r->p != ')') {
        const CsType *t = read_type_text(r);
        CsStr name = read_word(r);
        if (n < MAX_ARGS) {
            list[n] = t;
            names[n++] = name;
        }
        while (r->p < r->end && *r->p != ',' && *r->p != ')') {
            r->p++;
        }
        if (r->p < r->end && *r->p == ',') {
            r->p++;
        }
    }
    r->p += r->p < r->end;
    return cs_tuple(r->a, list, names, n);
}

const CsType *cs_tuple(CBMArena *a, const CsType **types, const CsStr *names, int n) {
    CsType *t = cbm_arena_alloc(a, sizeof(*t));
    CsStr *kept = n > 0 ? cbm_arena_alloc(a, (size_t)n * sizeof(*kept)) : NULL;
    if (!t || !kept) {
        return &cs_unknown;
    }
    memcpy(kept, names, (size_t)n * sizeof(*kept));
    *t = (CsType){.kind = CS_TUPLE, .decl = -1, .name = {"", 0}, .args = keep_types(a, types, n), .names = kept};
    t->argc = t->args ? n : 0;
    return t;
}

/* The last part of a dotted name and its type arguments. */
typedef struct {
    CsStr word;
    const CsType *const *args;
    int argc;
} NamePart;

/* The dotted name at r->p. NULL when it is no type of the project. */
static const CsType *read_name(TypeText *r, NamePart *last) {
    const CsType *t = NULL;
    const char *from = r->p;
    int ns = CS_NS_NONE;
    bool first = true;
    bool full = false; /* after `global::` */
    for (;;) {
        CsStr word = read_word(r);
        skip_space(r);
        if (first && r->p + 1 < r->end && r->p[0] == ':' && r->p[1] == ':') {
            r->p += 2;
            skip_space(r);
            from = r->p;
            full = true;
            continue;
        }
        *last = (NamePart){.word = word};
        last->argc = read_type_args(r, &last->args);
        if (word.n == 0) {
            return NULL;
        }
        if (t) {
            int found = t->kind == CS_PROJECT ? nested_type(r->w, t->decl, word, last->argc, 0) : -1;
            t = found >= 0 ? project(r->w, r->a, found, last->args, last->argc) : NULL;
            ns = CS_NS_NONE;
        } else {
            if (first && !full) {
                t = last->argc == 0 ? type_param(r->w, r->a, r->at, word) : NULL;
                t = t ? t : simple_type(r->w, r->a, r->at, word, last->args, last->argc);
                if (t && t->kind == CS_PROJECT && r->p < r->end && *r->p == '.' &&
                    cs_ns_hides(r->w, r->at, word, t->decl)) {
                    t = NULL;
                }
            } else if (first || ns >= 0) {
                int found = type_in_ns(r->w, r->at, first ? 0 : ns, word, last->argc);
                t = found >= 0 ? project(r->w, r->a, found, last->args, last->argc) : NULL;
            }
            CsStr dotted = {from, (int)(word.s + word.n - from)};
            ns = t ? CS_NS_NONE : full ? cs_ns_find(r->w, dotted) : cs_ns_at(r->w, r->at, dotted);
        }
        first = false;
        skip_space(r);
        if (r->p >= r->end || *r->p != '.') {
            return t;
        }
        r->p++;
    }
}

static bool skip_word(TypeText *r, const char *word) {
    size_t n = strlen(word);
    if ((size_t)(r->end - r->p) > n && memcmp(r->p, word, n) == 0 && !word_char(r->p[n])) {
        r->p += n;
        skip_space(r);
        return true;
    }
    return false;
}

static const CsType *read_named(TypeText *r) {
    const char *from = r->p;
    CsStr word = read_word(r);
    if (cs_str_eq(word, "dynamic")) {
        return &cs_unknown; /* any type, bound at run time */
    }
    const char *keyword = cs_net_keyword(word);
    if (keyword) {
        return cs_external(r->a, keyword, NULL);
    }
    if (cs_str_eq(word, "var") || word.n == 0) {
        return &cs_unknown;
    }
    r->p = from;
    NamePart last;
    const CsType *t = read_name(r, &last);
    if (t) {
        return t;
    }
    return last.word.n > 0 ? cs_new_type(r->a, CS_EXTERNAL, -1, last.word, last.args, last.argc) : &cs_unknown;
}

static const CsType *read_type_text(TypeText *r) {
    if (r->depth > MAX_TYPE_DEPTH) {
        r->p = r->end;
        return &cs_unknown;
    }
    r->depth++;
    skip_space(r);
    while (skip_word(r, "ref") || skip_word(r, "readonly") || skip_word(r, "scoped") || skip_word(r, "in") ||
           skip_word(r, "out")) {
    }
    const CsType *t = r->p < r->end && *r->p == '(' ? read_tuple(r) : read_named(r);
    /* Nullable<T> is T here; arrays; pointers. */
    for (;;) {
        skip_space(r);
        if (r->p < r->end && (*r->p == '?' || *r->p == '*')) {
            r->p++;
        } else if (r->p < r->end && *r->p == '[') {
            while (r->p < r->end && *r->p != ']') {
                r->p++;
            }
            r->p += r->p < r->end;
            t = cs_external(r->a, "Array", t);
        } else {
            break;
        }
    }
    if (t->kind == CS_EXTERNAL && t->argc == 1 && cs_str_eq(t->name, "Nullable")) {
        t = t->args[0];
    }
    r->depth--;
    return t;
}

const CsType *cs_type_of_text(const CsWorld *w, CBMArena *a, const CsPlace *at, CsStr text) {
    TypeText r = {.w = w, .a = a, .at = at, .p = text.s, .end = text.s + text.n};
    return text.n > 0 ? read_type_text(&r) : &cs_unknown;
}

const CsType *cs_project_type(const CsWorld *w, CBMArena *a, const CsPlace *at, CsStr text) {
    TypeText r = {.w = w, .a = a, .at = at, .p = text.s, .end = text.s + text.n};
    NamePart last;
    const CsType *t = text.n > 0 ? read_name(&r, &last) : NULL;
    return t && t->kind == CS_PROJECT ? t : NULL;
}

CsPlace cs_place_of_member(const CsWorld *w, const CsMember *m) {
    CsPlace at = {.file = w->decls[m->decl].file, .decl = m->decl, .member = m};
    for (int d = m->decl; d >= 0; d = w->decls[d].outer) {
        at.ns = w->decls[d].ns;
    }
    return at;
}

/* ── parameters ────────────────────────────────────────────────── */

static CsStr skip_attributes(CsStr text) {
    while (text.n > 0 && text.s[0] == '[') {
        int depth = 0;
        int i = 0;
        for (; i < text.n; i++) {
            depth += (text.s[i] == '[') - (text.s[i] == ']');
            if (depth == 0) {
                break;
            }
        }
        int skip = i < text.n ? i + 1 : text.n;
        text = trimmed((CsStr){text.s + skip, text.n - skip});
    }
    return text;
}

static void read_param(CsStr text, CsParam *out) {
    memset(out, 0, sizeof(*out));
    text = skip_attributes(trimmed(text));
    int depth = 0;
    for (int i = 0; i < text.n; i++) {
        char c = text.s[i];
        depth += (c == '<' || c == '(' || c == '[') - (c == '>' || c == ')' || c == ']');
        if (c == '=' && depth == 0) {
            out->optional = true;
            text = trimmed((CsStr){text.s, i});
            break;
        }
    }
    for (;;) {
        int n = 0;
        while (n < text.n && word_char(text.s[n])) {
            n++;
        }
        CsStr word = {text.s, n};
        bool is_this = cs_str_eq(word, "this");
        bool is_params = cs_str_eq(word, "params");
        bool by_ref = cs_str_eq(word, "out") || cs_str_eq(word, "ref");
        if (n == 0 || (!is_this && !is_params && !by_ref && !cs_str_eq(word, "in") && !cs_str_eq(word, "scoped") &&
                       !cs_str_eq(word, "readonly"))) {
            break;
        }
        out->is_this |= is_this;
        out->is_params |= is_params;
        out->is_out |= by_ref;
        text = trimmed((CsStr){text.s + n, text.n - n});
    }
    int name = text.n;
    while (name > 0 && word_char(text.s[name - 1])) {
        name--;
    }
    out->name = (CsStr){text.s + name, text.n - name};
    out->type = trimmed((CsStr){text.s, name});
}

int cs_params(const char *text, CsParam *out) {
    int n = 0;
    if (!text || text[0] != '(') {
        return 0;
    }
    const char *from = text + 1;
    int depth = 0;
    char quote = 0;
    for (const char *p = from; *p; p++) {
        if (quote) {
            if (*p == '\\' && p[1]) {
                p++;
            } else if (*p == quote) {
                quote = 0;
            }
        } else if (*p == '"' || *p == '\'') {
            quote = *p;
        } else if (depth == 0 && (*p == ',' || *p == ')')) {
            CsStr part = trimmed((CsStr){from, (int)(p - from)});
            if (part.n > 0 && n < CS_MAX_PARAMS) {
                read_param(part, &out[n++]);
            }
            if (*p == ')') {
                break;
            }
            from = p + 1;
        } else {
            depth += (*p == '(' || *p == '<' || *p == '[' || *p == '{') -
                     (*p == ')' || *p == '>' || *p == ']' || *p == '}');
        }
    }
    return n;
}
