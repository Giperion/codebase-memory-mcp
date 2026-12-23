/* The C/C++ scanner core. Included by cpp_avx2.c and cpp_sse2.c, which define CPP_SCAN and the instruction set.
 *
 * One pass over the source. At declaration level the text becomes tokens; ';', '{' and '}' end a declaration, which is
 * then taken apart (cpp_declare.h). Everything in brackets is skipped at vector speed and is one token; so are function
 * bodies, which are only looked at for classes afterwards (cpp_local.h). In every state a '#' at the start of a line is
 * a directive (cpp_directives.h) that may save or replace the state, so the skipping loops keep all they know in
 * state_t and return after a directive. */

#include "lang/cpp_simd.h"
#include "lang/cpp_state.h"
#include "lang/cpp_lex.h"
#include "lang/cpp_directives.h"
#include "lang/cpp_declare.h"

/* Width of the blanks at the start of the line of `p`. */
static uint32_t line_indent(scanner_t *s, const char *p) {
    enum { TAB = 4 };
    const char *line = p;
    if (!(p >= s->indent_line && p <= s->indent_at)) {
        while (line > s->src && line[-1] != '\n' && line != s->indent_at) {
            line--;
        }
        s->indent_line = line == s->indent_at ? s->indent_line : line; /* long lines stay cheap */
        s->indent_at = p;
    }
    line = s->indent_line;
    uint32_t width = 0;
    for (; *line == ' ' || *line == '\t'; line++) {
        width += *line == '\t' ? TAB - width % TAB : 1;
    }
    return width;
}

#include "lang/cpp_macro_calls.h"

/* ---- tokens ---- */

static token_t *push_token(scanner_t *s, token_kind_t kind, const char *from, const char *to) {
    state_t *st = &s->st;
    if (st->angles || st->count == MAX_TOKENS) {
        return NULL;
    }
    token_t *t = &s->tokens[st->count];
    t->pos = offset_of(s, from);
    t->end = offset_of(s, to);
    t->kind = (uint8_t)kind;
    t->kw = 0;
    t->ch = 0;
    t->flags = s->line_start ? TF_LINE_START : 0;
    st->count++;
    s->line_start = false;
    return t;
}

static void push_punct(scanner_t *s, char ch, int len) {
    token_t *t = push_token(s, T_PUNCT, s->p, s->p + len);
    if (t) {
        t->ch = ch;
    }
    s->p += len;
}

static const token_t *last_token(const scanner_t *s) {
    return token(s, s->st.count - 1);
}

#include "lang/cpp_objc.h"

static void pop_scope(scanner_t *s);
#include "lang/cpp_repair.h"

/* ---- brackets ---- */

static void close_group(scanner_t *s, const char *end) {
    state_t *st = &s->st;
    s->p = end;
    st->mode = IN_DECLARATION;
    s->line_start = false;
    if (st->group < 0) {
        return;
    }
    token_t *t = &s->tokens[st->group];
    t->end = offset_of(s, end);
    if (t->kind != T_PARENS) {
        return;
    }
    const token_t *before = token(s, (uint32_t)st->group - 1);
    st->in_operator = false;
    uint32_t serial = st->serial;
    if (before->kind == T_NAME) {
        after_call(s);
    }
    bool kept = st->serial == serial && (int32_t)st->count > st->group;
    st->has_group |= kept && !is_kw(token(s, (uint32_t)st->group - 1), KW_ATTR_PAREN);
}

/* The bracket is never closed. Goes on at the first ';' in it. */
static void abandon_group(scanner_t *s, const char *p) {
    uint32_t recover = s->st.recover;
    s->broken = true;
    if (recover && recover != UINT32_MAX) {
        spend(s, p - (s->src + recover));
        p = s->src + recover;
    }
    close_group(s, p);
}

static void skip_group(scanner_t *s) {
    state_t *st = &s->st;
    stop_set_t set = st->open == '(' ? STOP_PARENS : STOP_SQUARES;
    const char *p = s->p;
    while (p < s->end) {
        uint32_t m = stop_mask(p, set);
        for (; m; m &= m - 1) {
            const char *q = p + first_bit(m);
            char c = *q;
            if (c == st->close) {
                if (--st->depth == 0) {
                    close_group(s, q + 1);
                    return;
                }
            } else if (c == st->open) {
                st->depth++;
            } else if (c == '{') {
                st->braces++;
            } else if (c == '}') {
                if (!st->braces) {
                    abandon_group(s, q);
                    return;
                }
                st->braces--;
            } else if (c == ';') {
                if (!st->recover && !st->braces) {
                    st->recover = offset_of(s, q);
                    if (s->budget < 0) {
                        abandon_group(s, q);
                        return;
                    }
                }
            } else if (c == '#') {
                if (starts_line(s, q)) {
                    st->recover = UINT32_MAX; /* a directive is never read twice */
                    s->p = q;
                    read_directive(s);
                    return;
                }
            } else {
                const char *next = skip_literal_or_comment(s, q);
                if (next != q + 1) {
                    p = next;
                    goto reload;
                }
            }
        }
        p += STRIDE;
    reload:;
    }
    abandon_group(s, s->end);
}

