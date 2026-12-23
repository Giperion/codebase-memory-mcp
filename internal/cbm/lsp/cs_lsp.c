/*
 * cs_lsp.c — finds the target of every C# call.
 *
 * One walk over the syntax tree of a file: each expression is visited once, yields its type, and the calls in it
 * are reported on the way. Names are looked up in the world of the whole project (cs_world.h) in the order the
 * language prescribes. There are four answers for a call:
 *   - a method of the project: the strategies cs_*;
 *   - a method of a library: "cs_external", which never becomes an edge;
 *   - the type of the receiver is unknown, and one method of the project fits by its name: "unique_name", a guess;
 *   - nothing fits for sure: "lsp_unresolved", so that an answer about that name can say it is incomplete.
 */
#include "cs_lsp.h"
#include "cs_world.h"
#include "../helpers.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const TSLanguage *tree_sitter_c_sharp(void);

/* ── kinds of nodes and fields as numbers ──────────────────────── */

#define CS_KINDS(X)                                                                                                    \
    X(identifier) X(generic_name) X(qualified_name) X(alias_qualified_name) X(predefined_type) X(type_argument_list)   \
    X(this) X(base) X(invocation_expression) X(member_access_expression) X(conditional_access_expression)              \
    X(member_binding_expression) X(element_binding_expression) X(element_access_expression)                            \
    X(object_creation_expression) X(implicit_object_creation_expression) X(array_creation_expression)                  \
    X(implicit_array_creation_expression) X(anonymous_object_creation_expression) X(initializer_expression)            \
    X(string_literal) X(verbatim_string_literal) X(raw_string_literal) X(interpolated_string_expression)               \
    X(character_literal) X(integer_literal) X(real_literal) X(boolean_literal) X(parenthesized_expression)             \
    X(cast_expression) X(as_expression) X(is_expression) X(is_pattern_expression) X(await_expression)                  \
    X(binary_expression) X(prefix_unary_expression) X(postfix_unary_expression) X(assignment_expression)               \
    X(conditional_expression) X(switch_expression) X(switch_expression_arm) X(tuple_expression) X(lambda_expression)   \
    X(anonymous_method_expression) X(typeof_expression) X(default_expression) X(checked_expression)                    \
    X(ref_expression) X(with_expression) X(with_initializer) X(declaration_expression) X(collection_expression)        \
    X(query_expression) X(from_clause) X(let_clause) X(join_clause) X(join_into_clause) X(select_clause)               \
    X(group_clause) X(argument) X(argument_list) X(bracketed_argument_list) X(throw_expression) X(block)               \
    X(arrow_expression_clause) X(local_declaration_statement) X(variable_declaration) X(variable_declarator)           \
    X(foreach_statement) X(for_statement) X(using_statement) X(return_statement) X(yield_statement)                    \
    X(local_function_statement) X(catch_clause) X(catch_declaration) X(switch_statement) X(switch_section)             \
    X(if_statement) X(while_statement) X(do_statement) X(declaration_pattern) X(recursive_pattern) X(var_pattern)      \
    X(subpattern) X(type_pattern) X(constant_pattern) X(parenthesized_variable_designation) X(tuple_pattern)           \
    X(implicit_type) X(ref_type) X(implicit_parameter) X(parameter_list) X(parameter) X(attribute_list) X(comment)     \
    X(namespace_declaration) X(file_scoped_namespace_declaration) X(using_directive) X(class_declaration)              \
    X(struct_declaration) X(record_declaration) X(interface_declaration) X(enum_declaration)                           \
    X(delegate_declaration) X(method_declaration) X(constructor_declaration) X(destructor_declaration)                 \
    X(operator_declaration) X(conversion_operator_declaration) X(indexer_declaration) X(property_declaration)          \
    X(event_declaration) X(field_declaration) X(event_field_declaration) X(constructor_initializer) X(modifier)        \
    X(type_parameter_list) X(base_list) X(primary_constructor_base_type) X(declaration_list) X(accessor_list)          \
    X(accessor_declaration) X(global_statement) X(async) X(out)

enum {
    K_other,
#define X(k) K_##k,
    CS_KINDS(X)
#undef X
        K_count
};

#define CS_FIELDS(X)                                                                                                   \
    X(name) X(expression) X(function) X(arguments) X(type) X(left) X(right) X(body) X(condition) X(consequence)        \
    X(alternative) X(parameters) X(value) X(initializer) X(pattern) X(returns)

enum {
    F_none,
#define X(f) F_##f,
    CS_FIELDS(X)
#undef X
};

enum { MAX_SYMBOLS = 1024, MAX_FIELD_IDS = 64 };
static uint8_t g_kind[MAX_SYMBOLS];
static uint8_t g_field[MAX_FIELD_IDS];
static atomic_bool g_tables_ready;

/* Several threads may fill the tables at once: they write the same values. */
static void fill_tables(void) {
    if (atomic_load_explicit(&g_tables_ready, memory_order_acquire)) {
        return;
    }
    static const char *const kinds[] = {
#define X(k) #k,
        CS_KINDS(X)
#undef X
    };
    static const char *const fields[] = {
#define X(f) #f,
        CS_FIELDS(X)
#undef X
    };
    const TSLanguage *lang = tree_sitter_c_sharp();
    uint32_t symbols = ts_language_symbol_count(lang);
    for (uint32_t s = 0; s < symbols && s < MAX_SYMBOLS; s++) {
        const char *name = ts_language_symbol_name(lang, (TSSymbol)s);
        for (size_t k = 0; name && k < sizeof(kinds) / sizeof(kinds[0]); k++) {
            if (strcmp(name, kinds[k]) == 0) {
                g_kind[s] = (uint8_t)(k + 1);
            }
        }
    }
    for (size_t f = 0; f < sizeof(fields) / sizeof(fields[0]); f++) {
        TSFieldId id = ts_language_field_id_for_name(lang, fields[f], (uint32_t)strlen(fields[f]));
        if (id < MAX_FIELD_IDS) {
            g_field[id] = (uint8_t)(f + 1);
        }
    }
    atomic_store_explicit(&g_tables_ready, true, memory_order_release);
}

static int kind_of(TSNode n) {
    TSSymbol s = ts_node_symbol(n);
    return s < MAX_SYMBOLS ? g_kind[s] : K_other;
}

/* ── the walk ──────────────────────────────────────────────────── */

typedef struct {
    TSNode n;
    uint8_t kind;
    uint8_t field;
    bool named;
} Kid;

typedef struct {
    CsStr name;
    const CsType *type;
    const char *target; /* the one method a delegate variable holds */
    int branch;         /* how many conditional statements surrounded the declaration */
    bool function;      /* a local function; type is what it returns */
} Local;

/* What an expression denotes. */
typedef enum { IS_VALUE, IS_TYPE, IS_NAMESPACE, IS_METHODS } Form;

typedef struct {
    const CsType *t;
    Form form;
    int ns;
    int member;          /* IS_METHODS: one of them */
    const CsType *owner; /* the type that declares it, with its arguments */
} Value;

/* A call site of the extractor, by its bytes. */
typedef struct {
    uint32_t start, end;
    const char *caller;
} Site;

enum { MAX_ARGS_SEEN = 32, MAX_TYPE_ARGS = 8 };

typedef struct {
    int count; /* as written */
    int seen;
    const CsType *types[MAX_ARGS_SEEN];
    TSNode nodes[MAX_ARGS_SEEN];
    uint8_t late[MAX_ARGS_SEEN]; /* kind of an argument that needs its parameter's type first, else 0 */
    int variable[MAX_ARGS_SEEN]; /* local declared by `out var x`, -1 */
    const CsType *const *targs;
    int targ_count;
} Args;

typedef struct {
    CBMArena *a;
    const char *src;
    const CsWorld *w;
    CsPlace at;
    const CsType *self;
    const char *module;
    const char *caller;

    CBMResolvedCallArray *out;
    CBMCallArray *synthetic;
    Site *sites;
    unsigned site_mask;

    Kid *kids;
    int kid_count, kid_cap;
    Local *locals;
    int local_count, local_cap;
    const CsType **returned;    /* where a lambda's return statements put their type */
    const CsType *return_type;  /* target of `return new(...)` */
    struct {
        int member;
        const CsType *type;
    } *memo; /* declared types of members, a hash table; member + 1, 0 is free */
    unsigned memo_mask, memo_used;
    int branch;
    int depth;
} Walk;

enum { MAX_DEPTH = 1200 };

static Value visit(Walk *w, TSNode n);
static Value visit_for(Walk *w, TSNode n, const CsType *target);
static Value visit_lambda(Walk *w, TSNode n, const CsType *const *params, int count);
static const CsType *item_of(Walk *w, const CsType *t);

static const Value k_nothing = {.t = &cs_unknown, .form = IS_VALUE, .ns = -1, .member = -1};

static Value value_of(const CsType *t) {
    return (Value){.t = t ? t : &cs_unknown, .form = IS_VALUE, .ns = -1, .member = -1};
}

static Value type_value(const CsType *t) {
    return (Value){.t = t, .form = IS_TYPE, .ns = -1, .member = -1};
}

static CsStr text_of(Walk *w, TSNode n) {
    uint32_t from = ts_node_start_byte(n);
    return (CsStr){w->src + from, (int)(ts_node_end_byte(n) - from)};
}

static const char *kept(Walk *w, CsStr s) {
    const char *text = cbm_arena_strndup(w->a, s.s, (size_t)s.n);
    return text ? text : "";
}

/* Push the children of a node; the caller resets kid_count when it is done with them. */
static int push_kids(Walk *w, TSNode n, int *count) {
    int base = w->kid_count;
    TSTreeCursor cur = ts_tree_cursor_new(n);
    for (bool more = ts_tree_cursor_goto_first_child(&cur); more; more = ts_tree_cursor_goto_next_sibling(&cur)) {
        if (w->kid_count == w->kid_cap) {
            int cap = w->kid_cap ? w->kid_cap * 2 : 1024;
            Kid *grown = realloc(w->kids, (size_t)cap * sizeof(*grown));
            if (!grown) {
                break;
            }
            w->kids = grown;
            w->kid_cap = cap;
        }
        TSNode c = ts_tree_cursor_current_node(&cur);
        if (ts_node_is_extra(c)) {
            continue;
        }
        TSFieldId f = ts_tree_cursor_current_field_id(&cur);
        w->kids[w->kid_count++] = (Kid){.n = c,
                                        .kind = (uint8_t)kind_of(c),
                                        .field = f < MAX_FIELD_IDS ? g_field[f] : F_none,
                                        .named = ts_node_is_named(c)};
    }
    ts_tree_cursor_delete(&cur);
    *count = w->kid_count - base;
    return base;
}

static TSNode kid_in_field(Walk *w, int base, int count, int field) {
    for (int i = base; i < base + count; i++) {
        if (w->kids[i].field == field) {
            return w->kids[i].n;
        }
    }
    return (TSNode){0};
}

static TSNode kid_of_kind(Walk *w, int base, int count, int kind) {
    for (int i = base; i < base + count; i++) {
        if (w->kids[i].kind == kind) {
            return w->kids[i].n;
        }
    }
    return (TSNode){0};
}

static TSNode child_in_field(Walk *w, TSNode n, int field) {
    int count;
    int base = push_kids(w, n, &count);
    TSNode found = kid_in_field(w, base, count, field);
    w->kid_count = base;
    return found;
}

static TSNode child_of(Walk *w, TSNode n, int kind) {
    int count;
    int base = push_kids(w, n, &count);
    TSNode found = kid_of_kind(w, base, count, kind);
    w->kid_count = base;
    return found;
}

static const CsType *type_at(Walk *w, TSNode n) {
    return ts_node_is_null(n) ? &cs_unknown : cs_type_of_text(w->w, w->a, &w->at, text_of(w, n));
}

/* ── local variables ───────────────────────────────────────────── */

static int declare(Walk *w, CsStr name, const CsType *type) {
    if (w->local_count == w->local_cap) {
        int cap = w->local_cap ? w->local_cap * 2 : 128;
        Local *grown = realloc(w->locals, (size_t)cap * sizeof(*grown));
        if (!grown) {
            return -1;
        }
        w->locals = grown;
        w->local_cap = cap;
    }
    w->locals[w->local_count] = (Local){.name = name, .type = type ? type : &cs_unknown, .branch = w->branch};
    return w->local_count++;
}

static Local *find_local(Walk *w, CsStr name) {
    for (int i = w->local_count - 1; i >= 0; i--) {
        CsStr l = w->locals[i].name;
        if (l.n == name.n && memcmp(l.s, name.s, (size_t)name.n) == 0) {
            return &w->locals[i];
        }
    }
    return NULL;
}

/* ── reporting ─────────────────────────────────────────────────── */

static unsigned site_slot(const Walk *w, uint32_t start, uint32_t end) {
    unsigned h = start * 2654435761u ^ end * 40503u;
    return (h ^ (h >> 15)) & w->site_mask;
}

/* The caller the extractor recorded for the site, NULL when it recorded none. */
static const char *caller_at(const Walk *w, uint32_t start, uint32_t end) {
    for (unsigned i = site_slot(w, start, end); w->sites && w->sites[i].caller; i = (i + 1) & w->site_mask) {
        if (w->sites[i].start == start && w->sites[i].end == end) {
            return w->sites[i].caller;
        }
    }
    return NULL;
}

static void index_site(Walk *w, uint32_t start, uint32_t end, const char *caller) {
    if (end <= start || !caller) {
        return;
    }
    unsigned i = site_slot(w, start, end);
    while (w->sites[i].caller) {
        i = (i + 1) & w->site_mask;
    }
    w->sites[i] = (Site){start, end, caller};
}

static void index_sites(Walk *w, const CBMCallArray *calls, const CBMUsageArray *usages) {
    unsigned count = 0;
    for (int i = 0; usages && i < usages->count; i++) {
        count += usages->items[i].may_be_call_reference;
    }
    count += calls ? (unsigned)calls->count : 0;
    unsigned slots = 16;
    while (slots < count * 2) {
        slots *= 2;
    }
    w->site_mask = slots - 1;
    w->sites = cbm_arena_calloc(w->a, slots * sizeof(*w->sites));
    if (!w->sites) {
        return;
    }
    for (int i = 0; calls && i < calls->count; i++) {
        const CBMCall *c = &calls->items[i];
        index_site(w, c->site_start_byte, c->site_end_byte, c->enclosing_func_qn);
    }
    for (int i = 0; usages && i < usages->count; i++) {
        const CBMUsage *u = &usages->items[i];
        if (u->may_be_call_reference) {
            index_site(w, u->site_start_byte, u->site_end_byte, u->enclosing_func_qn);
        }
    }
}

static void report_kind(Walk *w, TSNode site, const char *target, const char *strategy, float confidence,
                        const char *reason, CBMResolvedKind kind) {
    if (!target || !target[0]) {
        return;
    }
    uint32_t start = ts_node_start_byte(site);
    uint32_t end = ts_node_end_byte(site);
    const char *caller = caller_at(w, start, end);
    CBMResolvedCall rc = {.caller_qn = caller ? caller : w->caller,
                          .callee_qn = target,
                          .strategy = strategy,
                          .confidence = confidence,
                          .reason = reason,
                          .kind = kind,
                          .site_start_byte = start,
                          .site_end_byte = end};
    cbm_resolvedcall_push(w->out, w->a, rc);
}

/* A call the extractor has no record of: `new(...)`, `: base(...)`, `a?.F()`, `F<T>()`. */
static void add_carrier(Walk *w, TSNode site, const char *name) {
    uint32_t start = ts_node_start_byte(site);
    uint32_t end = ts_node_end_byte(site);
    if (!w->synthetic || caller_at(w, start, end)) {
        return;
    }
    CBMCall call = {.callee_name = name,
                    .enclosing_func_qn = w->caller,
                    .start_line = (int)ts_node_start_point(site).row + 1,
                    .site_start_byte = start,
                    .site_end_byte = end,
                    .requires_lsp_resolution = true};
    cbm_calls_push(w->synthetic, w->a, call);
}

static void report(Walk *w, TSNode site, const char *target, const char *strategy, float confidence,
                   const char *reason) {
    bool in_project = confidence > 0.0f && strcmp(strategy, "cs_external") != 0;
    if (in_project && target) {
        const char *leaf = strrchr(target, '.');
        add_carrier(w, site, reason ? reason : leaf ? leaf + 1 : target);
    }
    report_kind(w, site, target, strategy, confidence, reason, CBM_RESOLVED_INVOCATION);
}

static const char *member_qn(Walk *w, int member) {
    const CsMember *m = &w->w->members[member];
    const char *qn = cbm_arena_sprintf(w->a, "%s.%s", w->w->decls[m->decl].qn, m->name);
    return qn ? qn : "";
}

/* ── types of members ──────────────────────────────────────────── */

static unsigned memo_slot(const Walk *w, int member) {
    unsigned i = ((unsigned)member * 2654435761u >> 7) & w->memo_mask;
    while (w->memo[i].member && w->memo[i].member != member + 1) {
        i = (i + 1) & w->memo_mask;
    }
    return i;
}

static bool grow_memo(Walk *w) {
    Walk old = *w;
    unsigned slots = old.memo ? (old.memo_mask + 1) * 2 : 256;
    w->memo = cbm_arena_calloc(w->a, slots * sizeof(*w->memo));
    if (!w->memo) {
        w->memo = old.memo;
        return false;
    }
    w->memo_mask = slots - 1;
    for (unsigned i = 0; old.memo && i <= old.memo_mask; i++) {
        if (old.memo[i].member) {
            w->memo[memo_slot(w, old.memo[i].member - 1)] = old.memo[i];
        }
    }
    return true;
}

/* A member's declared type in terms of its own type parameters. */
static const CsType *declared_type(Walk *w, int member) {
    if (w->memo) {
        unsigned i = memo_slot(w, member);
        if (w->memo[i].member) {
            return w->memo[i].type;
        }
    }
    const CsMember *m = &w->w->members[member];
    CsPlace at = cs_place_of_member(w->w, m);
    const CsType *t = m->type[0] ? cs_type_of_text(w->w, w->a, &at, cs_str(m->type)) : &cs_unknown;
    if ((w->memo && w->memo_used * 2 < w->memo_mask) || grow_memo(w)) {
        unsigned i = memo_slot(w, member);
        w->memo[i].member = member + 1;
        w->memo[i].type = t;
        w->memo_used++;
    }
    return t;
}

static const CsType *with_owner(Walk *w, const CsType *t, const CsType *owner) {
    if (!owner || owner->kind != CS_PROJECT) {
        return t;
    }
    return cs_substitute(w->a, t, w->w->decls[owner->decl].tparams, owner->args, owner->argc);
}

static const CsType *type_in_owner(Walk *w, int member, const CsType *owner) {
    return with_owner(w, declared_type(w, member), owner);
}

/* Types still to look at: a type, then its bases with their arguments filled in. */
enum { MAX_BASES_SEEN = 48 };

typedef struct {
    const CsType *list[MAX_BASES_SEEN];
    int count, next;
} TypeQueue;

static void queue_add(TypeQueue *q, const CsType *t) {
    if (q->count == MAX_BASES_SEEN) {
        return;
    }
    for (int i = 0; i < q->count; i++) {
        if (q->list[i] == t || (t->kind == CS_PROJECT && q->list[i]->kind == CS_PROJECT && q->list[i]->decl == t->decl)) {
            return;
        }
    }
    q->list[q->count++] = t;
}

static void queue_bases(Walk *w, TypeQueue *q, const CsType *t) {
    if (t->kind != CS_PROJECT) {
        return;
    }
    int part = t->decl;
    do {
        const CsDecl *d = &w->w->decls[part];
        for (int i = 0; i < d->base_count; i++) {
            queue_add(q, with_owner(w, d->bases[i], t));
        }
        part = d->next_part;
    } while (part != t->decl);
}

static bool same_decl(const CsWorld *w, int a, int b) {
    int part = a;
    do {
        if (part == b) {
            return true;
        }
        part = w->decls[part].next_part;
    } while (part != a);
    return false;
}

/* The view of `t` as `wanted`, one of its bases or itself: a project type or a library type. NULL: it is not one. */
static const CsType *as_base(Walk *w, const CsType *t, const CsType *wanted) {
    TypeQueue q = {.count = 0};
    queue_add(&q, t);
    while (q.next < q.count) {
        const CsType *b = q.list[q.next++];
        if (b->kind == CS_PROJECT && wanted->kind == CS_PROJECT && same_decl(w->w, b->decl, wanted->decl)) {
            return b;
        }
        if (b->kind == CS_EXTERNAL && wanted->kind == CS_EXTERNAL && cs_net_converts(b->name, wanted->name)) {
            return b;
        }
        queue_bases(w, &q, b);
    }
    return NULL;
}

static const CsType *item_of(Walk *w, const CsType *t) {
    TypeQueue q = {.count = 0};
    queue_add(&q, t);
    while (q.next < q.count) {
        const CsType *b = q.list[q.next++];
        const CsType *item = cs_net_item(w->a, b);
        if (item) {
            return item;
        }
        if (b->kind == CS_PARAM && b->argc) {
            queue_add(&q, b->args[0]);
        }
        queue_bases(w, &q, b);
    }
    return NULL;
}

/* ── choosing a method ─────────────────────────────────────────── */

/* Parameters of the delegate a type is; -1 when it is none. */
static int delegate_shape(Walk *w, const CsType *t, const CsType *params[], int max, const CsType **ret) {
    *ret = NULL;
    if (t->kind == CS_EXTERNAL) {
        const CsType *const *list;
        int n = cs_net_delegate(t, &list, ret);
        if (n < 0 && t->argc == 1 && cs_str_eq(t->name, "Expression")) {
            return delegate_shape(w, t->args[0], params, max, ret);
        }
        for (int i = 0; i < n && i < max; i++) {
            params[i] = list[i];
        }
        return n > max ? max : n;
    }
    if (t->kind != CS_PROJECT || w->w->decls[t->decl].kind != CS_DECL_DELEGATE) {
        return -1;
    }
    int m = cs_first_member(w->w, t->decl, cs_str("Invoke"));
    if (m < 0) {
        return -1;
    }
    CsParam list[CS_MAX_PARAMS];
    int n = cs_params(w->w->members[m].params, list);
    CsPlace at = cs_place_of_member(w->w, &w->w->members[m]);
    for (int i = 0; i < n && i < max; i++) {
        params[i] = with_owner(w, cs_type_of_text(w->w, w->a, &at, list[i].type), t);
    }
    *ret = type_in_owner(w, m, t);
    return n > max ? max : n;
}

static bool is_delegate(Walk *w, const CsType *t) {
    const CsType *params[MAX_TYPE_ARGS * 2];
    const CsType *ret;
    return delegate_shape(w, t, params, MAX_TYPE_ARGS * 2, &ret) >= 0;
}

/* Can the method take that many arguments? `skip`: 1 when the receiver is its first parameter. */
static bool takes(const CsMember *m, int args, int skip) {
    CsParam list[CS_MAX_PARAMS];
    int n = cs_params(m->params, list);
    int need = 0;
    bool open = n == CS_MAX_PARAMS;
    for (int i = skip; i < n; i++) {
        open |= list[i].is_params;
        need += !list[i].optional && !list[i].is_params;
    }
    return args >= need && (open || args <= n - skip);
}

/* How well the known argument types fit; only to choose among overloads. */
static int fit(Walk *w, const CsMember *m, const Args *args, int skip) {
    CsParam list[CS_MAX_PARAMS];
    int n = cs_params(m->params, list);
    CsPlace at = cs_place_of_member(w->w, m);
    int score = args->targ_count > 0 && m->tparams[0] ? 2 : 0;
    for (int i = 0; i < args->seen && i + skip < n; i++) {
        const CsType *p = cs_type_of_text(w->w, w->a, &at, list[i + skip].type);
        const CsType *arg = args->types[i];
        if (args->late[i] == K_lambda_expression || args->late[i] == K_anonymous_method_expression) {
            score += is_delegate(w, p) ? 3 : p->kind == CS_PARAM ? 0 : -3;
            continue;
        }
        if (p->kind == CS_PARAM || p->kind == CS_UNKNOWN || arg->kind == CS_UNKNOWN || arg->kind == CS_PARAM) {
            continue;
        }
        if (arg->kind == CS_EXTERNAL && arg->name.n == 0) {
            score -= p->kind == CS_PROJECT ? 2 : 0;
        } else if (as_base(w, arg, p)) {
            bool same = arg->kind == p->kind && (arg->kind == CS_PROJECT ? arg->decl == p->decl
                                                                         : arg->name.n == p->name.n);
            score += same ? 3 : 1;
        } else {
            score -= 3;
        }
    }
    return score;
}

typedef struct {
    int member; /* -1: none */
    const CsType *owner;
    bool library; /* a library type among the bases may declare the name */
    bool field;   /* the name is a field or property */
} Hit;

/* The best method (or constructor) `name` that one type, in all its parts, declares; -1 for none that takes the
 * arguments. */
static int method_in_type(Walk *w, int decl, CsStr name, char kind, const Args *args, int *other, int *field) {
    int best = -1;
    int best_fit = 0;
    int part = decl;
    do {
        for (int m = cs_first_member(w->w, part, name); m >= 0; m = cs_next_member(w->w, m, name)) {
            const CsMember *cm = &w->w->members[m];
            if (cm->kind != kind) {
                *field = cm->kind == CS_MEMBER_FIELD ? m : *field;
                continue;
            }
            *other = m;
            if (!args) {
                return m;
            }
            if (!takes(cm, args->count, 0)) {
                continue;
            }
            int score = best < 0 ? 0 : fit(w, cm, args, 0);
            if (best >= 0 && best_fit == INT32_MIN) {
                best_fit = fit(w, &w->w->members[best], args, 0);
            }
            if (best < 0) {
                best = m;
                best_fit = INT32_MIN; /* computed when there is something to compare with */
            } else if (score > best_fit) {
                best = m;
                best_fit = score;
            }
        }
        part = w->w->decls[part].next_part;
    } while (part != decl);
    return best;
}

static bool interface_name(CsStr n) {
    return n.n > 1 && n.s[0] == 'I' && n.s[1] >= 'A' && n.s[1] <= 'Z';
}

/* A member of a type or its bases. `args`: it is called with them; NULL: it is only named.
 * `inherited`: look in the bases only. */
static Hit find_member(Walk *w, const CsType *t, CsStr name, const Args *args, bool inherited) {
    Hit hit = {.member = -1};
    int other = -1; /* the name without a fitting number of arguments */
    const CsType *other_owner = NULL;
    TypeQueue q = {.count = 0};
    queue_add(&q, t);
    while (q.next < q.count) {
        const CsType *b = q.list[q.next++];
        if (b->kind == CS_PARAM && b->argc) {
            queue_add(&q, b->args[0]);
            continue;
        }
        if (b->kind != CS_PROJECT) {
            bool from_interface = t->kind == CS_PROJECT && w->w->decls[t->decl].kind == CS_DECL_INTERFACE;
            hit.library |= b->kind != CS_EXTERNAL || from_interface || !interface_name(b->name);
            continue;
        }
        if (!(inherited && b == t)) {
            int named = -1;
            int field = -1;
            int m = method_in_type(w, b->decl, name, CS_MEMBER_METHOD, args, &named, &field);
            if (args ? m < 0 && named < 0 && field >= 0 : field >= 0) {
                return (Hit){.member = field, .owner = b, .field = true};
            }
            if (m >= 0) {
                return (Hit){.member = m, .owner = b};
            }
            if (named >= 0 && other < 0) {
                other = named;
                other_owner = b;
            }
        }
        queue_bases(w, &q, b);
    }
    if (other >= 0) {
        hit.member = other;
        hit.owner = other_owner;
    }
    return hit;
}

static bool hit_takes(Walk *w, Hit hit, const Args *args) {
    return hit.member >= 0 && !hit.field && takes(&w->w->members[hit.member], args->count, 0);
}

/* Can type arguments that are known agree? `List<string>` is no `List<Foo>`. */
static bool args_agree(Walk *w, const CsType *have, const CsType *want, int depth) {
    for (int i = 0; depth < 4 && have->argc == want->argc && i < have->argc; i++) {
        const CsType *h = have->args[i];
        const CsType *t = want->args[i];
        if (h->kind == CS_UNKNOWN || h->kind == CS_PARAM || t->kind == CS_UNKNOWN || t->kind == CS_PARAM) {
            continue;
        }
        const CsType *view = as_base(w, h, t);
        if (!view || !args_agree(w, view, t, depth + 1)) {
            return false;
        }
    }
    return true;
}