static void open_group(scanner_t *s, char open) {
    state_t *st = &s->st;
    const char *bracket = s->p;
    bool attribute = open == '[' && s->p[1] == '[';
    const token_t *t = push_token(s, open == '(' ? T_PARENS : attribute ? T_ATTRIBUTE : T_SQUARES, s->p, s->p + 1);
    st->group = t ? (int32_t)st->count - 1 : -1;
    st->group_frames = s->frames;
    st->mode = IN_GROUP;
    st->open = open;
    st->close = open == '(' ? ')' : ']';
    st->depth = 1;
    st->braces = 0;
    st->recover = 0;
    s->p++;
    if (!s->recovering || is_closed(s, bracket)) {
        skip_group(s);
        return;
    }
    close_group(s, behind_open_bracket(s, bracket));
    if (st->count && (is_name_start(*s->p) || *s->p == '#')) {
        finish_lost(s);
    }
    s->line_start = starts_line(s, s->p);
}

/* ---- bodies and initialisers ---- */

static void end_body(scanner_t *s, const char *end) {
    state_t *st = &s->st;
    s->p = end;
    if (st->body_first >= 0 || st->body_twin >= 0) {
        uint32_t line = line_at(s, offset_of(s, end));
        for (int32_t i = st->body_first; i >= 0 && i <= st->body_last; i++) {
            set_end_line(s, i, line);
            set_end_offset(s, i, offset_of(s, end));
        }
        set_end_line(s, st->body_twin, line);
        set_end_offset(s, st->body_twin, offset_of(s, end));
    }
    new_declaration(s);
}

static void end_braces(scanner_t *s, const char *end) {
    s->p = end;
    s->st.mode = IN_DECLARATION;
    s->line_start = false;
    if (!s->st.angles) {
        push_token(s, T_BRACES, end - 1, end);
    }
}

/* Only when braces do not balance: '}' at `q` is less indented than the function it would leave open. */
static bool closes_outer(scanner_t *s, const char *q) {
    return s->st.depth > 1 && starts_line(s, q) && line_indent(s, q) <= s->st.body_indent;
}

static void skip_braces(scanner_t *s) {
    state_t *st = &s->st;
    bool body = st->mode == IN_BODY;
    const char *p = s->p;
    while (p < s->end) {
        uint32_t m = stop_mask(p, STOP_BRACES);
        for (; m; m &= m - 1) {
            const char *q = p + first_bit(m);
            char c = *q;
            if (c == '{') {
                st->depth++;
            } else if (c == '}') {
                if (s->recovering && body && closes_outer(s, q)) {
                    end_body(s, line_indent(s, q) < st->body_indent ? q : q + 1);
                    return;
                }
                if (--st->depth == 0) {
                    if (body) {
                        end_body(s, q + 1);
                    } else {
                        end_braces(s, q + 1);
                    }
                    return;
                }
            } else if (c == '#') {
                if (starts_line(s, q)) {
                    s->p = q;
                    read_directive(s);
                    return;
                }
            } else {
                const char *next = skip_literal_or_comment(s, q);
                if (next != q + 1) {
                    p = next;
                    goto reload;
                }
            }
        }
        p += STRIDE;
    reload:;
    }
    s->broken = true;
    if (body) {
        end_body(s, s->end);
    } else {
        end_braces(s, s->end);
    }
}

static void start_braces(scanner_t *s) {
    s->st.mode = IN_BRACES;
    s->st.depth = 1;
    s->p++;
}

/* ---- '{' ---- */

/* Parentheses with the parameters of a function, 0 if there are none. */
static uint32_t find_parameters(const scanner_t *s) {
    for (uint32_t i = behind_constraint(s) + 1; i < s->st.count; i++) {
        if (token(s, i)->kind != T_PARENS) {
            continue;
        }
        const token_t *before = token(s, i - 1);
        if (before->kind == T_KEYWORD && (before->kw == KW_ATTR_PAREN || before->kw == KW_TYPE_PAREN)) {
            continue;
        }
        const token_t *next = token(s, i + 1);
        if (next->kind == T_PARENS || !parse_trailer(s, skip_lower_macros(s, i - 1, i + 1)).restart) {
            return i + (next->kind == T_PARENS);
        }
    }
    return 0;
}

/* First "class", "enum", "namespace" ... of the declaration, unless it is the result type of a function. */
static int32_t find_key(const scanner_t *s) {
    for (uint32_t i = behind_constraint(s); i < s->st.count; i++) {
        const token_t *t = token(s, i);
        if (is_type_key(t) || is_kw(t, KW_NAMESPACE)) {
            return (int32_t)i;
        }
        if (is_ch(t, ':') || is_ch(t, '*') || is_ch(t, '&') || t->kind == T_ANGLES ||
            (t->kind == T_PARENS && token(s, i - 1)->kind == T_NAME && !is_caps_name(token(s, i - 1)))) {
            return -1;
        }
    }
    return -1;
}

/* "typedef OOSTRUCT Name {", "RADSTRUCT Name {": a macro for the class key. Returns its index or -1. */
static int32_t find_macro_key(const scanner_t *s) {
    decl_t d = {0};
    uint32_t i = skip_specifiers(s, &d, 0);
    const token_t *t = token(s, i);
    slice_t text = token_text(s, t);
    bool key = ends_with(text, "STRUCT") || ends_with(text, "CLASS") || ends_with(text, "UNION");
    bool head = i + 2 == s->st.count && is_caps_name(t) && token(s, i + 1)->kind == T_NAME;
    return head && (key || d.is_typedef) ? (int32_t)i : -1;
}

/* "MIDL_INTERFACE("...") IFoo : public IUnknown {": bases without a class key. Returns the ':' or 0. */
static uint32_t find_bases(const scanner_t *s) {
    for (uint32_t i = 1; i + 1 < s->st.count; i++) {
        if (is_ch(token(s, i), ':')) {
            const token_t *next = token(s, i + 1);
            bool bases = is_kw(next, KW_ACCESS) || is_kw(next, KW_VIRTUAL);
            return bases && token(s, i - 1)->kind == T_NAME ? i : 0;
        }
    }
    return 0;
}

static void open_type(scanner_t *s, uint32_t key, const head_t *h, decl_t *d) {
    for (uint32_t i = behind_constraint(s); i < key;) {
        uint32_t next = skip_specifier(s, d, i);
        i = next == i ? i + 1 : next; /* a macro: INCLUDES_END <line end> typedef struct { */
    }
    d->end = END_BODY;
    d->is_friend = false;
    bool keyed = is_type_key(token(s, key));
    cbm_sym_kind_t kind = keyed ? type_kind(token(s, key)) : h->has_bases ? CBM_SYM_INTERFACE : CBM_SYM_STRUCT;
    int32_t own = report_type(s, d, kind, h, CBM_SYMF_DEFINITION);
    if (!h->has_name) {
        slice_t none = {0};
        slice_t unnamed = {NULL, 0, token(s, key)->pos};
        own = add_symbol(s, kind, unnamed, none, d->flags | CBM_SYMF_DEFINITION);
    }
    if (own >= 0) {
        s->sink->items[own].decl_offset = declaration_start(s);
        s->sink->items[own].body_offset = offset_of(s, s->p);
    }
    slice_t name = h->has_name ? token_text(s, token(s, h->name.name)) : (slice_t){NULL, 0, 0};
    s->st.is_typedef = d->is_typedef;
    open_class(s, kind == CBM_SYM_ENUM ? IN_ENUM : IN_CLASS, own, name.text, name.len, '}');
    scope_t *scope = top_scope(s);
    scope->non_public = kind == CBM_SYM_CLASS;
    scope->flags = (uint16_t)(d->flags & CBM_SYMF_STATIC);
    s->p++;
    new_declaration(s);
}

/* "namespace A::B {" gives a symbol for each part and one scope. s->p is at the brace, or where it is missing. */
static void open_namespace(scanner_t *s, uint32_t key) {
    int32_t outer = scope_symbol(s);
    int32_t own = -1;
    slice_t none = {0};
    for (uint32_t i = key + 1; i < s->st.count; i++) {
        const token_t *t = token(s, i);
        const token_t *next = token(s, i + 1);
        bool macro = is_caps_name(t) && (next->kind == T_NAME || next->kind == T_PARENS);
        if (t->kind != T_NAME || macro) {
            continue;
        }
        if (own >= 0 && is_caps_name(t) && token(s, i - 1)->kind != T_SCOPE) {
            continue; /* namespace A MACRO { */
        }
        int32_t index = add_symbol(s, CBM_SYM_NAMESPACE, token_text(s, t), none, CBM_SYMF_DEFINITION);
        if (index >= 0) {
            set_parent(s, index, own >= 0 ? own : outer);
            own = index;
        }
    }
    if (own >= 0) {
        s->sink->items[own].decl_offset = token(s, key)->pos;
        s->sink->items[own].body_offset = offset_of(s, s->p);
    }
    scope_t *scope = push_scope(s, IN_NAMESPACE, own, '}');
    scope->indent = s->recovering ? line_indent(s, s->p) : 0;
    s->p += *s->p == '{';
    new_declaration(s);
}

static void open_transparent(scanner_t *s) {
    push_scope(s, IN_NAMESPACE, -1, '}')->indent = s->recovering ? line_indent(s, s->p) : 0;
    s->p++;
    new_declaration(s);
}

/* '{' starts a value or a requires-expression inside the declaration. */
static bool is_expression_brace(const scanner_t *s) {
    const state_t *st = &s->st;
    uint32_t n = st->count;
    const token_t *last = last_token(s);
    if (st->has_equals || is_kw(last, KW_REQUIRES)) {
        return true;
    }
    if (last->kind == T_PARENS && is_kw(token(s, n - 2), KW_REQUIRES)) {
        const token_t *before = token(s, n - 3);
        return is_kw(before, KW_REQUIRES) || is_ch(before, CH_AND) || is_ch(before, CH_OR) || is_ch(before, '!');
    }
    return false;
}

/* The name in front of these parameters has no type: only then can a list of member initialisers follow. */
static bool is_constructor(const scanner_t *s, uint32_t parameters) {
    uint32_t i = parameters;
    while (i > 0 && (token(s, i - 1)->kind == T_SCOPE || token(s, i - 1)->kind == T_ANGLES ||
                     (token(s, i - 1)->kind == T_NAME && (i == parameters || token(s, i)->kind != T_NAME)))) {
        i--;
    }
    return only_prefixes(s, i);
}