/* How a receiver fits the first parameter of an extension method: 0 not at all. */
static int extends(Walk *w, const CsType *recv, const CsType *param) {
    if (param->kind == CS_PARAM) {
        if (!param->argc) {
            return 1;
        }
        return recv->kind == CS_UNKNOWN ? 1 : as_base(w, recv, param->args[0]) ? 2 : 0;
    }
    if (param->kind == CS_EXTERNAL && cs_str_eq(param->name, "Object")) {
        return 1;
    }
    if (recv->kind == CS_PARAM) {
        return recv->argc ? extends(w, recv->args[0], param) : 0;
    }
    if (recv->kind == CS_UNKNOWN) {
        return 1;
    }
    if (recv->kind == CS_EXTERNAL && recv->name.n == 0) {
        return param->kind == CS_EXTERNAL ? 1 : 0;
    }
    if (recv->kind == CS_TUPLE || param->kind == CS_TUPLE) {
        return recv->kind == param->kind ? 2 : 0;
    }
    const CsType *view = as_base(w, recv, param);
    return view && args_agree(w, view, param, 0) ? 3 : 0;
}

static int outer_ns(const CsWorld *w, int decl) {
    while (w->decls[decl].outer >= 0) {
        decl = w->decls[decl].outer;
    }
    return w->decls[decl].ns;
}

/* The extension method a file sees for a receiver; -1 for none. */
static int find_extension(Walk *w, const CsType *recv, CsStr name, const Args *args) {
    int best = -1;
    int best_score = INT32_MIN;
    for (int m = cs_first_method(w->w, name); m >= 0; m = cs_next_method(w->w, m, name)) {
        const CsMember *cm = &w->w->members[m];
        if (!cm->extension || (args && !takes(cm, args->count, 1))) {
            continue;
        }
        int rank = cs_ns_rank(w->w, w->at.file, w->at.ns, outer_ns(w->w, cm->decl));
        if (rank < 0) {
            continue;
        }
        CsParam list[CS_MAX_PARAMS];
        if (cs_params(cm->params, list) < 1) {
            continue;
        }
        CsPlace at = cs_place_of_member(w->w, cm);
        int level = extends(w, recv, cs_type_of_text(w->w, w->a, &at, list[0].type));
        if (level == 0) {
            continue;
        }
        int score = level * 100 - (rank > 50 ? 50 : rank) + (args ? fit(w, cm, args, 1) : 0);
        if (score > best_score) {
            best = m;
            best_score = score;
        }
    }
    return best;
}

/* ── type arguments of a generic method ────────────────────────── */

typedef struct {
    const char *names; /* "T,U" */
    const CsType *types[MAX_TYPE_ARGS];
    int count;
} Bindings;

static void infer(Walk *w, Bindings *b, const CsType *param, const CsType *arg, int depth) {
    if (depth > 8 || !b->names[0] || arg->kind == CS_UNKNOWN) {
        return;
    }
    if (param->kind == CS_PARAM) {
        int i = cs_item_index(b->names, param->name);
        if (i >= 0 && i < MAX_TYPE_ARGS && !b->types[i]) {
            b->types[i] = arg;
        }
        return;
    }
    if (param->argc == 0) {
        return;
    }
    if (param->kind == CS_TUPLE) {
        for (int i = 0; arg->kind == CS_TUPLE && i < param->argc && i < arg->argc; i++) {
            infer(w, b, param->args[i], arg->args[i], depth + 1);
        }
        return;
    }
    const CsType *view = as_base(w, arg, param);
    if (view && view->argc == param->argc) {
        for (int i = 0; i < param->argc; i++) {
            infer(w, b, param->args[i], view->args[i], depth + 1);
        }
        return;
    }
    const CsType *item = param->argc == 1 ? item_of(w, arg) : NULL;
    if (item && cs_net_item(w->a, param)) {
        infer(w, b, param->args[0], item, depth + 1);
    }
}

static const CsType *with_bindings(Walk *w, const CsType *t, const Bindings *b) {
    return cs_substitute(w->a, t, b->names, b->types, b->count);
}

/* ── constructors ──────────────────────────────────────────────── */

static void report_constructor(Walk *w, TSNode site, const CsType *t, const Args *args, bool implicit) {
    if (t->kind != CS_PROJECT) {
        if (t->kind == CS_EXTERNAL && t->name.n > 0 && !implicit) {
            report(w, site, kept(w, t->name), "cs_external", 0.90f, NULL);
        }
        return;
    }
    const CsDecl *d = &w->w->decls[t->decl];
    if (d->kind != CS_DECL_CLASS && d->kind != CS_DECL_STRUCT) {
        return;
    }
    int other = -1;
    int field = -1;
    int m = method_in_type(w, t->decl, cs_str(d->name), CS_MEMBER_CONSTRUCTOR, args, &other, &field);
    if (m >= 0 && !w->w->members[m].primary) {
        report(w, site, member_qn(w, m), "cs_ctor", 0.95f, NULL);
    } else {
        /* No constructor of its own that fits: the implicit one, or a primary one. */
        report(w, site, d->qn, "cs_ctor_synthetic", 0.85f, d->name);
    }
}

/* ── arguments ─────────────────────────────────────────────────── */

static CsStr simple_name(Walk *w, TSNode n, Args *args) {
    if (kind_of(n) != K_generic_name) {
        return text_of(w, n);
    }
    int count;
    int base = push_kids(w, n, &count);
    CsStr name = text_of(w, n);
    TSNode list = kid_of_kind(w, base, count, K_type_argument_list);
    TSNode word = kid_of_kind(w, base, count, K_identifier);
    w->kid_count = base;
    if (!ts_node_is_null(word)) {
        name = text_of(w, word);
    }
    if (args && !ts_node_is_null(list)) {
        base = push_kids(w, list, &count);
        const CsType *types[MAX_TYPE_ARGS];
        int found = 0;
        for (int i = base; i < base + count && found < MAX_TYPE_ARGS; i++) {
            if (w->kids[i].named) {
                types[found++] = type_at(w, w->kids[i].n);
            }
        }
        w->kid_count = base;
        const CsType **own = cbm_arena_alloc(w->a, (size_t)(found + 1) * sizeof(*own));
        if (own) {
            memcpy(own, types, (size_t)found * sizeof(*own));
            args->targs = own;
            args->targ_count = found;
        }
    }
    return name;
}

static bool is_var(Walk *w, TSNode type) {
    return ts_node_is_null(type) || kind_of(type) == K_implicit_type || cs_str_eq(text_of(w, type), "var");
}

static void read_args(Walk *w, TSNode list, Args *args) {
    if (ts_node_is_null(list)) {
        return;
    }
    int count;
    int base = push_kids(w, list, &count);
    for (int i = 0; i < count; i++) {
        if (w->kids[base + i].kind != K_argument) {
            if (w->kids[base + i].named) {
                visit(w, w->kids[base + i].n); /* `#if` between arguments, a parse error */
            }
            continue;
        }
        int inner;
        int first = push_kids(w, w->kids[base + i].n, &inner);
        TSNode value = {0};
        int kind = K_other;
        for (int k = first; k < first + inner; k++) {
            if (w->kids[k].named && w->kids[k].field != F_name) {
                value = w->kids[k].n;
                kind = w->kids[k].kind;
            }
        }
        w->kid_count = first;
        const CsType *t = &cs_unknown;
        int variable = -1;
        bool late = kind == K_lambda_expression || kind == K_anonymous_method_expression ||
                    kind == K_implicit_object_creation_expression;
        if (!ts_node_is_null(value) && !(late && args->seen < MAX_ARGS_SEEN)) {
            int before = w->local_count;
            t = visit(w, value).t;
            if (kind == K_declaration_expression && w->local_count == before + 1 && t->kind == CS_UNKNOWN) {
                variable = before;
            }
        }
        if (args->seen < MAX_ARGS_SEEN) {
            int at = args->seen++;
            args->types[at] = t;
            args->nodes[at] = value;
            args->late[at] = late ? (uint8_t)kind : 0;
            args->variable[at] = variable;
        }
        args->count++;
    }
    w->kid_count = base;
}

/* The type a constructor of `t` wants for its i-th argument, NULL when unknown. */
static const CsType *constructor_param(Walk *w, const CsType *t, const Args *args, int i) {
    if (t && t->kind == CS_EXTERNAL && t->argc == 1) { /* new Lazy<T>(() => new(...)) */
        return args->late[i] == K_implicit_object_creation_expression ? t->args[0] : NULL;
    }
    if (!t || t->kind != CS_PROJECT) {
        return NULL;
    }
    int other = -1;
    int field = -1;
    int m = method_in_type(w, t->decl, cs_str(w->w->decls[t->decl].name), CS_MEMBER_CONSTRUCTOR, args, &other, &field);
    CsParam list[CS_MAX_PARAMS];
    int have = m >= 0 ? cs_params(w->w->members[m].params, list) : 0;
    if (i >= have) {
        return NULL;
    }
    CsPlace at = cs_place_of_member(w->w, &w->w->members[m]);
    return with_owner(w, cs_type_of_text(w->w, w->a, &at, list[i].type), t);
}

static Value visit_new(Walk *w, TSNode n, const CsType *target) {
    Args args = {0};
    read_args(w, child_of(w, n, K_argument_list), &args);
    TSNode init = child_of(w, n, K_initializer_expression);
    if (!ts_node_is_null(init)) {
        visit(w, init);
    }
    if (target && target->kind == CS_PROJECT) {
        report_constructor(w, n, target, &args, true);
    }
    for (int i = 0; i < args.seen; i++) {
        if (args.late[i]) {
            visit_for(w, args.nodes[i], constructor_param(w, target, &args, i));
        }
    }
    return value_of(target);
}

/* Visit an expression whose type the context fixes: `new(...)` and lambdas take it from there. */
static Value visit_for(Walk *w, TSNode n, const CsType *target) {
    int kind = kind_of(n);
    if (kind == K_implicit_object_creation_expression) {
        return visit_new(w, n, target);
    }
    if ((kind == K_lambda_expression || kind == K_anonymous_method_expression) && target) {
        const CsType *params[MAX_TYPE_ARGS * 2];
        const CsType *ret;
        int count = delegate_shape(w, target, params, MAX_TYPE_ARGS * 2, &ret);
        visit_lambda(w, n, params, count > 0 ? count : 0);
        return value_of(target);
    }
    if (kind == K_collection_expression || kind == K_initializer_expression) {
        const CsType *item = target ? item_of(w, target) : NULL;
        int count;
        int base = push_kids(w, n, &count);
        for (int i = 0; i < count; i++) {
            if (w->kids[base + i].named) {
                visit_for(w, w->kids[base + i].n, item);
            }
        }
        w->kid_count = base;
        return value_of(target);
    }
    return visit(w, n);
}

/* ── calls ─────────────────────────────────────────────────────── */

/* Finish a call of a project method: lambdas, `out var`, the type of the result. `skip`: see takes(). */
static const CsType *complete(Walk *w, int member, const CsType *owner, const CsType *recv, Args *args, int skip) {
    const CsMember *m = &w->w->members[member];
    CsPlace at = cs_place_of_member(w->w, m);
    CsParam list[CS_MAX_PARAMS];
    int n = cs_params(m->params, list);
    Bindings b = {.names = m->tparams, .count = MAX_TYPE_ARGS};
    for (int i = 0; i < args->targ_count && i < MAX_TYPE_ARGS; i++) {
        b.types[i] = args->targs[i];
    }
    const CsType *types[MAX_ARGS_SEEN + 1];
    for (int i = 0; i < n && i <= MAX_ARGS_SEEN; i++) {
        types[i] = with_owner(w, cs_type_of_text(w->w, w->a, &at, list[i].type), owner);
    }
    if (skip && n > 0) {
        infer(w, &b, types[0], recv, 0);
    }
    for (int i = 0; i < args->seen && i + skip < n; i++) {
        if (!args->late[i]) {
            infer(w, &b, types[i + skip], args->types[i], 0);
        }
    }
    for (int i = 0; i < args->seen; i++) {
        const CsType *p = &cs_unknown;
        if (n > 0 && (i + skip < n || list[n - 1].is_params)) {
            int k = i + skip < n ? i + skip : n - 1;
            p = types[k];
            if (list[k].is_params && p->kind == CS_EXTERNAL && p->argc == 1) {
                p = p->args[0];
            }
        }
        const CsType *full = with_bindings(w, p, &b);
        if (args->variable[i] >= 0 && args->variable[i] < w->local_count) {
            w->locals[args->variable[i]].type = full;
        }
        if (args->late[i] == K_implicit_object_creation_expression) {
            visit_new(w, args->nodes[i], full);
        } else if (args->late[i]) {
            const CsType *params[MAX_TYPE_ARGS * 2];
            const CsType *ret = NULL;
            int count = delegate_shape(w, full, params, MAX_TYPE_ARGS * 2, &ret);
            Value body = visit_lambda(w, args->nodes[i], params, count > 0 ? count : 0);
            delegate_shape(w, p, params, MAX_TYPE_ARGS * 2, &ret);
            if (ret) {
                infer(w, &b, ret, body.t, 0);
            }
        }
    }
    return with_bindings(w, type_in_owner(w, member, owner), &b);
}

static bool has_project_type(const CsType *t, int depth) {
    if (t->kind == CS_PROJECT || t->kind == CS_UNKNOWN) {
        return true;
    }
    for (int i = 0; i < t->argc && depth < 4; i++) {
        if (has_project_type(t->args[i], depth + 1)) {
            return true;
        }
    }
    return false;
}

static const CsType *sequence(Walk *w, const CsType *item) {
    return cs_external(w->a, "IEnumerable", item);
}