/* A{1} in "X() : A{1}, B(2) { ... }"; but not the brace behind "X() : A(1) <line end> PRAGMA_ENABLE_WARNINGS" */
static bool is_member_initialiser(const scanner_t *s, uint32_t parameters) {
    const token_t *last = last_token(s);
    if ((last->kind != T_NAME && last->kind != T_ANGLES) || !is_constructor(s, parameters)) {
        return false;
    }
    if (is_caps_name(last) && (last->flags & TF_LINE_START) && token(s, s->st.count - 2)->kind == T_PARENS) {
        return false;
    }
    for (uint32_t i = parameters + 1; i < s->st.count; i++) {
        if (is_ch(token(s, i), ':')) {
            return true;
        }
    }
    return false;
}

static void open_function(scanner_t *s, uint32_t parameters) {
    if (is_member_initialiser(s, parameters)) {
        start_braces(s);
        return;
    }
    const char *brace = s->p;
    int32_t first = (int32_t)s->sink->count;
    s->repeated = -1;
    finish_declaration(s, END_BODY, offset_of(s, brace));
    s->p = brace;
    int32_t last = (int32_t)s->sink->count - 1;
    if (last < first) {
        first = last = s->repeated;
    }
    start_body(s, first, last);
}

/* "NAMESPACE_BEGIN {", "ABSL_NAMESPACE {" */
static bool is_namespace_macro(const scanner_t *s) {
    const token_t *last = last_token(s);
    return s->st.count == 1 && is_caps_name(last) && contains(s, last, "NAMESPACE");
}

static void open_brace(scanner_t *s) {
    state_t *st = &s->st;
    const token_t *last = last_token(s);
    if (st->angles && !st->template_header) {
        st->angles = 0; /* it was a comparison */
    }
    if (st->angles || in_enum(s) || is_expression_brace(s)) {
        start_braces(s);
        return;
    }
    if (!st->count && !in_class(s) && st->scopes < MAX_SCOPES && holds_declarations(s)) {
        s->broken = true; /* its head is missing: "namespace X" or "class X" */
        if (s->recovering) {
            open_transparent(s);
            return;
        }
    }
    if (!st->count || st->scopes == MAX_SCOPES) {
        start_body(s, -1, -1);
        return;
    }
    if (last->kind == T_STRING && is_kw(token(s, st->count - 2), KW_EXTERN)) {
        open_transparent(s);
        return;
    }
    int32_t key = find_key(s);
    if (key >= 0) {
        decl_t d = {0};
        d.unnamed = -1;
        if (is_kw(token(s, (uint32_t)key), KW_NAMESPACE)) {
            open_namespace(s, (uint32_t)key);
            return;
        }
        head_t h = parse_head(s, &d, (uint32_t)key);
        if (h.complete) {
            open_type(s, (uint32_t)key, &h, &d);
            return;
        }
    }
    uint32_t parameters = find_parameters(s);
    if (parameters) {
        open_function(s, parameters);
        return;
    }
    uint32_t bases = key < 0 ? find_bases(s) : 0;
    if (bases) {
        decl_t d = {0};
        d.unnamed = -1;
        head_t h = {parse_ident(s, bases - 1), true, true, false, false, true};
        open_type(s, bases - 1, &h, &d);
    } else if (key < 0 && find_macro_key(s) >= 0) {
        decl_t d = {0};
        d.unnamed = -1;
        head_t h = {parse_ident(s, st->count - 1), true, true, false, false, false};
        open_type(s, st->count - 2, &h, &d);
    } else if (is_namespace_macro(s)) {
        open_transparent(s);
    } else if (st->count > 1 &&
               (last->kind == T_NAME || last->kind == T_SQUARES || last->kind == T_ANGLES || last->kind == T_NUMBER)) {
        start_braces(s); /* int Count{0}; bool bBit : 1 {false}; */
    } else {
        start_body(s, -1, -1);
    }
}

/* ---- '}' ---- */

/* Behind "struct X { ... }" declarators may follow. */
static void after_type(scanner_t *s, const scope_t *closed) {
    new_declaration(s);
    token_t *t = push_token(s, T_TYPE, s->p, s->p);
    t->pos = t->end = (uint32_t)closed->own;
    s->st.is_typedef = closed->is_typedef;
    s->st.flags = closed->flags;
}

static void pop_scope(scanner_t *s) {
    scope_t closed = s->scopes[--s->st.scopes];
    if (closed.own >= 0 || closed.twin >= 0) {
        uint32_t line = line_at(s, offset_of(s, s->p));
        set_end_line(s, closed.own, line);
        set_end_line(s, closed.twin, line);
        set_end_offset(s, closed.own, offset_of(s, s->p));
        set_end_offset(s, closed.twin, offset_of(s, s->p));
    }
    if (closed.type) {
        after_type(s, &closed);
    } else {
        new_declaration(s);
    }
}

/* Only when braces do not balance: which scopes does the '}' at s->p end, judged by its column? Returns false if it
 * is a stray one. */
static bool fit_scopes(scanner_t *s) {
    if (!starts_line(s, s->p)) {
        return true;
    }
    uint32_t indent = line_indent(s, s->p);
    if (indent > top_scope(s)->indent) {
        return false;
    }
    while (s->st.scopes > 1 && top_scope(s)->indent > indent &&
           s->scopes[s->st.scopes - 2].indent < top_scope(s)->indent) {
        pop_scope(s);
        new_declaration(s);
    }
    return true;
}