/* What a member of a library type gives. `lambda`: what the lambda among the arguments returned. */
static const CsType *library_result(Walk *w, const CsType *recv, CsStr name, const Args *args, const CsType *lambda) {
    const CsType *item = item_of(w, recv);
    const CsType *first = args && args->seen > 0 ? args->types[0] : &cs_unknown;
    const CsType *targ = args && args->targ_count > 0 ? args->targs[0] : NULL;
    const CsType *arg0 = recv->argc > 0 ? recv->args[0] : &cs_unknown;
    const CsType *arg1 = recv->argc > 1 ? recv->args[1] : &cs_unknown;
    CsRule rule = recv->kind == CS_EXTERNAL && recv->name.n > 0 ? cs_net_rule(recv, name) : CS_RULE_NONE;
    switch (rule) {
    case CS_RULE_SELF:
        return recv;
    case CS_RULE_SEQ:
        return item ? sequence(w, item) : recv;
    case CS_RULE_ITEM:
        return item ? item : &cs_unknown;
    case CS_RULE_KEY:
    case CS_RULE_ARG:
        return arg0;
    case CS_RULE_VALUE:
        return arg1;
    case CS_RULE_KEYS:
        return sequence(w, arg0);
    case CS_RULE_VALUES:
        return sequence(w, arg1);
    case CS_RULE_LAMBDA_SEQ:
        return sequence(w, lambda);
    case CS_RULE_LAMBDA_FLAT: {
        const CsType *inner = item_of(w, lambda);
        return sequence(w, inner ? inner : &cs_unknown);
    }
    case CS_RULE_LAMBDA:
        return cs_str_eq(lambda->name, "Task") ? lambda : cs_external(w->a, "Task", lambda);
    case CS_RULE_FIRST_ARG_ITEM:
        item = item_of(w, first);
        return item ? item : &cs_unknown;
    case CS_RULE_FIRST_ARG:
        return first;
    case CS_RULE_TASK_OF_ARG:
        return cs_external(w->a, "Task", args ? first : arg0);
    case CS_RULE_TARG_SEQ:
        return sequence(w, targ ? targ : &cs_unknown);
    case CS_RULE_STRING:
        return cs_external(w->a, "String", NULL);
    case CS_RULE_GROUPS: {
        const CsType *pair[2] = {lambda, item ? item : &cs_unknown};
        const CsType *group = cs_tuple(w->a, pair, (CsStr[2]){{"Key", 3}, {"", 0}}, 2);
        if (group->kind == CS_TUPLE) {
            ((CsType *)group)->kind = CS_EXTERNAL;
            ((CsType *)group)->name = cs_str("IGrouping");
        }
        return sequence(w, group);
    }
    case CS_RULE_MAP: {
        const CsType *pair[2] = {&cs_unknown, item ? item : &cs_unknown};
        if (args && args->count > 1 && args->late[args->seen - 1]) {
            pair[1] = lambda; /* ToDictionary(key, value) */
        }
        const CsType *map = cs_tuple(w->a, pair, (CsStr[2]){{"", 0}, {"", 0}}, 2);
        if (map->kind == CS_TUPLE) {
            ((CsType *)map)->kind = CS_EXTERNAL;
            ((CsType *)map)->name = cs_str("Dictionary");
        }
        return map;
    }
    case CS_RULE_NONE:
        break;
    }
    /* GetRequiredService<T>(), Deserialize<T>(...): one written type argument is the result. */
    if (args && args->targ_count == 1) {
        size_t n = (size_t)name.n;
        bool many = n > 1 && name.s[n - 1] == 's' && name.s[n - 2] != 's';
        return many ? sequence(w, targ) : cs_str_eq(name, "ReadFromJsonAsync") ? cs_external(w->a, "Task", targ) : targ;
    }
    if (args && args->targ_count > 1) {
        return &cs_unknown;
    }
    /* Some other type of the library, over the same types of the project. */
    return has_project_type(recv, 0) ? cs_new_type(w->a, CS_EXTERNAL, -1, (CsStr){"", 0}, recv->args, recv->argc)
                                     : &cs_library;
}

/* The arguments of a call whose target is no project method. */
static const CsType *finish_library_args(Walk *w, const CsType *recv, CsStr name, Args *args) {
    const CsType *lambda = &cs_unknown;
    const CsType *item = recv ? item_of(w, recv) : NULL;
    for (int i = 0; !item && i < args->seen; i++) { /* Parallel.ForEach(items, x => ...) */
        item = args->late[i] ? NULL : item_of(w, args->types[i]);
        if (item && cs_str_eq(args->types[i]->name, "String")) {
            item = NULL;
        }
    }
    if (!item && recv && recv->argc == 1) {
        item = recv->args[0]; /* Mock<T>.Setup(x => ...) */
    }
    if (!item && args->targ_count == 1) {
        item = args->targs[0]; /* services.Configure<T>(x => ...) */
    }
    if (recv && cs_str_eq(name, "ContinueWith")) {
        item = recv;
    }
    for (int i = 0; i < args->seen; i++) {
        if (args->variable[i] >= 0 && args->variable[i] < w->local_count) {
            const CsType *t = &cs_unknown;
            if (recv && recv->argc == 2 && cs_net_is_map(recv->name)) {
                t = recv->args[1]; /* TryGetValue(key, out var value) */
            } else if (recv && recv->argc == 1) {
                t = recv->args[0];
            } else if (args->targ_count == 1) {
                t = args->targs[0];
            }
            w->locals[args->variable[i]].type = t;
        }
        if (args->late[i] == K_implicit_object_creation_expression) {
            visit_new(w, args->nodes[i], recv && recv->argc ? recv->args[recv->argc - 1] : NULL);
        } else if (args->late[i]) {
            const CsType *params[2] = {item ? item : &cs_unknown, &cs_unknown};
            if (cs_str_eq(name, "Sort")) {
                params[1] = params[0];
            } else if (cs_str_eq(name, "Aggregate")) {
                params[1] = params[0];
                params[0] = i > 0 ? args->types[0] : params[0];
            }
            lambda = visit_lambda(w, args->nodes[i], params, 2).t;
        }
    }
    return lambda;
}

static void report_library(Walk *w, TSNode site, const CsType *recv, CsStr name) {
    const char *target = recv && recv->name.n > 0
                             ? cbm_arena_sprintf(w->a, "%.*s.%.*s", recv->name.n, recv->name.s, name.n, name.s)
                             : kept(w, name);
    report(w, site, target, "cs_external", 0.90f, NULL);
}

/* The root of an override: the topmost base that declares the method. */
static int root_decl(Walk *w, int member) {
    const CsMember *m = &w->w->members[member];
    int decl = m->decl;
    CsStr name = cs_str(m->name);
    TypeQueue q = {.count = 0};
    CsType self = {.kind = CS_PROJECT, .decl = decl};
    queue_add(&q, &self);
    while (q.next < q.count) {
        const CsType *b = q.list[q.next++];
        if (b->kind == CS_PROJECT && cs_first_member(w->w, b->decl, name) >= 0) {
            decl = b->decl;
        }
        queue_bases(w, &q, b);
    }
    return decl;
}

/* `_store`, `m_store`, `this.store` for a type Store or IStore. */
static bool named_after(CsStr word, const char *type) {
    if (word.n > 2 && word.s[0] == 'm' && word.s[1] == '_') {
        word = (CsStr){word.s + 2, word.n - 2};
    }
    while (word.n > 0 && word.s[0] == '_') {
        word = (CsStr){word.s + 1, word.n - 1};
    }
    for (int skip = 0; word.n > 1 && skip < 2; skip++) {
        const char *t = type + skip;
        if ((t[0] | 0x20) == (word.s[0] | 0x20) && cs_str_eq((CsStr){word.s + 1, word.n - 1}, t + 1)) {
            return true;
        }
        if (type[0] != 'I') {
            break;
        }
    }
    return false;
}

/* Nothing is known about the receiver: take the one method of that name that fits, if .NET has none like it, or the
 * one whose type the receiver is named after. `word`: the last name in the receiver. `named_only`: only the latter. */
static void guess(Walk *w, TSNode site, CsStr word, CsStr name, const Args *args, bool named_only) {
    int found = -1;
    int root = -1;
    bool any = false;
    bool single = true;
    int after = -1; /* the method of the type the receiver is named after */
    bool after_single = true;
    for (int m = cs_first_method(w->w, name); m >= 0; m = cs_next_method(w->w, m, name)) {
        const CsMember *cm = &w->w->members[m];
        if (w->w->decls[cm->decl].kind == CS_DECL_DELEGATE) {
            continue;
        }
        any = true;
        if (named_after(word, w->w->decls[cm->decl].name) && takes(cm, args->count, 0)) {
            after_single = after_single && (after < 0 || same_decl(w->w, cm->decl, w->w->members[after].decl));
            after = m;
        }
        if (!single || !takes(cm, args->count, cm->extension ? 1 : 0) ||
            cs_ns_rank(w->w, w->at.file, w->at.ns, outer_ns(w->w, cm->decl)) < 0) {
            continue; /* a file that uses a type nearly always imports its namespace */
        }
        int r = root_decl(w, m);
        if (found < 0) {
            found = m;
            root = r;
        } else if (!same_decl(w->w, r, root)) {
            single = false;
        } else if (cm->decl == r) {
            found = m;
        }
    }
    if (named_only && (after < 0 || !after_single)) {
        report_library(w, site, &cs_library, name);
    } else if (!any) {
        report_library(w, site, NULL, name); /* no method of the project has the name */
    } else if (!named_only && found >= 0 && single && !cs_net_common_name(name)) {
        report(w, site, member_qn(w, found), "unique_name", 0.40f, NULL);
    } else if (after >= 0 && after_single) {
        report(w, site, member_qn(w, after), "field_type_hint", 0.40f, NULL);
    } else {
        report(w, site, kept(w, name), "lsp_unresolved", 0.0f, "receiver type unknown");
    }
}

/* A call through a value: recv.name(args). */
static Value call_member(Walk *w, TSNode site, Value recv, CsStr word, CsStr name, Args *args, bool through_base) {
    const CsType *t = recv.t;
    if (recv.form == IS_NAMESPACE || recv.form == IS_METHODS) {
        t = &cs_unknown;
    }
    Hit hit = {.member = -1};
    bool enum_type = t->kind == CS_PROJECT && w->w->decls[t->decl].kind == CS_DECL_ENUM;
    if (t->kind == CS_PROJECT || (t->kind == CS_PARAM && t->argc)) {
        hit = find_member(w, t, name, args, through_base);
        if (hit.field) { /* a delegate in a field or property */
            const CsType *params[1];
            const CsType *ret = NULL;
            delegate_shape(w, type_in_owner(w, hit.member, hit.owner), params, 1, &ret);
            finish_library_args(w, NULL, name, args);
            return value_of(ret);
        }
    }
    /* A method of the type itself comes before any extension, also when the type is a library's. */
    bool own_method = hit_takes(w, hit, args) || (t->kind == CS_EXTERNAL && cs_net_declares(t->name, name));
    int extension = recv.form == IS_TYPE || own_method ? -1 : find_extension(w, t, name, args);
    bool sure = !(t->kind == CS_EXTERNAL && t->name.n == 0);
    if (extension >= 0 && t->kind != CS_UNKNOWN && (sure || !cs_net_common_name(name))) {
        report(w, site, member_qn(w, extension), "cs_extension_method", sure ? 0.90f : 0.75f, NULL);
        return value_of(complete(w, extension, NULL, t, args, 1));
    }
    if (hit.member >= 0) {
        bool own = hit.owner == t;
        const char *strategy = recv.form == IS_TYPE ? "cs_static_typed" : own ? "cs_method_typed" : "cs_method_inherited";
        report(w, site, member_qn(w, hit.member), strategy, 0.95f, NULL);
        return value_of(complete(w, hit.member, hit.owner, NULL, args, 0));
    }
    /* `Kind.Value.ToString()`, a method of System.Object, a member of a library base. */
    bool library = t->kind == CS_EXTERNAL || t->kind == CS_TUPLE || t->kind == CS_PARAM || enum_type || hit.library ||
                   (t->kind == CS_PROJECT && (cs_str_eq(name, "ToString") || cs_str_eq(name, "Equals") ||
                                              cs_str_eq(name, "GetHashCode") || cs_str_eq(name, "GetType") ||
                                              cs_str_eq(name, "MemberwiseClone") || cs_str_eq(name, "ReferenceEquals")));
    if (extension >= 0 && !sure) {
        /* Some library type: it may have the method itself, or the extension is meant. */
        report(w, site, kept(w, name), "lsp_unresolved", 0.0f, "receiver type unknown");
    } else if (library && !sure && recv.form == IS_VALUE) {
        guess(w, site, word, name, args, true); /* some type of a library, if it is one */
    } else if (library) {
        report_library(w, site, t, name);
    } else {
        guess(w, site, word, name, args, false);
    }
    const CsType *lambda = finish_library_args(w, t->kind == CS_UNKNOWN ? NULL : t, name, args);
    if (t->kind == CS_EXTERNAL) {
        return value_of(library_result(w, t, name, args, lambda));
    }
    if (cs_str_eq(name, "ToString")) {
        return value_of(cs_external(w->a, "String", NULL));
    }
    const CsType *item = t->kind == CS_UNKNOWN ? NULL : item_of(w, t);
    return value_of(item ? library_result(w, sequence(w, item), name, args, lambda)
                    : args->targ_count == 1 && t->kind != CS_PROJECT ? args->targs[0]
                                                                    : &cs_unknown);
}

/* A member that `using static` brings in. `ambiguous`: more than one of the types has one that fits. */
static Hit find_imported(Walk *w, CsStr name, const Args *args, bool *ambiguous) {
    Hit found = {.member = -1};
    int k = 0;
    for (int d; (d = cs_static_using(w->w, w->at.file, &k)) >= 0;) {
        CsType t = {.kind = CS_PROJECT, .decl = d};
        Hit hit = find_member(w, &t, name, args, false);
        if (hit.member < 0 || (args && !hit.field && !hit_takes(w, hit, args))) {
            continue;
        }
        if (found.member >= 0 && !same_decl(w->w, w->w->members[found.member].decl, w->w->members[hit.member].decl)) {
            *ambiguous = true;
        }
        found = hit;
        found.owner = NULL;
    }
    return found;
}

/* The library class or interface nearest among the bases of the enclosing type. */
static const char *library_base(Walk *w) {
    TypeQueue q = {.count = 0};
    for (queue_add(&q, w->self); q.next < q.count;) {
        const CsType *b = q.list[q.next++];
        if (b->kind == CS_EXTERNAL && b->name.n > 0 && (!interface_name(b->name) || q.next == q.count)) {
            return kept(w, b->name);
        }
        queue_bases(w, &q, b);
    }
    return NULL;
}