static void close_brace(scanner_t *s) {
    s->st.angles = 0;
    if (s->st.count) {
        finish_lost(s);
    }
    bool closed_macro_scope = false; /* also seen: BEGIN_DEFINE_SPEC(...) ... }; */
    while (s->st.scopes && !top_scope(s)->close) {
        close_macro_scope(s);
        closed_macro_scope = true;
    }
    if (!s->st.scopes && closed_macro_scope) {
        new_declaration(s);
        s->p++;
        return;
    }
    if (!s->st.scopes || (s->recovering && !fit_scopes(s))) {
        s->broken = true;
        new_declaration(s);
        s->p++;
        return;
    }
    s->p++;
    pop_scope(s);
}

static void close_paren(scanner_t *s) {
    const scope_t *scope = top_scope(s);
    if (scope && scope->close == ')') {
        s->p++;
        if (s->st.count == 1 && token(s, 0)->kind == T_TYPE) {
            s->st.scopes--; /* PACK(typedef struct { ... }) Name; */
            return;
        }
        finish_lost(s);
        pop_scope(s);
        return;
    }
    s->p++;
}

/* ---- words ---- */

/* A line starts with a word that cannot continue the declaration before it: that one lacks its ';'. */
static void separate_line(scanner_t *s, cpp_kw_t kw) {
    const state_t *st = &s->st;
    if (!s->line_start || !st->count || st->angles || st->quiet) {
        return;
    }
    const token_t *last = last_token(s);
    if (last->kind == T_NAME && !s->plain_c) {
        uint32_t at = st->count - 2;
        while (at > 1 && at < st->count && token(s, at)->kind == T_SCOPE) {
            at -= 2; /* A::B */
        }
        const token_t *key = token(s, at);
        bool head = is_kw(key, KW_NAMESPACE) && !is_kw(token(s, at - 1), KW_USING);
        if (is_type_key(key) || is_kw(key, KW_NAMESPACE)) { /* class X <line end> class Y { */
            if (head && s->recovering && st->scopes < MAX_SCOPES) {
                open_namespace(s, at); /* its brace is missing */
            } else {
                finish_lost(s);
            }
            s->broken |= head;
            return;
        }
    }
    if (!st->has_group && !st->has_equals) {
        return;
    }
    bool complete = last->kind == T_PARENS || last->kind == T_NAME || last->kind == T_NUMBER ||
                    last->kind == T_SQUARES || last->kind == T_BRACES || is_kw(last, KW_TRAIL) || is_kw(last, KW_CV);
    if (complete && !is_kw(token(s, 0), KW_REQUIRES) && !(s->plain_c && kw != KW_TYPEDEF)) {
        finish_lost(s);
    }
}

/* "void f() const NOT_IMPLEMENTED() <line end> void g();": the macro stands for the body of f. */
static void separate_from_macro_body(scanner_t *s) {
    const state_t *st = &s->st;
    if (s->plain_c || st->angles || st->quiet || st->has_equals || st->count < 4 || last_token(s)->kind != T_PARENS ||
        !is_caps_name(token(s, st->count - 2))) {
        return;
    }
    bool function = false;
    for (uint32_t i = behind_constraint(s) + 1; i + 2 < st->count; i++) {
        const token_t *name = token(s, i - 1);
        function |= token(s, i)->kind == T_PARENS && name->kind == T_NAME && !is_caps_name(name);
        if (is_ch(token(s, i), ':')) {
            return; /* X() : a(1), WARNINGS_OFF(4355) <line end> b(this) */
        }
    }
    if (function) {
        finish_lost(s);
    }
}

/* "const" at the start of a line: does a type follow, or did it end the line before? */
static bool starts_type(scanner_t *s, const char *end) {
    bool ignored = false;
    const char *next = skip_space(s, end, &ignored);
    return is_name_start(*next) && cpp_keyword(next, (uint32_t)(name_end(next, s->end) - next), s->plain_c) <= KW_CV;
}

/* "public:", "private slots:" */
static bool read_access(scanner_t *s, const char *word, const char *end) {
    bool ignored = false;
    const char *p = skip_space(s, end, &ignored);
    if (is_word(p, name_end(p, s->end), "slots") || is_word(p, name_end(p, s->end), "Q_SLOTS")) {
        p = skip_space(s, name_end(p, s->end), &ignored);
    }
    if (*p != ':' || p[1] == ':' || !in_class(s)) {
        return false;
    }
    if (s->st.count) {
        finish_lost(s);
    }
    uint32_t i = s->st.scopes; /* also behind the macros of a macro scope */
    s->scopes[i - 1].non_public = word[1] != 'u';
    new_declaration(s);
    s->p = p + 1;
    return true;
}

/* "template <": the parameters are skipped, they are not part of the declaration. */
static bool read_template(scanner_t *s, const char *end) {
    bool ignored = false;
    const char *p = skip_space(s, end, &ignored);
    if (*p != '<' || s->st.angles) {
        return false;
    }
    separate_line(s, KW_TEMPLATE);
    s->st.flags |= CBM_SYMF_TEMPLATE;
    if (!s->st.template_pos) {
        s->st.template_pos = offset_of(s, p);
    }
    s->st.template_header = true;
    s->st.angles = 1;
    s->p = p + 1;
    s->line_start = false;
    return true;
}