/* A call by a bare name. */
static Value call_bare(Walk *w, TSNode site, CsStr name, Args *args) {
    Local *local = find_local(w, name);
    if (local) {
        const CsType *t = local->type;
        const CsType *ret = local->function ? t : NULL;
        if (local->target) {
            report(w, site, local->target, "lsp_callable_alias", 0.98f, kept(w, name));
        }
        if (!local->function) {
            const CsType *params[1];
            delegate_shape(w, t, params, 1, &ret);
        }
        finish_library_args(w, NULL, name, args);
        return value_of(ret);
    }
    bool library = false;
    for (int d = w->at.decl; d >= 0; d = w->w->decls[d].outer) {
        CsType *plain = NULL;
        const CsType *t = w->self;
        if (d != w->at.decl) {
            plain = cbm_arena_alloc(w->a, sizeof(*plain));
            if (!plain) {
                break;
            }
            *plain = (CsType){.kind = CS_PROJECT, .decl = d, .name = cs_str(w->w->decls[d].name)};
            t = plain;
        }
        Hit hit = find_member(w, t, name, args, false);
        library |= hit.library;
        if (hit.field) {
            const CsType *params[1];
            const CsType *ret = NULL;
            delegate_shape(w, type_in_owner(w, hit.member, hit.owner), params, 1, &ret);
            finish_library_args(w, NULL, name, args);
            return value_of(ret);
        }
        if (hit.member >= 0) {
            bool own = hit.owner == t;
            report(w, site, member_qn(w, hit.member), own ? "cs_self_method" : "cs_inherited_method",
                   own ? 0.95f : 0.92f, NULL);
            return value_of(complete(w, hit.member, hit.owner, NULL, args, 0));
        }
    }
    bool ambiguous = false;
    Hit imported = find_imported(w, name, args, &ambiguous);
    if (imported.member >= 0 && !imported.field && !ambiguous) {
        report(w, site, member_qn(w, imported.member), "cs_using_static", 0.90f, NULL);
        return value_of(complete(w, imported.member, NULL, NULL, args, 0));
    }
    const char *from = library ? library_base(w) : cs_library_static(w->w, w->at.file);
    if (library || (from && cs_first_method(w->w, name) < 0)) {
        CsType t = {.kind = CS_EXTERNAL, .decl = -1, .name = cs_str(from ? from : "")};
        report_library(w, site, &t, name);
    } else {
        guess(w, site, (CsStr){"", 0}, name, args, false);
    }
    finish_library_args(w, NULL, name, args);
    return value_of(library && args->targ_count == 0 ? &cs_library : &cs_unknown);
}

static CsStr last_word(CsStr text) {
    int from = text.n;
    while (from > 0 && (text.s[from - 1] == '_' || (text.s[from - 1] >= '0' && text.s[from - 1] <= '9') ||
                        ((text.s[from - 1] | 0x20) >= 'a' && (text.s[from - 1] | 0x20) <= 'z'))) {
        from--;
    }
    return (CsStr){text.s + from, text.n - from};
}

/* The parts of recv.name and recv?.name. */
static bool split_access(Walk *w, TSNode n, TSNode *recv, TSNode *name) {
    int count;
    int base = push_kids(w, n, &count);
    *recv = (TSNode){0};
    *name = (TSNode){0};
    if (kind_of(n) == K_member_access_expression) {
        *recv = kid_in_field(w, base, count, F_expression);
        *name = kid_in_field(w, base, count, F_name);
    } else {
        *recv = kid_in_field(w, base, count, F_condition);
        TSNode binding = kid_of_kind(w, base, count, K_member_binding_expression);
        if (!ts_node_is_null(binding)) {
            *name = child_in_field(w, binding, F_name);
        }
    }
    w->kid_count = base;
    return !ts_node_is_null(*recv) && !ts_node_is_null(*name);
}

static Value visit_call(Walk *w, TSNode n) {
    int count;
    int base = push_kids(w, n, &count);
    TSNode fn = kid_in_field(w, base, count, F_function);
    TSNode list = kid_in_field(w, base, count, F_arguments);
    w->kid_count = base;
    if (ts_node_is_null(fn)) {
        return k_nothing;
    }
    Args args = {0};
    int kind = kind_of(fn);
    if (kind == K_member_access_expression || kind == K_conditional_access_expression) {
        TSNode recv;
        TSNode name;
        if (split_access(w, fn, &recv, &name)) {
            CsStr word = simple_name(w, name, &args);
            bool through_base = kind_of(recv) == K_base;
            Value v = through_base ? value_of(w->self) : visit(w, recv);
            read_args(w, list, &args);
            return call_member(w, n, v, last_word(text_of(w, recv)), word, &args, through_base);
        }
    } else if (kind == K_identifier || kind == K_generic_name) {
        CsStr word = simple_name(w, fn, &args);
        read_args(w, list, &args);
        if (cs_str_eq(word, "nameof")) {
            return value_of(cs_external(w->a, "String", NULL));
        }
        return call_bare(w, n, word, &args);
    }
    Value v = visit(w, fn); /* `(await Get())(1)`, `Make()(2)` */
    read_args(w, list, &args);
    const CsType *params[1];
    const CsType *ret = NULL;
    delegate_shape(w, v.t, params, 1, &ret);
    finish_library_args(w, NULL, (CsStr){"", 0}, &args);
    return value_of(ret);
}

/* ── names and members as values ───────────────────────────────── */

static void report_reference(Walk *w, TSNode leaf, int member) {
    if (kind_of(leaf) == K_generic_name) { /* `Handle<int>`: the extractor's occurrence is the name */
        TSNode word = child_of(w, leaf, K_identifier);
        leaf = ts_node_is_null(word) ? leaf : word;
    }
    report_kind(w, leaf, member_qn(w, member), "lsp_callable_value_reference", 0.95f, w->w->members[member].name,
                CBM_RESOLVED_CALL_REFERENCE);
}

static Value from_hit(Walk *w, TSNode leaf, Hit hit) {
    if (hit.field) {
        return value_of(type_in_owner(w, hit.member, hit.owner));
    }
    report_reference(w, leaf, hit.member);
    return (Value){.t = &cs_unknown, .form = IS_METHODS, .ns = -1, .member = hit.member, .owner = hit.owner};
}

static Value visit_name(Walk *w, TSNode n) {
    CsStr name = simple_name(w, n, NULL);
    Local *local = find_local(w, name);
    if (local) {
        if (local->target) {
            report_kind(w, n, local->target, "lsp_callable_value_reference", 0.95f, kept(w, name),
                        CBM_RESOLVED_CALL_REFERENCE);
        }
        return value_of(local->function ? &cs_unknown : local->type);
    }
    bool library = false;
    for (int d = w->at.decl; d >= 0; d = w->w->decls[d].outer) {
        CsType plain = {.kind = CS_PROJECT, .decl = d};
        Hit hit = find_member(w, d == w->at.decl ? w->self : &plain, name, NULL, false);
        library |= hit.library;
        if (hit.member >= 0) {
            return from_hit(w, n, hit);
        }
    }
    bool ambiguous = false;
    Hit imported = find_imported(w, name, NULL, &ambiguous);
    if (imported.member >= 0) {
        return ambiguous ? k_nothing : from_hit(w, n, imported);
    }
    const CsType *t = cs_type_of_text(w->w, w->a, &w->at, text_of(w, n));
    int ns = cs_ns_at(w->w, &w->at, name);
    if (t->kind == CS_PARAM || (t->kind == CS_PROJECT && (ns < 0 || !cs_ns_hides(w->w, &w->at, name, t->decl)))) {
        return type_value(t);
    }
    if (ns >= 0) {
        return (Value){.t = &cs_unknown, .form = IS_NAMESPACE, .ns = ns, .member = -1};
    }
    bool upper = name.n > 0 && name.s[0] >= 'A' && name.s[0] <= 'Z';
    if (upper) {
        return type_value(t); /* a library type, or a property of a library base: a library's either way */
    }
    return value_of(library ? &cs_library : &cs_unknown);
}

static Value member_of(Walk *w, TSNode whole, Value recv, TSNode leaf, bool through_base) {
    CsStr name = simple_name(w, leaf, NULL);
    const CsType *t = recv.t;
    if (recv.form == IS_NAMESPACE) {
        const CsType *found = cs_project_type(w->w, w->a, &w->at, text_of(w, whole));
        if (found) {
            return type_value(found);
        }
        const char *full = cbm_arena_sprintf(w->a, "%s.%.*s", w->w->ns_names[recv.ns], name.n, name.s);
        int ns = full ? cs_ns_find(w->w, cs_str(full)) : -1;
        if (ns >= 0) {
            return (Value){.t = &cs_unknown, .form = IS_NAMESPACE, .ns = ns, .member = -1};
        }
        return type_value(cs_new_type(w->a, CS_EXTERNAL, -1, name, NULL, 0));
    }
    if (t->kind == CS_TUPLE) {
        for (int i = 0; i < t->argc; i++) {
            if (t->names[i].n == name.n && memcmp(t->names[i].s, name.s, (size_t)name.n) == 0) {
                return value_of(t->args[i]);
            }
        }
        int item = name.n == 5 && strncmp(name.s, "Item", 4) == 0 ? name.s[4] - '1' : -1;
        return item >= 0 && item < t->argc ? value_of(t->args[item]) : k_nothing;
    }
    if (t->kind == CS_EXTERNAL) {
        const CsType *result = library_result(w, t, name, NULL, &cs_unknown);
        /* `System.IO.File`, `Encoding.UTF8`: a name below a library name is a library's. */
        return recv.form == IS_TYPE && result->name.n == 0 && result->kind == CS_EXTERNAL && result->argc == 0
                   ? type_value(cs_new_type(w->a, CS_EXTERNAL, -1, name, NULL, 0))
                   : value_of(result);
    }
    if (t->kind == CS_PROJECT || (t->kind == CS_PARAM && t->argc)) {
        if (t->kind == CS_PROJECT && w->w->decls[t->decl].kind == CS_DECL_ENUM) {
            return value_of(t);
        }
        Hit hit = find_member(w, t, name, NULL, through_base);
        if (hit.member >= 0) {
            return from_hit(w, leaf, hit);
        }
        if (recv.form == IS_TYPE) {
            const CsType *nested = cs_project_type(w->w, w->a, &w->at, text_of(w, whole));
            if (nested) {
                return type_value(nested);
            }
        }
        int extension = find_extension(w, t, name, NULL);
        if (extension >= 0) {
            report_reference(w, leaf, extension);
            return (Value){.t = &cs_unknown, .form = IS_METHODS, .ns = -1, .member = extension};
        }
        if (hit.library) {
            const CsType *item = item_of(w, t);
            return value_of(item ? library_result(w, sequence(w, item), name, NULL, &cs_unknown) : &cs_library);
        }
    }
    return k_nothing;
}

static const CsType *element_of(Walk *w, const CsType *t) {
    if (t->kind == CS_EXTERNAL && t->argc == 2 && cs_net_is_map(t->name)) {
        return t->args[1];
    }
    if (t->kind == CS_PROJECT) {
        Hit hit = find_member(w, t, cs_str("this[]"), NULL, false);
        if (hit.member >= 0) {
            return type_in_owner(w, hit.member, hit.owner);
        }
        TypeQueue q = {.count = 0};
        for (queue_add(&q, t); q.next < q.count;) {
            const CsType *b = q.list[q.next++];
            if (b->kind == CS_EXTERNAL && b->argc == 2 && cs_net_is_map(b->name)) {
                return b->args[1];
            }
            queue_bases(w, &q, b);
        }
    }
    const CsType *item = item_of(w, t);
    return item ? item : &cs_unknown;
}

/* ── patterns and lambdas ──────────────────────────────────────── */

static void bind_pattern(Walk *w, TSNode n, const CsType *input) {
    int count;
    int kind = kind_of(n);
    int base = push_kids(w, n, &count);
    TSNode name = kid_in_field(w, base, count, F_name);
    if (kind == K_declaration_pattern || kind == K_recursive_pattern || kind == K_var_pattern) {
        TSNode type = kid_in_field(w, base, count, F_type);
        const CsType *t = is_var(w, type) ? input : type_at(w, type);
        for (int i = 0; i < count; i++) {
            Kid k = w->kids[base + i];
            if (k.named && k.field != F_name && k.field != F_type && kind != K_declaration_pattern) {
                bind_pattern(w, k.n, t);
            }
        }
        if (!ts_node_is_null(name) && kind_of(name) == K_identifier) {
            declare(w, text_of(w, name), t);
        }
    } else if (kind == K_subpattern) {
        const CsType *t = &cs_unknown;
        TSNode inner = {0};
        for (int i = 0; i < count; i++) {
            Kid k = w->kids[base + i];
            if (!k.named) {
                continue;
            }
            if (k.kind == K_identifier && ts_node_is_null(inner) && i + 1 < count && !w->kids[base + i + 1].named) {
                t = member_of(w, k.n, value_of(input), k.n, false).t;
            } else {
                inner = k.n;
            }
        }
        if (!ts_node_is_null(inner)) {
            bind_pattern(w, inner, t);
        }
    } else if (kind == K_constant_pattern) {
        visit(w, n);
    } else {
        for (int i = 0; i < count; i++) { /* and, or, not, parentheses, lists */
            if (w->kids[base + i].named) {
                bind_pattern(w, w->kids[base + i].n, input);
            }
        }
    }
    w->kid_count = base;
}

static void bind_params(Walk *w, TSNode list, const CsType *const *given, int given_count) {
    int count;
    int base = push_kids(w, list, &count);
    int at = 0;
    for (int i = 0; i < count; i++) {
        Kid k = w->kids[base + i];
        TSNode name = {0};
        TSNode type = {0};
        if (k.kind == K_parameter) {
            int inner;
            int first = push_kids(w, k.n, &inner);
            name = kid_in_field(w, first, inner, F_name);
            type = kid_in_field(w, first, inner, F_type);
            w->kid_count = first;
        } else if (k.field == F_type) { /* `params int[] xs` lies in the list itself */
            type = k.n;
            for (int j = i + 1; j < count && ts_node_is_null(name); j++) {
                if (w->kids[base + j].field == F_name) {
                    name = w->kids[base + j].n;
                }
            }
        }
        if (!ts_node_is_null(name)) {
            const CsType *t = !ts_node_is_null(type) ? type_at(w, type) : at < given_count ? given[at] : &cs_unknown;
            declare(w, text_of(w, name), t);
            at++;
        }
    }
    w->kid_count = base;
}

static Value visit_lambda(Walk *w, TSNode n, const CsType *const *params, int count) {
    int kid_total;
    int base = push_kids(w, n, &kid_total);
    TSNode list = kid_in_field(w, base, kid_total, F_parameters);
    TSNode body = kid_in_field(w, base, kid_total, F_body);
    bool is_async = false;
    for (int i = base; i < base + kid_total; i++) {
        is_async |= w->kids[i].kind == K_async ||
                    (w->kids[i].kind == K_modifier && cs_str_eq(text_of(w, w->kids[i].n), "async"));
    }
    if (ts_node_is_null(body)) {
        body = kid_of_kind(w, base, kid_total, K_block);
    }
    w->kid_count = base;
    int locals = w->local_count;
    if (!ts_node_is_null(list)) {
        if (kind_of(list) == K_parameter_list) {
            bind_params(w, list, params, count);
        } else {
            declare(w, text_of(w, list), count > 0 ? params[0] : &cs_unknown);
        }
    }
    const CsType *result = &cs_unknown;
    if (!ts_node_is_null(body)) {
        const CsType **outer = w->returned;
        const CsType *outer_return = w->return_type;
        w->return_type = NULL;
        if (kind_of(body) == K_block) {
            w->returned = &result;
            visit(w, body);
        } else {
            w->returned = NULL;
            result = visit(w, body).t;
        }
        w->returned = outer;
        w->return_type = outer_return;
    }
    w->local_count = locals;
    if (is_async) {
        result = cs_external(w->a, "Task", result);
    }
    return value_of(result);
}

/* ── statements ────────────────────────────────────────────────── */

/* The one method an expression names, for a delegate variable. */
static const char *single_target(Walk *w, Value v) {
    return v.form == IS_METHODS && v.member >= 0 ? member_qn(w, v.member) : NULL;
}

static const CsType *awaited(const CsType *t) {
    if (t->kind == CS_EXTERNAL && (cs_str_eq(t->name, "Task") || cs_str_eq(t->name, "ValueTask") ||
                                   cs_str_eq(t->name, "ConfiguredTaskAwaitable"))) {
        return t->argc ? t->args[0] : &cs_unknown;
    }
    return t;
}

/* `await a?.B()` parses with the await around `a` alone; the value is what the whole call yields when awaited. */
static const CsType *settled(Walk *w, TSNode n, const CsType *t) {
    CsStr text = text_of(w, n);
    return kind_of(n) != K_await_expression && text.n > 6 && strncmp(text.s, "await ", 6) == 0 ? awaited(t) : t;
}

static void visit_variables(Walk *w, TSNode n) {
    int count;
    int base = push_kids(w, n, &count);
    TSNode type = kid_in_field(w, base, count, F_type);
    if (!ts_node_is_null(type) && kind_of(type) == K_ref_type) {
        type = child_in_field(w, type, F_type);
    }
    bool var = is_var(w, type);
    const CsType *declared = var ? NULL : type_at(w, type);
    for (int i = 0; i < count; i++) {
        if (w->kids[base + i].kind != K_variable_declarator) {
            continue;
        }
        int inner;
        int first = push_kids(w, w->kids[base + i].n, &inner);
        TSNode name = kid_in_field(w, first, inner, F_name);
        TSNode tuple = kid_of_kind(w, first, inner, K_tuple_pattern);
        TSNode value = {0};
        for (int k = first; k < first + inner; k++) {
            if (w->kids[k].named && w->kids[k].field != F_name && w->kids[k].kind != K_tuple_pattern) {
                value = w->kids[k].n;
            }
        }
        w->kid_count = first;
        Value v = ts_node_is_null(value) ? k_nothing : visit_for(w, value, declared);
        const CsType *t = var ? settled(w, value.id ? value : n, v.t) : declared;
        if (!ts_node_is_null(tuple)) {
            int parts;
            int from = push_kids(w, tuple, &parts);
            int at = 0;
            for (int k = 0; k < parts; k++) {
                if (w->kids[from + k].kind == K_identifier) {
                    declare(w, text_of(w, w->kids[from + k].n),
                            t->kind == CS_TUPLE && at < t->argc ? t->args[at] : &cs_unknown);
                    at++;
                }
            }
            w->kid_count = from;
        } else if (!ts_node_is_null(name)) {
            int local = declare(w, text_of(w, name), t);
            if (local >= 0) {
                w->locals[local].target = single_target(w, v);
            }
        }
    }
    w->kid_count = base;
}

/* `var (a, b)`, `(string a, int b)`: names for the parts of a value. */
static void bind_tuple(Walk *w, TSNode n, const CsType *t) {
    int count;
    int base = push_kids(w, n, &count);
    int at = 0;
    for (int i = 0; i < count; i++) {
        Kid k = w->kids[base + i];
        if (!k.named) {
            continue;
        }
        const CsType *part = &cs_unknown;
        if (t->kind == CS_TUPLE || (t->kind == CS_EXTERNAL && cs_str_eq(t->name, "KeyValuePair"))) {
            part = at < t->argc ? t->args[at] : &cs_unknown;
        }
        at++;
        if (k.kind == K_identifier) {
            declare(w, text_of(w, k.n), part);
        } else if (k.kind == K_tuple_pattern || k.kind == K_parenthesized_variable_designation) {
            bind_tuple(w, k.n, part);
        } else if (k.kind == K_argument) {
            TSNode decl = child_of(w, k.n, K_declaration_expression);
            if (!ts_node_is_null(decl)) {
                TSNode type = child_in_field(w, decl, F_type);
                TSNode name = child_in_field(w, decl, F_name);
                if (!ts_node_is_null(name)) {
                    declare(w, text_of(w, name), is_var(w, type) ? part : type_at(w, type));
                }
            } else {
                visit(w, k.n);
            }
        }
    }
    w->kid_count = base;
}

static void visit_foreach(Walk *w, TSNode n) {
    int count;
    int base = push_kids(w, n, &count);
    TSNode type = kid_in_field(w, base, count, F_type);
    TSNode left = kid_in_field(w, base, count, F_left);
    TSNode right = kid_in_field(w, base, count, F_right);
    TSNode body = kid_in_field(w, base, count, F_body);
    w->kid_count = base;
    int locals = w->local_count;
    const CsType *item = NULL;
    if (!ts_node_is_null(right)) {
        const CsType *t = settled(w, right, visit(w, right).t);
        item = item_of(w, t);
        if (!item && t->kind == CS_PROJECT) {
            Hit hit = find_member(w, t, cs_str("GetEnumerator"), NULL, false);
            item = hit.member >= 0 ? item_of(w, type_in_owner(w, hit.member, hit.owner)) : NULL;
        }
    }
    item = item ? item : &cs_unknown;
    if (!ts_node_is_null(left)) {
        if (kind_of(left) == K_identifier) {
            declare(w, text_of(w, left), is_var(w, type) ? item : type_at(w, type));
        } else {
            bind_tuple(w, left, item);
        }
    }
    w->branch++;
    if (!ts_node_is_null(body)) {
        visit(w, body);
    }
    w->branch--;
    w->local_count = locals;
}

static void visit_assignment(Walk *w, TSNode n, Value *result) {
    TSNode left = child_in_field(w, n, F_left);
    TSNode right = child_in_field(w, n, F_right);
    if (ts_node_is_null(left) || ts_node_is_null(right)) {
        return;
    }
    if (kind_of(left) == K_tuple_expression || kind_of(left) == K_tuple_pattern) {
        const CsType *t = settled(w, right, visit(w, right).t);
        bind_tuple(w, left, t);
        *result = value_of(t);
        return;
    }
    if (kind_of(left) == K_declaration_expression) { /* `var (a, b) = ...` */
        const CsType *t = settled(w, right, visit(w, right).t);
        TSNode names = child_of(w, left, K_parenthesized_variable_designation);
        if (ts_node_is_null(names)) {
            names = child_of(w, left, K_tuple_pattern);
        }
        if (!ts_node_is_null(names)) {
            bind_tuple(w, names, t);
        }
        *result = value_of(t);
        return;
    }
    Local *assigned = kind_of(left) == K_identifier ? find_local(w, text_of(w, left)) : NULL;
    const CsType *target = assigned ? assigned->type : visit(w, left).t;
    Value v = visit_for(w, right, target);
    *result = v;
    if (kind_of(left) == K_identifier) {
        Local *local = find_local(w, text_of(w, left));
        if (local && !local->function) {
            /* Assigned under a condition, the variable may still hold the old method. */
            local->target = w->branch == local->branch ? single_target(w, v) : NULL;
        }
    }
}

static void visit_function_body(Walk *w, TSNode n, const CsType *returns) {
    TSNode body = child_in_field(w, n, F_body);
    if (ts_node_is_null(body)) {
        body = child_of(w, n, K_block);
    }
    if (ts_node_is_null(body)) {
        body = child_of(w, n, K_arrow_expression_clause);
    }
    if (ts_node_is_null(body)) {
        return;
    }
    const CsType *outer = w->return_type;
    const CsType **returned = w->returned;
    w->return_type = returns;
    w->returned = NULL;
    visit(w, body);
    w->return_type = outer;
    w->returned = returned;
}

/* The type parameters of a method or local function, when it has some, join the place. */
static const CsMember *generic_scope(Walk *w, TSNode n) {
    TSNode list = child_of(w, n, K_type_parameter_list);
    if (ts_node_is_null(list)) {
        return w->at.member;
    }
    CsMember *m = cbm_arena_calloc(w->a, sizeof(*m));
    if (!m) {
        return w->at.member;
    }
    cs_generic_names(w->a, w->src, n, &m->tparams, &m->limits);
    return m;
}

static void visit_local_function(Walk *w, TSNode n) {
    int locals = w->local_count;
    const CsMember *outer = w->at.member;
    w->at.member = generic_scope(w, n);
    TSNode params = child_in_field(w, n, F_parameters);
    if (!ts_node_is_null(params)) {
        bind_params(w, params, NULL, 0);
    }
    visit_function_body(w, n, awaited(type_at(w, child_in_field(w, n, F_type))));
    w->at.member = outer;
    w->local_count = locals;
}

static void visit_children(Walk *w, TSNode n) {
    int count;
    int base = push_kids(w, n, &count);
    for (int i = 0; i < count; i++) {
        if (w->kids[base + i].named) {
            visit(w, w->kids[base + i].n);
        }
    }
    w->kid_count = base;
}

static void visit_block(Walk *w, TSNode n) {
    int count;
    int base = push_kids(w, n, &count);
    int locals = w->local_count;
    /* Local functions can be called above their declaration. */
    for (int i = 0; i < count; i++) {
        if (w->kids[base + i].kind == K_local_function_statement) {
            TSNode fn = w->kids[base + i].n;
            TSNode name = child_in_field(w, fn, F_name);
            if (!ts_node_is_null(name)) {
                const CsMember *outer = w->at.member;
                w->at.member = generic_scope(w, fn);
                int at = declare(w, text_of(w, name), type_at(w, child_in_field(w, fn, F_type)));
                w->at.member = outer;
                if (at >= 0) {
                    w->locals[at].function = true;
                }
            }
        }
    }
    for (int i = 0; i < count; i++) {
        if (w->kids[base + i].named) {
            visit(w, w->kids[base + i].n);
        }
    }
    w->kid_count = base;
    w->local_count = locals;
}

/* A statement that runs its parts under a condition. */
static void visit_branches(Walk *w, TSNode n, bool own_scope) {
    int locals = w->local_count;
    w->branch++;
    visit_children(w, n);
    w->branch--;
    if (own_scope) {
        w->local_count = locals;
    }
}

static Value visit_switch_expression(Walk *w, TSNode n) {
    int count;
    int base = push_kids(w, n, &count);
    const CsType *input = &cs_unknown;
    const CsType *result = &cs_unknown;
    for (int i = 0; i < count; i++) {
        Kid k = w->kids[base + i];
        if (!k.named) {
            continue;
        }
        if (k.kind != K_switch_expression_arm) {
            input = visit(w, k.n).t;
            continue;
        }
        int locals = w->local_count;
        int inner;
        int first = push_kids(w, k.n, &inner);
        int last = first + inner - 1;
        for (int j = first; j <= last; j++) {
            Kid part = w->kids[j];
            if (!part.named) {
                continue;
            }
            if (j == first) {
                bind_pattern(w, part.n, input);
            } else {
                const CsType *t = visit(w, part.n).t;
                if (j == last && result->kind == CS_UNKNOWN) {
                    result = t;
                }
            }
        }
        w->kid_count = first;
        w->local_count = locals;
    }
    w->kid_count = base;
    return value_of(result);
}

static void visit_switch_statement(Walk *w, TSNode n) {
    int locals = w->local_count;
    TSNode value = child_in_field(w, n, F_value);
    TSNode body = child_in_field(w, n, F_body);
    const CsType *input = ts_node_is_null(value) ? &cs_unknown : visit(w, value).t;
    int count = 0;
    int base = w->kid_count;
    if (!ts_node_is_null(body)) {
        base = push_kids(w, body, &count);
    }
    w->branch++;
    for (int i = 0; i < count; i++) {
        if (w->kids[base + i].kind != K_switch_section) {
            continue;
        }
        int inner;
        int first = push_kids(w, w->kids[base + i].n, &inner);
        for (int j = first; j < first + inner; j++) {
            Kid k = w->kids[j];
            if (k.kind == K_declaration_pattern || k.kind == K_recursive_pattern || k.kind == K_var_pattern) {
                bind_pattern(w, k.n, input);
            } else if (k.named) {
                visit(w, k.n);
            }
        }
        w->kid_count = first;
    }
    w->branch--;
    w->kid_count = base;
    w->local_count = locals;
}

/* ── queries ───────────────────────────────────────────────────── */