/* True if the keyword has been dealt with. */
static bool read_keyword(scanner_t *s, cpp_kw_t kw, const char *word, const char *end) {
    switch (kw) {
    case KW_TEMPLATE:
        return read_template(s, end);
    case KW_ACCESS:
        return !s->st.angles && read_access(s, word, end);
    case KW_NAMESPACE:
    case KW_CLASS:
    case KW_STRUCT:
    case KW_UNION:
    case KW_ENUM:
    case KW_USING:
    case KW_TYPEDEF:
    case KW_STATIC:
    case KW_VIRTUAL:
    case KW_FRIEND:
    case KW_EXPLICIT:
        separate_line(s, kw);
        return false;
    case KW_OPERATOR:
        s->st.in_operator = !s->st.angles;
        return false;
    default:
        return false;
    }
}

static bool is_string_prefix(const char *p, size_t len) {
    return len <= 3 && (p[len - 1] == 'R' || p[len - 1] == 'L' || p[len - 1] == 'u' || p[len - 1] == 'U' ||
                        (len == 2 && p[0] == 'u' && p[1] == '8'));
}

/* "override" and "final" are ordinary names where they cannot end a function or the head of a class. */
static RARE bool is_ordinary_name(scanner_t *s, const char *end) {
    const state_t *st = &s->st;
    const token_t *last = last_token(s);
    bool ignored = false;
    if (st->angles || in_enum(s) || *skip_space(s, end, &ignored) == '(' || is_type_key(last)) {
        return !st->angles;
    }
    if (st->has_group || !st->count || is_caps_name(last)) {
        return false;
    }
    for (uint32_t i = 0; i < st->count; i++) {
        if (is_type_key(token(s, i))) {
            return false;
        }
    }
    return true;
}

static inline void read_word(scanner_t *s) {
    const char *p = s->p;
    block_t v = load_block(p);
    uint32_t others = ~name_mask(v);
    const char *end;
    bool caps;
    if (others) {
        uint32_t len = first_bit(others);
        end = p + len;
        caps = (range_mask(v, 'a', 26) & below(len)) == 0;
    } else {
        end = name_end(p + STRIDE, s->end);
        caps = is_caps(p, (uint32_t)(end - p));
    }
    if (*end == '\\') { /* it may go on in the next line; a keyword is not expected to */
        end = word_end(s, p, s->end);
        caps = is_caps(p, (uint32_t)(end - p));
    }
    if ((*end == '"' || *end == '\'') && is_string_prefix(p, (size_t)(end - p))) {
        s->p = end; /* the quote is read next */
        return;
    }
    cpp_kw_t kw = caps && *p != '_' ? KW_NONE : cpp_keyword(p, (uint32_t)(end - p), s->plain_c);
    if (kw == KW_TRAIL && is_ordinary_name(s, end)) {
        kw = KW_NONE;
    }
    if (kw != KW_NONE && read_keyword(s, kw, p, end)) {
        return;
    }
    if (s->line_start && s->st.has_group &&
        (kw == KW_TYPE || (kw == KW_NONE && !caps) || (kw == KW_CV && starts_type(s, end)))) {
        separate_from_macro_body(s);
    }
    s->p = end;
    token_t *t = push_token(s, kw ? T_KEYWORD : T_NAME, p, end);
    if (t) {
        t->kw = (uint8_t)kw;
        t->flags |= caps && !kw && end - p > 1 ? TF_CAPS : 0;
    }
}

/* ---- single characters ---- */

static void read_number(scanner_t *s) {
    const char *p = s->p;
    while (p < s->end) {
        if (is_name_char(*p) || *p == '.' || (*p == '\'' && is_name_char(p[1]))) {
            bool exponent = (*p | 0x20) == 'e' || (*p | 0x20) == 'p';
            p += exponent && (p[1] == '+' || p[1] == '-') && is_digit(p[2]) ? 2 : 1;
        } else {
            break;
        }
    }
    push_token(s, T_NUMBER, s->p, p);
    s->p = p;
}

/* Among template arguments: "sizeof(T) < 8", "Index < 2", but not "array<int, 2>". */
static bool is_less_than(const char *p) {
    return p[-1] == ' ' && (p[-2] == ')' || (p[1] == ' ' && is_digit(p[2])));
}

/* "<%", "<:" but not "<::", "%:": the source is read again with these replaced. */
static bool is_digraph(const char *p) {
    return p[0] == '<' ? p[1] == '%' || (p[1] == ':' && p[2] != ':') : p[0] == '%' && p[1] == ':';
}

static void stop_for_digraphs(scanner_t *s) {
    s->digraphs = true;
    s->p = s->end;
}