static Value visit_query(Walk *w, TSNode n) {
    int count;
    int base = push_kids(w, n, &count);
    int locals = w->local_count;
    const CsType *result = &cs_unknown;
    for (int i = 0; i < count; i++) {
        Kid k = w->kids[base + i];
        if (!k.named) {
            continue;
        }
        if (k.kind == K_identifier) { /* `into x` */
            declare(w, text_of(w, k.n), result);
            continue;
        }
        if (k.kind != K_from_clause && k.kind != K_let_clause && k.kind != K_join_clause && k.kind != K_select_clause &&
            k.kind != K_group_clause) {
            visit_children(w, k.n);
            continue;
        }
        int inner;
        int first = push_kids(w, k.n, &inner);
        TSNode name = {0};
        TSNode type = kid_in_field(w, first, inner, F_type);
        const CsType *seen[2] = {&cs_unknown, &cs_unknown};
        int values = 0;
        bool names = k.kind == K_from_clause || k.kind == K_let_clause || k.kind == K_join_clause;
        for (int j = first; j < first + inner; j++) {
            Kid part = w->kids[j];
            if (!part.named || part.field == F_type) {
                continue;
            }
            if (names && ts_node_is_null(name) && part.kind == K_identifier) {
                name = part.n;
                continue;
            }
            const CsType *t = visit(w, part.n).t;
            if (values == 0 && !ts_node_is_null(name)) { /* the source, before the rest of a join uses the name */
                const CsType *item = k.kind == K_let_clause ? t : item_of(w, t);
                declare(w, text_of(w, name), !ts_node_is_null(type) ? type_at(w, type) : item);
            }
            if (values < 2) {
                seen[values++] = t;
            }
        }
        w->kid_count = first;
        if (k.kind == K_select_clause) {
            result = seen[0];
        } else if (k.kind == K_group_clause) {
            const CsType *pair[2] = {seen[1], seen[0]};
            const CsType *group = cs_tuple(w->a, pair, (CsStr[2]){{"Key", 3}, {"", 0}}, 2);
            if (group->kind == CS_TUPLE) {
                ((CsType *)group)->kind = CS_EXTERNAL;
                ((CsType *)group)->name = cs_str("IGrouping");
            }
            result = group;
        }
    }
    w->kid_count = base;
    w->local_count = locals;
    return value_of(sequence(w, result));
}

static Value visit_anonymous_object(Walk *w, TSNode n) {
    int count;
    int base = push_kids(w, n, &count);
    const CsType *types[MAX_TYPE_ARGS * 3];
    CsStr names[MAX_TYPE_ARGS * 3];
    int found = 0;
    for (int i = 0; i < count; i++) {
        Kid k = w->kids[base + i];
        if (!k.named) {
            continue;
        }
        CsStr name = text_of(w, k.n);
        if (k.kind == K_identifier && i + 1 < count && ts_node_end_byte(w->kids[base + i + 1].n) -
                                                               ts_node_start_byte(w->kids[base + i + 1].n) == 1 &&
            w->src[ts_node_start_byte(w->kids[base + i + 1].n)] == '=') {
            i += 2;
            if (i >= count) {
                break;
            }
        } else {
            while (name.n > 0 && memchr(name.s, '.', (size_t)name.n)) {
                name.s++;
                name.n--;
            }
        }
        const CsType *t = visit(w, w->kids[base + i].n).t;
        if (found < MAX_TYPE_ARGS * 3) {
            types[found] = t;
            names[found++] = name;
        }
    }
    w->kid_count = base;
    return value_of(cs_tuple(w->a, types, names, found));
}

/* ── expressions ───────────────────────────────────────────────── */

static Value visit_binary(Walk *w, TSNode n) {
    int count;
    int base = push_kids(w, n, &count);
    TSNode left = kid_in_field(w, base, count, F_left);
    TSNode right = kid_in_field(w, base, count, F_right);
    CsStr op = {"", 0};
    for (int i = base; i < base + count; i++) {
        if (!w->kids[i].named) {
            op = text_of(w, w->kids[i].n);
        }
    }
    w->kid_count = base;
    const CsType *l = ts_node_is_null(left) ? &cs_unknown : visit(w, left).t;
    const CsType *r = ts_node_is_null(right) ? &cs_unknown : visit_for(w, right, l).t;
    static const char *const logical[] = {"==", "!=", "<", ">", "<=", ">=", "&&", "||"};
    for (size_t i = 0; i < sizeof(logical) / sizeof(logical[0]); i++) {
        if (cs_str_eq(op, logical[i])) {
            return value_of(cs_external(w->a, "Boolean", NULL));
        }
    }
    bool text = r->kind == CS_EXTERNAL && cs_str_eq(r->name, "String") && cs_str_eq(op, "+");
    return value_of(l->kind == CS_UNKNOWN || text ? r : l);
}

static Value visit_expression(Walk *w, TSNode n, int kind) {
    switch (kind) {
    case K_identifier:
    case K_generic_name:
        return visit_name(w, n);
    case K_predefined_type:
    case K_qualified_name:
        return type_value(type_at(w, n));
    case K_alias_qualified_name: {
        TSNode name = child_in_field(w, n, F_name);
        CsPlace top = {.file = w->at.file, .ns = 0, .decl = -1};
        const CsType *t = cs_project_type(w->w, w->a, &top, text_of(w, n));
        int ns = t || ts_node_is_null(name) ? -1 : cs_ns_find(w->w, text_of(w, name));
        if (ns >= 0) {
            return (Value){.t = &cs_unknown, .form = IS_NAMESPACE, .ns = ns, .member = -1};
        }
        return type_value(t ? t : cs_new_type(w->a, CS_EXTERNAL, -1, text_of(w, ts_node_is_null(name) ? n : name),
                                              NULL, 0));
    }
    case K_this:
        return value_of(w->self);
    case K_base:
        return value_of(w->self);
    case K_invocation_expression:
        return visit_call(w, n);
    case K_member_access_expression:
    case K_conditional_access_expression: {
        TSNode recv;
        TSNode name;
        if (split_access(w, n, &recv, &name)) {
            return member_of(w, n, visit(w, recv), name, kind_of(recv) == K_base);
        }
        if (ts_node_is_null(recv)) {
            visit_children(w, n);
            return k_nothing;
        }
        const CsType *t = visit(w, recv).t; /* a?[i] */
        TSNode index = child_of(w, n, K_element_binding_expression);
        if (!ts_node_is_null(index)) {
            visit_children(w, index);
        }
        return value_of(element_of(w, t));
    }
    case K_element_access_expression: {
        TSNode recv = child_in_field(w, n, F_expression);
        TSNode index = child_of(w, n, K_bracketed_argument_list);
        const CsType *t = ts_node_is_null(recv) ? &cs_unknown : visit(w, recv).t;
        if (!ts_node_is_null(index)) {
            visit(w, index);
        }
        return value_of(element_of(w, t));
    }
    case K_object_creation_expression: {
        const CsType *t = type_at(w, child_in_field(w, n, F_type));
        Args args = {0};
        read_args(w, child_in_field(w, n, F_arguments), &args);
        report_constructor(w, n, t, &args, false);
        TSNode init = child_in_field(w, n, F_initializer);
        if (!ts_node_is_null(init)) {
            /* `{ Name = value }` names members of the new object, not of the place. */
            int count;
            int base = push_kids(w, init, &count);
            for (int i = 0; i < count; i++) {
                Kid k = w->kids[base + i];
                if (k.kind == K_assignment_expression) {
                    TSNode left = child_in_field(w, k.n, F_left);
                    TSNode right = child_in_field(w, k.n, F_right);
                    const CsType *target = &cs_unknown;
                    if (!ts_node_is_null(left) && kind_of(left) == K_identifier) {
                        target = member_of(w, left, value_of(t), left, false).t;
                    } else if (!ts_node_is_null(left)) {
                        visit(w, left);
                        target = element_of(w, t);
                    }
                    if (!ts_node_is_null(right)) {
                        visit_for(w, right, target);
                    }
                } else if (k.named) {
                    visit_for(w, k.n, item_of(w, t));
                }
            }
            w->kid_count = base;
        }
        for (int i = 0; i < args.seen; i++) {
            if (args.late[i]) {
                const CsType *target = constructor_param(w, t, &args, i);
                visit_for(w, args.nodes[i], target);
            }
        }
        return value_of(t);
    }
    case K_implicit_object_creation_expression:
        return visit_new(w, n, NULL);
    case K_array_creation_expression: {
        const CsType *t = type_at(w, child_in_field(w, n, F_type));
        int count;
        int base = push_kids(w, n, &count);
        for (int i = 0; i < count; i++) {
            Kid k = w->kids[base + i];
            if (k.kind == K_initializer_expression) {
                visit_for(w, k.n, t);
            } else if (k.named) {
                visit_children(w, k.n); /* the sizes: `new int[Count()]` */
            }
        }
        w->kid_count = base;
        return value_of(t);
    }
    case K_implicit_array_creation_expression: {
        TSNode init = child_of(w, n, K_initializer_expression);
        const CsType *item = &cs_unknown;
        if (!ts_node_is_null(init)) {
            int count;
            int base = push_kids(w, init, &count);
            for (int i = 0; i < count; i++) {
                if (w->kids[base + i].named) {
                    const CsType *t = visit(w, w->kids[base + i].n).t;
                    item = item->kind == CS_UNKNOWN ? t : item;
                }
            }
            w->kid_count = base;
        }
        return value_of(cs_external(w->a, "Array", item));
    }
    case K_anonymous_object_creation_expression:
        return visit_anonymous_object(w, n);
    case K_string_literal:
    case K_verbatim_string_literal:
    case K_raw_string_literal:
        return value_of(cs_external(w->a, "String", NULL));
    case K_interpolated_string_expression:
        visit_children(w, n);
        return value_of(cs_external(w->a, "String", NULL));
    case K_character_literal:
        return value_of(cs_external(w->a, "Char", NULL));
    case K_integer_literal:
        return value_of(cs_external(w->a, "Int32", NULL));
    case K_real_literal:
        return value_of(cs_external(w->a, "Double", NULL));
    case K_boolean_literal:
        return value_of(cs_external(w->a, "Boolean", NULL));
    case K_cast_expression: {
        const CsType *t = type_at(w, child_in_field(w, n, F_type));
        TSNode value = child_in_field(w, n, F_value);
        if (!ts_node_is_null(value)) {
            visit_for(w, value, t);
        }
        return value_of(t);
    }
    case K_as_expression: {
        TSNode left = child_in_field(w, n, F_left);
        if (!ts_node_is_null(left)) {
            visit(w, left);
        }
        return value_of(type_at(w, child_in_field(w, n, F_right)));
    }
    case K_is_expression:
    case K_is_pattern_expression: {
        TSNode left = child_in_field(w, n, kind == K_is_expression ? F_left : F_expression);
        TSNode pattern = child_in_field(w, n, F_pattern);
        const CsType *t = ts_node_is_null(left) ? &cs_unknown : visit(w, left).t;
        if (!ts_node_is_null(pattern)) {
            bind_pattern(w, pattern, t);
        }
        return value_of(cs_external(w->a, "Boolean", NULL));
    }
    case K_await_expression: {
        const CsType *t = &cs_unknown;
        int count;
        int base = push_kids(w, n, &count);
        for (int i = 0; i < count; i++) {
            if (w->kids[base + i].named) {
                t = visit(w, w->kids[base + i].n).t;
            }
        }
        w->kid_count = base;
        return value_of(awaited(t));
    }
    case K_binary_expression:
        return visit_binary(w, n);
    case K_assignment_expression: {
        Value v = k_nothing;
        visit_assignment(w, n, &v);
        return v;
    }
    case K_conditional_expression: {
        TSNode test = child_in_field(w, n, F_condition);
        TSNode yes = child_in_field(w, n, F_consequence);
        TSNode no = child_in_field(w, n, F_alternative);
        if (!ts_node_is_null(test)) {
            visit(w, test);
        }
        const CsType *a = ts_node_is_null(yes) ? &cs_unknown : visit(w, yes).t;
        const CsType *b = ts_node_is_null(no) ? &cs_unknown : visit_for(w, no, a).t;
        return value_of(a->kind == CS_UNKNOWN ? b : a);
    }
    case K_switch_expression:
        return visit_switch_expression(w, n);
    case K_tuple_expression: {
        int count;
        int base = push_kids(w, n, &count);
        CsStr names[MAX_ARGS_SEEN];
        const CsType *types[MAX_ARGS_SEEN];
        int found = 0;
        for (int i = 0; i < count; i++) {
            if (w->kids[base + i].kind != K_argument) {
                continue;
            }
            TSNode part = w->kids[base + i].n;
            TSNode name = child_in_field(w, part, F_name);
            int inner;
            int first = push_kids(w, part, &inner);
            const CsType *t = &cs_unknown;
            CsStr own = {"", 0};
            for (int j = first; j < first + inner; j++) {
                if (w->kids[j].named && w->kids[j].field != F_name) {
                    t = visit(w, w->kids[j].n).t;
                    own = w->kids[j].kind == K_identifier ? text_of(w, w->kids[j].n) : own;
                }
            }
            w->kid_count = first;
            if (found < MAX_ARGS_SEEN) {
                types[found] = t;
                names[found++] = ts_node_is_null(name) ? own : text_of(w, name);
            }
        }
        w->kid_count = base;
        return value_of(cs_tuple(w->a, types, names, found));
    }
    case K_lambda_expression:
    case K_anonymous_method_expression:
        visit_lambda(w, n, NULL, 0);
        return k_nothing;
    case K_typeof_expression:
        return value_of(cs_external(w->a, "Type", NULL));
    case K_default_expression:
        return value_of(type_at(w, child_in_field(w, n, F_type)));
    case K_declaration_expression: {
        TSNode type = child_in_field(w, n, F_type);
        TSNode name = child_in_field(w, n, F_name);
        const CsType *t = is_var(w, type) ? &cs_unknown : type_at(w, type);
        if (!ts_node_is_null(name)) {
            declare(w, text_of(w, name), t);
        }
        return value_of(t);
    }
    case K_query_expression:
        return visit_query(w, n);
    case K_with_expression: {
        const CsType *t = &cs_unknown;
        int count;
        int base = push_kids(w, n, &count);
        for (int i = 0; i < count; i++) {
            Kid k = w->kids[base + i];
            if (k.kind == K_with_initializer) { /* Name = value */
                int inner;
                int first = push_kids(w, k.n, &inner);
                bool past = false;
                for (int j = first; j < first + inner; j++) {
                    if (w->kids[j].named && past) {
                        visit(w, w->kids[j].n);
                    }
                    past |= !w->kids[j].named;
                }
                w->kid_count = first;
            } else if (k.named) {
                t = visit(w, k.n).t;
            }
        }
        w->kid_count = base;
        return value_of(t);
    }
    case K_parenthesized_expression:
    case K_checked_expression:
    case K_ref_expression:
    case K_prefix_unary_expression:
    case K_postfix_unary_expression: {
        Value v = k_nothing;
        int count;
        int base = push_kids(w, n, &count);
        for (int i = 0; i < count; i++) {
            if (w->kids[base + i].named) {
                v = visit(w, w->kids[base + i].n);
            }
        }
        w->kid_count = base;
        return v;
    }
    default:
        visit_children(w, n);
        return k_nothing;
    }
}

/* ── declarations ──────────────────────────────────────────────── */

static void visit_type(Walk *w, TSNode n);

static void visit_member(Walk *w, TSNode n, int kind) {
    int locals = w->local_count;
    const char *caller = w->caller;
    const CsMember *outer = w->at.member;
    int count;
    int base = push_kids(w, n, &count);
    TSNode name = kid_in_field(w, base, count, F_name);
    TSNode params = kid_in_field(w, base, count, F_parameters);
    TSNode type = kid_in_field(w, base, count, F_type);
    TSNode returns = kid_in_field(w, base, count, F_returns);
    TSNode init = kid_of_kind(w, base, count, K_constructor_initializer);
    w->kid_count = base;
    const char *owner = w->at.decl >= 0 ? w->w->decls[w->at.decl].qn : w->module;
    if (!ts_node_is_null(name) && kind != K_property_declaration && kind != K_event_declaration) {
        CsStr s = text_of(w, name);
        w->caller = cbm_arena_sprintf(w->a, "%s.%.*s", owner, s.n, s.s);
    }
    if (kind == K_method_declaration) {
        w->at.member = generic_scope(w, n);
    }
    if (!ts_node_is_null(params)) {
        bind_params(w, params, NULL, 0);
    }
    const CsType *result = kind == K_constructor_declaration ? NULL
                                                             : type_at(w, ts_node_is_null(returns) ? type : returns);
    if (!ts_node_is_null(init)) {
        Args args = {0};
        read_args(w, child_of(w, init, K_argument_list), &args);
        bool to_base = !ts_node_is_null(child_of(w, init, K_base));
        if (to_base && w->self->kind == CS_PROJECT) {
            TypeQueue q = {.count = 0};
            queue_bases(w, &q, w->self);
            for (int i = 0; i < q.count; i++) {
                if (q.list[i]->kind == CS_PROJECT && w->w->decls[q.list[i]->decl].kind == CS_DECL_CLASS) {
                    report_constructor(w, init, q.list[i], &args, true);
                    break;
                }
            }
        }
        for (int i = 0; i < args.seen; i++) {
            if (args.late[i]) {
                visit(w, args.nodes[i]);
            }
        }
    }
    if (kind == K_property_declaration || kind == K_indexer_declaration || kind == K_event_declaration) {
        declare(w, cs_str("value"), result);
        const CsType *outer_return = w->return_type;
        w->return_type = result;
        base = push_kids(w, n, &count);
        for (int i = 0; i < count; i++) {
            Kid k = w->kids[base + i];
            if (k.kind == K_accessor_list || k.kind == K_arrow_expression_clause) {
                visit(w, k.n);
            } else if (k.field == F_value && k.kind != K_arrow_expression_clause) {
                visit_for(w, k.n, result);
            }
        }
        w->kid_count = base;
        w->return_type = outer_return;
    } else {
        visit_function_body(w, n, result ? awaited(result) : NULL);
    }
    w->at.member = outer;
    w->caller = caller;
    w->local_count = locals;
}

/* Also those between `#if` and `#endif`. */
static void visit_extension_members(Walk *w, TSNode body, int depth) {
    int count;
    int base = push_kids(w, body, &count);
    for (int i = 0; i < count; i++) {
        Kid k = w->kids[base + i];
        if (k.kind != K_local_function_statement) {
            if (k.named && k.kind == K_other && depth < 8) {
                visit_extension_members(w, k.n, depth + 1);
            }
            continue;
        }
        TSNode name = child_in_field(w, k.n, F_name);
        if (!ts_node_is_null(name)) {
            CsStr s = text_of(w, name);
            w->caller = cbm_arena_sprintf(w->a, "%s.%.*s", w->at.decl >= 0 ? w->w->decls[w->at.decl].qn : w->module,
                                          s.n, s.s);
        }
        visit_local_function(w, k.n);
    }
    w->kid_count = base;
}

/* The members of a C# 14 extension block are methods of the type; the grammar takes them for local functions. */
static bool visit_extension_block(Walk *w, TSNode n) {
    TSNode name = child_in_field(w, n, F_name);
    TSNode body = child_of(w, n, K_block);
    if (ts_node_is_null(name) || ts_node_is_null(body) || !cs_str_eq(text_of(w, name), "extension")) {
        return false;
    }
    int locals = w->local_count;
    const char *caller = w->caller;
    TSNode params = child_in_field(w, n, F_parameters);
    if (!ts_node_is_null(params)) {
        bind_params(w, params, NULL, 0);
    }
    visit_extension_members(w, body, 0);
    w->caller = caller;
    w->local_count = locals;
    return true;
}

static const CsType *self_type(Walk *w, int decl) {
    const CsDecl *d = &w->w->decls[decl];
    const CsType *args[MAX_TYPE_ARGS];
    int count = 0;
    for (const char *p = d->tparams; *p && count < MAX_TYPE_ARGS;) {
        const char *end = strchr(p, ',');
        int len = end ? (int)(end - p) : (int)strlen(p);
        args[count++] = cs_type_of_text(w->w, w->a, &w->at, (CsStr){p, len});
        p += len + (end != NULL);
    }
    const CsType **own = count ? cbm_arena_alloc(w->a, (size_t)count * sizeof(*own)) : NULL;
    if (own) {
        memcpy(own, args, (size_t)count * sizeof(*own));
    }
    return cs_new_type(w->a, CS_PROJECT, decl, cs_str(d->name), own, count);
}

static void visit_type(Walk *w, TSNode n) {
    TSNode name = child_in_field(w, n, F_name);
    TSNode body = child_in_field(w, n, F_body);
    if (ts_node_is_null(name)) {
        return;
    }
    CsPlace at = w->at;
    const CsType *self = w->self;
    int arity = cbm_csharp_type_arity(n);
    const char *owner = at.decl >= 0 ? w->w->decls[at.decl].qn : w->module;
    CsStr s = text_of(w, name);
    const char *qn = arity ? cbm_arena_sprintf(w->a, "%s.%.*s`%d", owner, s.n, s.s, arity)
                           : cbm_arena_sprintf(w->a, "%s.%.*s", owner, s.n, s.s);
    int decl = qn ? cs_decl_by_qn(w->w, qn) : -1;
    if (decl < 0) {
        return;
    }
    w->at.decl = decl;
    w->at.member = NULL;
    if (w->w->decls[decl].outer < 0 && w->w->decls[decl].ns >= 0) {
        w->at.ns = w->w->decls[decl].ns; /* also when a parse error hid it from the tree */
    }
    w->self = self_type(w, decl);
    TSNode bases = child_of(w, n, K_base_list);
    if (!ts_node_is_null(bases)) { /* `class A(int x) : B(Make(x))` */
        int count;
        int base = push_kids(w, bases, &count);
        for (int i = 0; i < count; i++) {
            Kid k = w->kids[base + i];
            TSNode args = k.kind == K_argument_list                 ? k.n
                          : k.kind == K_primary_constructor_base_type ? child_of(w, k.n, K_argument_list)
                                                                      : (TSNode){0};
            if (!ts_node_is_null(args)) {
                visit(w, args);
            }
        }
        w->kid_count = base;
    }
    if (!ts_node_is_null(body)) {
        visit(w, body);
    }
    w->at = at;
    w->self = self;
}

static Value visit_statement(Walk *w, TSNode n, int kind) {
    switch (kind) {
    case K_block:
        visit_block(w, n);
        break;
    case K_arrow_expression_clause: {
        int count;
        int base = push_kids(w, n, &count);
        for (int i = 0; i < count; i++) {
            if (w->kids[base + i].named) {
                visit_for(w, w->kids[base + i].n, w->return_type);
            }
        }
        w->kid_count = base;
        break;
    }
    case K_variable_declaration:
        visit_variables(w, n);
        break;
    case K_foreach_statement:
        visit_foreach(w, n);
        break;
    case K_for_statement:
    case K_using_statement:
    case K_catch_clause:
    case K_accessor_declaration:
        visit_branches(w, n, true);
        break;
    case K_if_statement:
    case K_while_statement:
    case K_do_statement:
        visit_branches(w, n, false); /* `if (!(x is Foo f)) return;` declares f for what follows */
        break;
    case K_catch_declaration: {
        TSNode name = child_in_field(w, n, F_name);
        if (!ts_node_is_null(name)) {
            declare(w, text_of(w, name), type_at(w, child_in_field(w, n, F_type)));
        }
        break;
    }
    case K_switch_statement:
        visit_switch_statement(w, n);
        break;
    case K_return_statement:
    case K_yield_statement: {
        int count;
        int base = push_kids(w, n, &count);
        for (int i = 0; i < count; i++) {
            if (w->kids[base + i].named) {
                const CsType *target = kind == K_yield_statement && w->return_type ? item_of(w, w->return_type)
                                                                                   : w->return_type;
                TSNode value = w->kids[base + i].n;
                const CsType *t = settled(w, value, visit_for(w, value, target).t);
                if (w->returned && (*w->returned)->kind == CS_UNKNOWN) {
                    *w->returned = t;
                }
            }
        }
        w->kid_count = base;
        break;
    }
    case K_local_function_statement:
        visit_local_function(w, n);
        break;
    default:
        break;
    }
    return k_nothing;
}

static Value visit_namespace(Walk *w, TSNode n, int kind) {
    TSNode name = child_in_field(w, n, F_name);
    TSNode body = child_in_field(w, n, F_body);
    int outer = w->at.ns;
    if (!ts_node_is_null(name)) {
        CsStr s = text_of(w, name);
        const char *full = outer > 0 ? cbm_arena_sprintf(w->a, "%s.%.*s", w->w->ns_names[outer], s.n, s.s) : NULL;
        int ns = cs_ns_find(w->w, full ? cs_str(full) : s);
        w->at.ns = ns >= 0 ? ns : outer;
    }
    if (kind == K_file_scoped_namespace_declaration) {
        visit_children(w, n); /* it stays in force for the declarations after it */
        return k_nothing;
    }
    if (!ts_node_is_null(body)) {
        visit(w, body);
    }
    w->at.ns = outer;
    return k_nothing;
}

static Value visit_any(Walk *w, TSNode n, int kind) {
    switch (kind) {
    case K_block:
    case K_arrow_expression_clause:
    case K_variable_declaration:
    case K_foreach_statement:
    case K_for_statement:
    case K_using_statement:
    case K_catch_clause:
    case K_catch_declaration:
    case K_accessor_declaration:
    case K_if_statement:
    case K_while_statement:
    case K_do_statement:
    case K_switch_statement:
    case K_return_statement:
    case K_yield_statement:
    case K_local_function_statement:
        return visit_statement(w, n, kind);
    case K_namespace_declaration:
    case K_file_scoped_namespace_declaration:
        return visit_namespace(w, n, kind);
    case K_class_declaration:
    case K_struct_declaration:
    case K_record_declaration:
    case K_interface_declaration:
        visit_type(w, n);
        return k_nothing;
    case K_constructor_declaration:
        if (visit_extension_block(w, n)) {
            return k_nothing;
        }
        visit_member(w, n, kind);
        return k_nothing;
    case K_method_declaration:
    case K_destructor_declaration:
    case K_operator_declaration:
    case K_conversion_operator_declaration:
    case K_indexer_declaration:
    case K_property_declaration:
    case K_event_declaration:
        visit_member(w, n, kind);
        return k_nothing;
    case K_using_directive:
    case K_attribute_list:
    case K_delegate_declaration:
    case K_enum_declaration:
    case K_type_parameter_list:
    case K_comment:
    case K_modifier:
        return k_nothing;
    default:
        return visit_expression(w, n, kind);
    }
}

static Value visit(Walk *w, TSNode n) {
    if (w->depth >= MAX_DEPTH) {
        return k_nothing;
    }
    w->depth++;
    Value v = visit_any(w, n, kind_of(n));
    w->depth--;
    return v;
}

/* ── entry points ──────────────────────────────────────────────── */

void cbm_cs_resolve_file(const CsWorld *world, CBMArena *a, const char *source, TSNode root, const char *module_qn,
                         const CBMCallArray *calls, const CBMUsageArray *usages, CBMResolvedCallArray *out,
                         CBMCallArray *synthetic) {
    int file = world ? cs_file_by_module(world, module_qn) : -1;
    if (file < 0) {
        return;
    }
    fill_tables();
    Walk w = {.a = a,
              .src = source,
              .w = world,
              .at = {.file = file, .ns = 0, .decl = -1},
              .self = &cs_unknown,
              .module = module_qn,
              .caller = module_qn,
              .out = out,
              .synthetic = synthetic};
    index_sites(&w, calls, usages);
    visit(&w, root);
    free(w.kids);
    free(w.locals);
}

void cbm_run_cs_lsp(CBMArena *arena, CBMFileResult *result, const char *source, TSNode root) {
    CBMLSPDef facts = {.qualified_name = result->module_qn,
                       .label = CBM_CS_FACTS_LABEL,
                       .embedded_types = result->cs_facts,
                       .lang = CBM_LANG_CSHARP};
    CsWorld *world = result->cs_facts ? cbm_cs_build_world(arena, &facts, 1) : NULL;
    CBMCallArray synthetic = {0};
    cbm_cs_resolve_file(world, arena, source, root, result->module_qn, &result->calls, &result->usages,
                        &result->resolved_calls, &synthetic);
    for (int i = 0; i < synthetic.count; i++) {
        cbm_calls_push(&result->calls, arena, synthetic.items[i]);
    }
}

void cbm_run_cs_lsp_cross(CBMArena *arena, const char *source, int source_len, const char *module_qn,
                          const CsWorld *world, TSTree *cached_tree, const CBMCallArray *calls,
                          const CBMUsageArray *usages, CBMResolvedCallArray *out, CBMCallArray *synthetic) {
    TSTree *tree = cached_tree;
    if (!tree) {
        TSParser *parser = ts_parser_new();
        if (!parser) {
            return;
        }
        ts_parser_set_language(parser, tree_sitter_c_sharp());
        tree = cbm_parse_source(parser, source, (uint32_t)source_len, (TSParseOptions){0});
        ts_parser_delete(parser);
    }
    if (!tree) {
        return;
    }
    cbm_cs_resolve_file(world, arena, source, ts_tree_root_node(tree), module_qn, calls, usages, out, synthetic);
    if (tree != cached_tree) {
        ts_tree_delete(tree);
    }
}