static void read_less(scanner_t *s) {
    state_t *st = &s->st;
    char next = s->p[1];
    if (st->angles) {
        st->angles += next != '<' && next != '=' && !is_less_than(s->p);
        s->p += next == '<' || next == '=' ? 2 : 1;
        return;
    }
    if (is_digraph(s->p) && !s->translated) {
        stop_for_digraphs(s);
        return;
    }
    const token_t *last = last_token(s);
    bool after_name = last->kind == T_NAME || is_kw(last, KW_TEMPLATE);
    if (next == '<' || next == '=' || !after_name) {
        push_punct(s, next == '<' ? CH_SHIFT : next == '=' ? CH_COMPARE : '<', next == '<' || next == '=' ? 2 : 1);
        return;
    }
    st->angles = 1;
    st->angles_pos = offset_of(s, s->p);
    s->p++;
}

static void read_greater(scanner_t *s) {
    state_t *st = &s->st;
    if (!st->angles) {
        push_punct(s, '>', 1);
        return;
    }
    if (s->p[1] == '=') {
        s->p += 2; /* TFoo<(N) >= 1> */
        return;
    }
    s->p++;
    if (--st->angles == 0) {
        if (st->template_header) {
            st->template_header = false;
        } else {
            push_token(s, T_ANGLES, s->src + st->angles_pos, s->p);
        }
    }
}

static void read_equals(scanner_t *s) {
    if (s->p[1] == '=') {
        push_punct(s, CH_COMPARE, 2);
        return;
    }
    s->st.has_equals |= !s->st.angles && !s->st.in_operator;
    push_punct(s, '=', 1);
}

/* "signals:" of Qt, "PACKAGE_SCOPE:" */
static bool is_label(const scanner_t *s) {
    slice_t text = token_text(s, token(s, 0));
    return s->st.count == 1 && in_class(s) && token(s, 0)->kind == T_NAME &&
           (is_caps_name(token(s, 0)) || same_slice(text, "signals", 7));
}

static void read_colon(scanner_t *s) {
    if (s->p[1] == ':') {
        push_token(s, T_SCOPE, s->p, s->p + 2);
        s->p += 2;
    } else if (is_label(s)) {
        new_declaration(s);
        s->p++;
    } else {
        push_punct(s, ':', 1);
    }
}

static void read_comma(scanner_t *s) {
    if (in_enum(s) && !s->st.angles) {
        finish_declaration(s, END_SEMICOLON, offset_of(s, s->p));
        s->p++;
    } else {
        push_punct(s, ',', 1);
    }
}

static void read_semicolon(scanner_t *s) {
    s->st.angles = 0;
    if (s->st.count > 1 || (s->st.count == 1 && token(s, 0)->kind != T_TYPE)) {
        finish_declaration(s, END_SEMICOLON, offset_of(s, s->p));
        if (s->old_style_body) {
            s->p = s->old_style_body;
            s->old_style_body = NULL;
            int32_t function = (int32_t)s->sink->count - 1;
            start_body(s, function, function);
            return;
        }
    } else if (s->st.count) {
        new_declaration(s);
    } /* else keep the annotation: UPROPERTY(...); int Count; */
    s->p++;
}

/* Two equal characters that mean something else than one. */
static void read_double(scanner_t *s, char c, char both) {
    if (s->p[1] == c) {
        push_punct(s, both, 2);
    } else {
        push_punct(s, c, 1);
    }
}

static void read_quote(scanner_t *s) {
    const char *end = skip_literal_or_comment(s, s->p);
    push_token(s, T_STRING, s->p, end);
    s->p = end;
}

static void read_character(scanner_t *s) {
    char c = *s->p;
    switch (c) {
    case '(':
    case '[':
        open_group(s, c);
        break;
    case ')':
        close_paren(s);
        break;
    case '{':
        open_brace(s);
        break;
    case '}':
        close_brace(s);
        break;
    case ';':
        read_semicolon(s);
        break;
    case ',':
        read_comma(s);
        break;
    case ':':
        read_colon(s);
        break;
    case '<':
        read_less(s);
        break;
    case '>':
        read_greater(s);
        break;
    case '=':
        read_equals(s);
        break;
    case '&':
        read_double(s, c, CH_AND);
        break;
    case '|':
        read_double(s, c, CH_OR);
        break;
    case '-':
        if (s->p[1] == '>') {
            push_punct(s, CH_ARROW, 2);
        } else if (!read_objc_method(s)) {
            push_punct(s, c, 1);
        }
        break;
    case '+':
        if (!read_objc_method(s)) {
            push_punct(s, c, 1);
        }
        break;
    case '@':
        read_at_sign(s);
        break;
    case '"':
    case '\'':
        read_quote(s);
        break;
    case '#':
        if (s->line_start) {
            read_directive(s);
        } else {
            s->p++;
        }
        break;
    case ']':
    case '\\':
        s->p++;
        break;
    case '%':
        if (s->line_start && is_digraph(s->p) && !s->translated) {
            stop_for_digraphs(s);
            break;
        }
        push_punct(s, c, 1);
        break;
    default:
        push_punct(s, c, 1);
    }
}

/* ---- the scanner ---- */

static void read_declarations(scanner_t *s) {
    while (s->st.mode == IN_DECLARATION) {
        s->p = skip_space(s, s->p, &s->line_start);
        if (s->p >= s->end) {
            return;
        }
        char c = *s->p;
        if (is_name_start(c)) {
            if (s->recovering && s->line_start && (!s->st.count || in_enum(s))) {
                end_open_types(s);
            }
            read_word(s);
        } else if (is_digit(c)) {
            read_number(s);
        } else {
            read_character(s);
        }
    }
}

static void read_all(scanner_t *s) {
    while (s->p < s->end) {
        switch (s->st.mode) {
        case IN_DECLARATION:
            read_declarations(s);
            break;
        case IN_GROUP:
            skip_group(s);
            break;
        default:
            skip_braces(s);
        }
    }
    if (s->st.mode == IN_GROUP) {
        s->broken = true;
        close_group(s, s->end);
    }
    if (s->st.mode != IN_DECLARATION) {
        s->broken = true;
        new_declaration(s);
    }
    finish_lost(s);
    while (s->st.scopes) {
        const scope_t *scope = top_scope(s);
        s->broken |= scope->close != 0;
        set_end_line(s, scope->own, line_at(s, offset_of(s, s->end)));
        set_end_offset(s, scope->own, offset_of(s, s->end));
        s->st.scopes--;
    }
}

#include "lang/cpp_local.h"

/* Drops the symbols of types that never got a name; their members move to the scope around. */
static void remove_unnamed(cbm_sym_sink_t *sink, uint32_t first) {
    cbm_symbol_t *items = sink->items;
    int32_t *moved = malloc((sink->count - first) * sizeof *moved);
    if (!moved) {
        sink->failed = true;
        return;
    }
    uint32_t kept = first;
    for (uint32_t i = first; i < sink->count; i++) {
        cbm_symbol_t sym = items[i];
        if (sym.parent >= (int32_t)first) {
            sym.parent = sym.parent < (int32_t)i ? moved[(uint32_t)sym.parent - first] : -1;
        }
        moved[i - first] = sym.name_len ? (int32_t)kept : sym.parent;
        if (sym.name_len) {
            items[kept++] = sym;
        }
    }
    sink->count = kept;
    free(moved);
}

static scanner_t *get_scanner(cbm_sym_sink_t *sink) {
    static const char owner = 0;
    scanner_t *s = sink->scratch;
    if (!s || s->owner != &owner) {
        free(sink->scratch);
        s = sink->scratch = malloc(sizeof *s);
        if (!s) {
            sink->failed = true;
            return NULL;
        }
        s->owner = &owner;
    }
    return s;
}

static bool has_extension(const char *path, const char *ext) {
    size_t len = path ? strlen(path) : 0;
    size_t n = strlen(ext);
    return len >= n && _stricmp(path + len - n, ext) == 0;
}

/* A copy of the source with "{ " for "<%" and so on: every position stays the same. */
static RARE const char *translate_digraphs(scanner_t *s) {
    enum { PADDING = 32 };
    static const char digraphs[] = "<%{%>}<:[:>]%:#";
    size_t len = (size_t)(s->end - s->src);
    const char *copy = cbm_sym_sink_text(s->sink, s->src, len + PADDING);
    if (!copy) {
        return NULL;
    }
    s->src = copy;
    s->end = copy + len;
    s->unclosed_raw = 0;
    for (const char *p = copy; p < s->end;) {
        if (*p == '"' || *p == '\'' || *p == '/') {
            p = skip_literal_or_comment(s, p);
            continue;
        }
        for (const char *d = digraphs; *d; d += 3) {
            if (p[0] == d[0] && p[1] == d[1] && !(d[1] == ':' && p[2] == ':')) {
                char *out = (char *)(uintptr_t)p;
                out[0] = d[2];
                out[1] = ' ';
                p++;
                break;
            }
        }
        p++;
    }
    return copy;
}

static bool scan_text(scanner_t *s, const char *path, const char *source, size_t len, cbm_sym_sink_t *sink,
                      bool recover, bool translated) {
    enum { MIN_BUDGET = 1 << 16, READINGS = 8 };
    memset((char *)s + offsetof(scanner_t, path), 0, offsetof(scanner_t, tokens) - offsetof(scanner_t, path));
    s->path = path;
    s->src = s->p = source;
    s->end = source + len;
    s->sink = sink;
    s->recovering = recover;
    s->translated = translated;
    s->plain_c = path && strlen(path) > 2 && strcmp(path + strlen(path) - 2, ".c") == 0;
    s->header = !path || !(s->plain_c || has_extension(path, ".cpp") || has_extension(path, ".cc") ||
                           has_extension(path, ".cxx"));
    s->line = 1;
    s->line_start = true;
    s->budget = (int64_t)len * READINGS + MIN_BUDGET;
    if (len >= 3 && memcmp(source, "\xEF\xBB\xBF", 3) == 0) {
        s->p += 3;
    }
    uint32_t first = sink->count;
    new_declaration(s);
    read_all(s);
    if (s->digraphs) {
        sink->count = first;
        source = translate_digraphs(s);
        return !source || scan_text(s, path, source, len, sink, recover, true);
    }
    if (!s->broken || recover) { /* else it will be read again */
        read_local_classes(s, first);
    }
    if (s->unnamed) {
        remove_unnamed(sink, first);
    }
    return !s->broken;
}

bool CPP_SCAN(const char *path, const char *source, size_t len, cbm_sym_sink_t *sink, bool recover) {
    scanner_t *s = get_scanner(sink);
    return !s || scan_text(s, path, source, len, sink, recover, false);
}
