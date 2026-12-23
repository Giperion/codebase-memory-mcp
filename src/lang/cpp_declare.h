/* From the tokens of one declaration to symbols. */

typedef enum {
    END_SEMICOLON,
    END_BODY, /* '{' follows and belongs to the declaration */
    END_LOST  /* the end of the scope, of a preprocessor branch, or a line that starts something else */
} end_t;

typedef struct {
    uint32_t flags; /* CBM_SYMF_* */
    end_t end;
    bool typed;     /* something in front of the name can be its type */
    bool real_type; /* and it is certainly not an unknown macro */
    bool is_typedef, is_friend, is_extern;
    int32_t unnamed; /* anonymous "typedef struct { ... }" that takes the first name, -1 = none */
} decl_t;

/* A possibly qualified name: tokens [first, end), the last component starts at `name`. */
typedef struct {
    uint32_t first, name, end;
    bool is_operator, is_destructor;
} ident_t;

/* Reading behind the last token gives an empty token. */
static inline const token_t *token(const scanner_t *s, uint32_t i) {
    static const token_t none = {0, 0, T_PUNCT, 0, 0, 0};
    return i < s->st.count ? &s->tokens[i] : &none;
}
static inline bool is_kw(const token_t *t, cpp_kw_t kw) {
    return t->kind == T_KEYWORD && t->kw == kw;
}
static inline bool is_ch(const token_t *t, char ch) {
    return t->kind == T_PUNCT && t->ch == ch;
}
static inline bool is_type_key(const token_t *t) {
    return t->kind == T_KEYWORD && t->kw >= KW_CLASS && t->kw <= KW_ENUM;
}
static inline bool is_caps_name(const token_t *t) {
    return t->kind == T_NAME && (t->flags & TF_CAPS);
}
static inline slice_t token_text(const scanner_t *s, const token_t *t) {
    return slice(s, t->pos, t->end);
}

/* Looks at the start of the token only: every branch of a conditional may ask again. */
static bool contains(const scanner_t *s, const token_t *t, const char *word) {
    enum { FAR_ENOUGH = 4096 };
    size_t len = strlen(word);
    const char *end = s->src + (t->end - t->pos < FAR_ENOUGH ? t->end : t->pos + FAR_ENOUGH);
    for (const char *p = s->src + t->pos; (p = find_char(p, end, word[0])) < end; p++) {
        if ((size_t)(end - p) >= len && memcmp(p, word, len) == 0) {
            return true;
        }
    }
    return false;
}

static bool ends_with(slice_t text, const char *suffix) {
    size_t len = strlen(suffix);
    return text.len >= len && memcmp(text.text + text.len - len, suffix, len) == 0;
}

/* MY_API, UE_API, Q_CORE_EXPORT, EasyBlendSDK_API */
static bool is_export_macro(const scanner_t *s, const token_t *t) {
    slice_t text = token_text(s, t);
    return t->kind == T_NAME && (ends_with(text, "_API") || (is_caps_name(t) && ends_with(text, "_EXPORT")));
}

/* ---- names ---- */

static ident_t parse_ident(const scanner_t *s, uint32_t i) {
    ident_t id = {i, i, i, false, false};
    i += token(s, i)->kind == T_SCOPE;
    for (;;) {
        const token_t *t = token(s, i);
        if (t->kind == T_NAME) {
            id.name = i++;
            i += token(s, i)->kind == T_ANGLES;
        } else if (is_ch(t, '~') && token(s, i + 1)->kind == T_NAME) {
            id.name = i;
            id.is_destructor = true;
            i += 2;
            break;
        } else if (is_kw(t, KW_OPERATOR)) {
            id.name = i++;
            id.is_operator = true;
            bool call = token(s, i)->kind == T_PARENS && token(s, i + 1)->kind == T_PARENS;
            i += call;
            while (!call && i < s->st.count && token(s, i)->kind != T_PARENS) {
                i++;
            }
            break;
        } else if (is_kw(t, KW_TEMPLATE)) {
            i++;
            continue;
        } else {
            break;
        }
        if (token(s, i)->kind != T_SCOPE) {
            break;
        }
        i++;
    }
    id.end = i;
    return id;
}

/* Source text without comments and line ends, a blank only where two words would run together. */
static slice_t squeeze(scanner_t *s, uint32_t pos, uint32_t end) {
    enum { LONGEST = 512 };
    char buffer[LONGEST];
    uint32_t len = 0;
    const char *p = s->src + pos;
    const char *stop = s->src + end;
    while (p < stop && len + 2 < LONGEST) {
        bool ignored = false;
        const char *q = skip_space(s, p, &ignored);
        if (q >= stop) {
            break;
        }
        if (q != p && len && is_name_char(buffer[len - 1]) && is_name_char(*q)) {
            buffer[len++] = ' ';
        }
        buffer[len++] = *q;
        p = q + 1;
    }
    slice_t text = {cbm_sym_sink_text(s->sink, buffer, len), len, pos};
    text.len = text.text ? text.len : 0;
    return text;
}

static bool has_blank(const char *p, const char *end) {
    for (; p < end; p++) {
        if (is_blank(*p)) {
            return true;
        }
    }
    return false;
}

static slice_t plain_or_squeezed(scanner_t *s, uint32_t pos, uint32_t end) {
    return has_blank(s->src + pos, s->src + end) ? squeeze(s, pos, end) : slice(s, pos, end);
}

static slice_t ident_text(scanner_t *s, const ident_t *id) {
    const token_t *t = token(s, id->name);
    if (id->is_operator || id->is_destructor) {
        return plain_or_squeezed(s, t->pos, token(s, id->end - 1)->end);
    }
    return token_text(s, t);
}

/* "A::B" of "A<T>::B::f": template arguments are left out. */
static slice_t ident_qualifier(scanner_t *s, const ident_t *id) {
    slice_t none = {0};
    uint32_t first = id->first + (token(s, id->first)->kind == T_SCOPE);
    if (first >= id->name) {
        return none;
    }
    bool angles = false;
    for (uint32_t i = first; i < id->name; i++) {
        angles |= token(s, i)->kind == T_ANGLES;
    }
    uint32_t last = id->name - 1; /* the "::" in front of the name, "template" may follow it */
    while (last > first && token(s, last)->kind != T_SCOPE) {
        last--;
    }
    if (!angles) {
        return plain_or_squeezed(s, token(s, first)->pos, token(s, last)->pos);
    }
    enum { LONGEST = 512 };
    char buffer[LONGEST];
    uint32_t len = 0;
    for (uint32_t i = first; i < last; i++) {
        const token_t *t = token(s, i);
        if ((t->kind == T_NAME || t->kind == T_SCOPE) && len + (t->end - t->pos) < LONGEST) {
            memcpy(buffer + len, s->src + t->pos, t->end - t->pos);
            len += t->end - t->pos;
        }
    }
    slice_t text = {cbm_sym_sink_text(s->sink, buffer, len), len, 0};
    text.len = text.text ? text.len : 0;
    return text;
}

static bool same_slice(slice_t a, const char *text, uint32_t len) {
    return a.len == len && memcmp(a.text, text, len) == 0;
}

/* "A::A": the last two components are equal. */
static bool names_itself(const scanner_t *s, const ident_t *id) {
    uint32_t i = id->name;
    while (i > id->first && token(s, --i)->kind != T_NAME) {}
    const token_t *t = token(s, i);
    return i < id->name && t->kind == T_NAME &&
           same_slice(token_text(s, token(s, id->name)), s->src + t->pos, t->end - t->pos);
}

static bool is_qualified(const scanner_t *s, const ident_t *id) {
    return id->name > id->first + (token(s, id->first)->kind == T_SCOPE);
}

static bool is_class_name(const scanner_t *s, const ident_t *id) {
    const scope_t *scope = in_class(s) ? &s->scopes[s->st.scopes - 1] : NULL;
    return scope && same_slice(token_text(s, token(s, id->name)), scope->name, scope->name_len);
}

/* ---- reporting ---- */

static int32_t report(scanner_t *s, const decl_t *d, cbm_sym_kind_t kind, slice_t name, slice_t qualifier,
                      uint32_t flags) {
    if (s->st.quiet || !name.len) {
        return -1;
    }
    int32_t index = add_symbol(s, kind, name, qualifier, d->flags | flags);
    if (index >= 0 && d->is_friend && s->st.scopes) {
        uint32_t i = s->st.scopes; /* a friend function belongs to the namespace around the class */
        while (i > 0 && s->scopes[i - 1].kind != IN_NAMESPACE) {
            i--;
        }
        set_parent(s, index, i ? s->scopes[i - 1].parent : -1);
        s->sink->items[index].flags &= (uint16_t)~CBM_SYMF_NON_PUBLIC;
    }
    return index;
}

static void report_alias(scanner_t *s, decl_t *d, slice_t name) {
    if (d->unnamed >= 0 && name.len) {
        cbm_symbol_t *type = &s->sink->items[d->unnamed];
        type->name = name.text;
        type->name_len = name.len;
        type->name_offset = name.pos;
        s->unnamed--;
        d->unnamed = -1; /* the type begins at its brace, the alias is where the name stands */
    }
    slice_t none = {0};
    report(s, d, CBM_SYM_ALIAS, name, none, CBM_SYMF_DEFINITION);
}

static void report_variable(scanner_t *s, decl_t *d, slice_t name, slice_t qualifier, bool initialised) {
    if (d->is_typedef) {
        report_alias(s, d, name);
        return;
    }
    if (d->is_friend) {
        return;
    }
    uint32_t flags = d->is_extern && !initialised ? 0 : CBM_SYMF_DEFINITION;
    bool member = in_class(s) || qualifier.len;
    report(s, d, member ? CBM_SYM_FIELD : CBM_SYM_VARIABLE, name, qualifier, flags);
}

static void report_ident(scanner_t *s, decl_t *d, const ident_t *id, bool initialised) {
    if (token(s, id->name)->kind == T_NAME) {
        report_variable(s, d, ident_text(s, id), ident_qualifier(s, id), initialised);
    }
}

/* ---- brackets ---- */

/* The name in "(*name)", "(WINAPI *name)", "(Class::*name[3])", "(*name(int))". False if there is no '*'. */
static bool pointer_name(scanner_t *s, const token_t *group, slice_t *name, bool *is_function, int depth) {
    enum { MAX_DEPTH = 6 };
    reader_t r = read_inside(s, group);
    token_t t;
    bool star = false;
    name->len = 0;
    while (read_token(&r, &t)) {
        if (t.kind == T_PUNCT && (t.ch == '*' || t.ch == '^' || t.ch == '&')) {
            star = true;
            name->len = 0;
        } else if (t.kind == T_NAME) {
            *name = token_text(s, &t);
        } else if (t.kind == T_PARENS && star && !name->len && depth < MAX_DEPTH) {
            return pointer_name(s, &t, name, is_function, depth + 1);
        } else if (t.kind == T_PARENS && star && name->len) {
            *is_function = true;
            return true;
        } else if (t.kind == T_SQUARES && star) {
            return true;
        } else if (t.kind != T_SCOPE && t.kind != T_SQUARES && !(t.kind == T_KEYWORD && t.kw <= KW_ATTR_PAREN)) {
            return false;
        }
    }
    return star;
}

/* The last name in "JNI_METHOD(void, foo)", "(WINAPI foo)", "(max)": parentheses protect a function from a macro. */
static bool last_name(scanner_t *s, const token_t *group, slice_t *name) {
    reader_t r = read_inside(s, group);
    token_t t;
    name->len = 0;
    while (read_token(&r, &t)) {
        if (t.kind == T_NAME) {
            *name = token_text(s, &t);
        } else {
            name->len = 0;
        }
    }
    return name->len != 0;
}

/* "(a, b)": names only, as in the head of a K&R function. */
static bool is_name_list(scanner_t *s, const token_t *group) {
    reader_t r = read_inside(s, group);
    token_t t;
    bool want_name = true;
    while (read_token(&r, &t)) {
        if (want_name ? t.kind != T_NAME : !is_ch(&t, ',')) {
            return false;
        }
        want_name = !want_name;
    }
    return !want_name;
}

typedef enum { IS_VALUE, IS_PARAMETER, IS_UNCLEAR } argument_kind_t;

static argument_kind_t parameter_if(bool condition) {
    return condition ? IS_PARAMETER : IS_VALUE;
}

/* Reads one argument, or as much of it as it takes to tell. A bare name, "X" or "A::X", may be both. */
static argument_kind_t judge_argument(reader_t *r) {
    const scanner_t *s = r->s;
    token_t t;
    uint32_t angles = 0;
    bool any_name = false;
    bool after_name = false;
    while (read_token(r, &t)) {
        if (t.kind == T_PARENS && !any_name) {
            return IS_PARAMETER; /* f PARAMS((int a)) */
        }
        if (t.kind == T_KEYWORD) {
            return parameter_if(t.kw != KW_VALUE && t.kw != KW_OPERATOR && t.kw != KW_STMT);
        }
        if (angles) {
            angles += is_ch(&t, '<');
            angles -= is_ch(&t, '>');
            continue;
        }
        if (t.kind == T_NAME) {
            if (after_name) {
                return IS_PARAMETER;
            }
            after_name = any_name = true;
        } else if (t.kind == T_SCOPE) {
            after_name = false;
        } else if (is_ch(&t, '<') && after_name) {
            angles = 1;
        } else if (is_ch(&t, ',') && any_name) {
            return IS_UNCLEAR;
        } else if (is_ch(&t, '*') || is_ch(&t, '&') || is_ch(&t, '=')) {
            return parameter_if(any_name);
        } else if (is_ch(&t, '.')) {
            return parameter_if(r->p < r->end && r->p[0] == '.');
        } else if (t.kind == T_PARENS && after_name) {
            /* a call, but not UPARAM(ref) int&, R (*)(int), R (&)[3] */
            token_t next;
            bool more = read_token(r, &next);
            return parameter_if(more && (next.kind == T_NAME || next.kind == T_KEYWORD || next.kind == T_PARENS ||
                                         next.kind == T_SQUARES));
        } else {
            return parameter_if(t.kind == T_SQUARES && (any_name || s->src[t.pos + 1] == '['));
        }
    }
    r->p = r->end; /* over trailing blanks */
    return IS_UNCLEAR;
}

/* Tells "int f(FThing& a)" from "FThing a(b.c, 1)": can the text in parentheses be parameters? The first argument
 * that leaves no doubt decides. Bare names only, "f(X, Y)", are taken for types. */
static bool looks_like_parameters(scanner_t *s, const token_t *group) {
    reader_t r = read_inside(s, group);
    while (r.p < r.end) {
        argument_kind_t kind = judge_argument(&r);
        if (kind != IS_UNCLEAR) {
            return kind == IS_PARAMETER;
        }
    }
    return true;
}

/* Parameters without any doubt: "()", "(void)", "(T a)", "(T& a)", "((int a))". */
static bool are_parameters(scanner_t *s, const token_t *group) {
    reader_t r = read_inside(s, group);
    token_t t;
    if (!read_token(&r, &t) || t.kind == T_PARENS) {
        return true;
    }
    if (t.kind == T_KEYWORD) {
        return t.kw < KW_OPERATOR;
    }
    if (t.kind != T_NAME && t.kind != T_SCOPE) {
        return false;
    }
    bool after_name = t.kind == T_NAME;
    while (read_token(&r, &t) && !is_ch(&t, ',')) {
        if (after_name && (t.kind == T_NAME || is_ch(&t, '&'))) {
            return true;
        }
        after_name = t.kind == T_NAME || is_ch(&t, '*');
    }
    return false;
}

/* ---- skipping inside a declaration ---- */

/* Index of the next top-level ',' or the end. */
static uint32_t to_comma(const scanner_t *s, uint32_t i) {
    while (i < s->st.count && !is_ch(token(s, i), ',')) {
        i++;
    }
    return i;
}

static uint32_t skip_constraint(const scanner_t *s, uint32_t i);

/* Index behind a leading "requires ..." of a template. */
static uint32_t behind_constraint(const scanner_t *s) {
    return is_kw(token(s, 0), KW_REQUIRES) ? skip_constraint(s, 1) : 0;
}

/* Behind the constraint of "requires ...": operands joined by && and ||. */
static uint32_t skip_constraint(const scanner_t *s, uint32_t i) {
    while (i < s->st.count) {
        i += is_ch(token(s, i), '!');
        const token_t *t = token(s, i);
        if (is_kw(t, KW_REQUIRES)) {
            i++;
            i += token(s, i)->kind == T_PARENS;
            i += token(s, i)->kind == T_BRACES;
        } else if (t->kind == T_NAME || t->kind == T_SCOPE) {
            uint32_t end = parse_ident(s, i).end;
            i = end > i ? end : i + 1;
            i += token(s, i)->kind == T_PARENS;
        } else {
            i++;
        }
        t = token(s, i);
        if (!is_ch(t, CH_AND) && !is_ch(t, CH_OR)) {
            break;
        }
        i++;
    }
    return i;
}

static uint32_t skip_attribute_keyword(const scanner_t *s, decl_t *d, uint32_t i) {
    const token_t *group = token(s, i + 1);
    if (group->kind != T_PARENS) {
        return i + 1;
    }
    if (contains(s, group, "dllexport") || contains(s, group, "dllimport") || contains(s, group, "visibility")) {
        d->flags |= CBM_SYMF_EXPORTED;
    }
    if (contains(s, group, "deprecated")) {
        d->flags |= CBM_SYMF_DEPRECATED;
    }
    return i + 2;
}

/* Specifiers that may stand anywhere in front of the name. Returns the index behind, or `i` if it is none. */
static uint32_t skip_specifier(const scanner_t *s, decl_t *d, uint32_t i) {
    const token_t *t = token(s, i);
    if (t->kind == T_ATTRIBUTE) {
        d->flags |= contains(s, t, "deprecated") ? CBM_SYMF_DEPRECATED : 0;
        return i + 1;
    }
    if (t->kind != T_KEYWORD) {
        return i;
    }
    switch (t->kw) {
    case KW_SPEC:
    case KW_CV:
    case KW_EXPORT:
        return i + 1;
    case KW_STATIC:
        d->flags |= CBM_SYMF_STATIC;
        return i + 1;
    case KW_VIRTUAL:
        d->flags |= CBM_SYMF_VIRTUAL;
        return i + 1;
    case KW_FRIEND:
        d->is_friend = true;
        return i + 1;
    case KW_TYPEDEF:
        d->is_typedef = true;
        return i + 1;
    case KW_EXTERN:
        d->is_extern = true;
        return i + 1 + (token(s, i + 1)->kind == T_STRING);
    case KW_EXPLICIT:
        return i + 1 + (token(s, i + 1)->kind == T_PARENS);
    case KW_ATTR_PAREN:
        return skip_attribute_keyword(s, d, i);
    default:
        return i;
    }
}

static uint32_t skip_specifiers(const scanner_t *s, decl_t *d, uint32_t i) {
    for (uint32_t next; (next = skip_specifier(s, d, i)) != i;) {
        i = next;
    }
    return i;
}

/* ---- functions ---- */

typedef struct {
    uint32_t end; /* index of the ',' behind the declarator, or the number of tokens */
    bool restart; /* what looked like name and parameters was a macro in front of the declaration */
    bool defined; /* = default, = delete */
    bool overrides;
} trailer_t;

/* What follows the parameters of a function. */
static trailer_t parse_trailer(const scanner_t *s, uint32_t i) {
    trailer_t r = {s->st.count, false, false, false};
    uint32_t first = i;
    bool macros_only = true;
    while (i < s->st.count) {
        const token_t *t = token(s, i);
        macros_only &= is_caps_name(t) || i == first || t->kind == T_NAME;
        if (t->kind == T_ATTRIBUTE || t->kind == T_STRING || is_ch(t, '&') || is_ch(t, CH_AND)) {
            i++;
        } else if (is_caps_name(t)) {
            i++;
            i += token(s, i)->kind == T_PARENS;
        } else if (is_ch(t, ',')) {
            r.end = i;
            return r;
        } else if (is_ch(t, '=')) {
            r.defined = is_kw(token(s, i + 1), KW_DEFAULT);
            r.end = to_comma(s, i);
            return r;
        } else if (is_ch(t, ':') || is_ch(t, CH_ARROW) || is_kw(t, KW_REQUIRES) || is_kw(t, KW_TRY)) {
            return r; /* initialisers, return type, constraint: nothing of interest */
        } else if (t->kind == T_KEYWORD && (t->kw == KW_CV || t->kw == KW_TRAIL || t->kw == KW_ATTR_PAREN)) {
            r.overrides |= t->kw == KW_TRAIL;
            i++;
            i += t->kw == KW_ATTR_PAREN && token(s, i)->kind == T_PARENS;
        } else if (t->kind == T_KEYWORD && t->kw == KW_STMT) {
            return r; /* asm("name") */
        } else {
            r.restart = i == first || (macros_only && t->kind == T_NAME && is_caps_name(token(s, first)));
            r.end = r.restart ? i : r.end;
            return r;
        }
    }
    return r;
}

/* "void f(int) my_noexcept my_attr(1) {": behind names that can only be macros. Returns `i` if there are none. */
static uint32_t skip_lower_macros(const scanner_t *s, uint32_t name, uint32_t i) {
    ident_t id = {name, name, name + 1, false, false};
    if (token(s, i)->kind != T_NAME || is_caps_name(token(s, name)) || (name == 0 && !is_class_name(s, &id))) {
        return i;
    }
    uint32_t end = i;
    while (token(s, end)->kind == T_NAME || token(s, end)->kind == T_PARENS) {
        end++;
    }
    bool closed = end >= s->st.count || is_ch(token(s, end), ':') ||
                  (is_ch(token(s, end), '=') && is_kw(token(s, end + 1), KW_DEFAULT));
    return closed ? end : i;
}

/* '{' of the body if only the declarations of K&R parameters stand in between. */
static const char *find_old_style_body(scanner_t *s, const char *p) {
    enum { LONGEST = 4096 };
    reader_t r = {s, p, s->end - p > LONGEST ? p + LONGEST : s->end};
    token_t t;
    bool after_semicolon = true; /* the caller stands behind one */
    while (read_token(&r, &t)) {
        if (t.kind == T_BRACES) {
            return after_semicolon ? s->src + t.pos : NULL;
        }
        bool allowed = t.kind == T_NAME || t.kind == T_KEYWORD || t.kind == T_SQUARES || t.kind == T_PARENS ||
                       is_ch(&t, '*') || is_ch(&t, ',') || is_ch(&t, ';');
        if (!allowed) {
            return NULL;
        }
        after_semicolon = is_ch(&t, ';');
    }
    return NULL;
}

static bool on_one_line(const scanner_t *s, const token_t *a, const token_t *b) {
    return find_char(s->src + a->end, s->src + b->pos, '\n') == s->src + b->pos;
}

/* Can a name with parentheses but without a type in front be a function? */
static bool needs_no_type(scanner_t *s, const decl_t *d, const ident_t *id, const token_t *params, bool defined) {
    if (id->is_operator || id->is_destructor || is_class_name(s, id)) {
        return true;
    }
    defined |= d->end == END_BODY;
    if (is_qualified(s, id)) {
        return defined || names_itself(s, id);
    }
    defined |= s->st.after_macro && looks_like_parameters(s, params);
    return defined && !is_caps_name(token(s, id->name));
}

static void report_function(scanner_t *s, const decl_t *d, const ident_t *id, bool defined, bool overrides) {
    slice_t qualifier = ident_qualifier(s, id);
    uint32_t flags = defined ? CBM_SYMF_DEFINITION : 0;
    flags |= overrides ? CBM_SYMF_VIRTUAL : 0;
    bool method = (in_class(s) && !d->is_friend) || qualifier.len;
    report(s, d, method ? CBM_SYM_METHOD : CBM_SYM_FUNCTION, ident_text(s, id), qualifier, flags);
}

/* The same for a name that is not a token of the declaration: "(name)(parameters)", "MACRO(name)(parameters)". */
static void report_function_name(scanner_t *s, const decl_t *d, slice_t name, uint32_t flags) {
    slice_t none = {0};
    flags |= d->end == END_BODY ? CBM_SYMF_DEFINITION : 0;
    report(s, d, in_class(s) ? CBM_SYM_METHOD : CBM_SYM_FUNCTION, name, none, flags);
}

/* "int f(a, b) int a; char *b; {": s->p is at the first ';'. */
static bool is_old_style(scanner_t *s, const token_t *params, const token_t *next) {
    if (!s->plain_c || (next->kind != T_NAME && next->kind != T_KEYWORD) || !is_name_list(s, params) ||
        s->p >= s->end || *s->p != ';') {
        return false;
    }
    s->old_style_body = find_old_style_body(s, s->p + 1);
    return s->old_style_body != NULL;
}

/* `i` is the parenthesis behind the name `id`. Returns the index to go on with. */
static uint32_t parse_function(scanner_t *s, decl_t *d, const ident_t *id, uint32_t i) {
    const token_t *params = token(s, i);
    const token_t *next = token(s, i + 1);
    if (next->kind == T_PARENS && !id->is_operator) {
        slice_t name;
        if (last_name(s, params, &name) && d->is_typedef) {
            report_alias(s, d, name); /* typedef T (Name)(int); */
        } else if (name.len) {
            report_function_name(s, d, name, CBM_SYMF_VIA_MACRO);
        }
        return to_comma(s, i + 1);
    }
    if (is_old_style(s, params, next)) {
        report_function(s, d, id, true, false);
        return s->st.count;
    }
    bool sure = d->real_type || is_class_name(s, id);
    trailer_t trailer = parse_trailer(s, sure ? skip_lower_macros(s, id->name, i + 1) : i + 1);
    bool prefix = !d->typed && next != token(s, s->st.count) && next->kind != T_PUNCT &&
                  is_caps_name(token(s, id->name)) && !needs_no_type(s, d, id, params, false);
    if (trailer.restart || prefix) {
        d->typed |= on_one_line(s, params, next);
        return i + 1;
    }
    if (d->is_typedef) {
        report_alias(s, d, ident_text(s, id));
        return trailer.end;
    }
    if (!d->typed && !needs_no_type(s, d, id, params, trailer.defined)) {
        return trailer.end;
    }
    if (!d->real_type && d->end != END_BODY && is_caps_name(token(s, id->name)) && !looks_like_parameters(s, params) &&
        !needs_no_type(s, d, id, params, false)) {
        return trailer.end; /* MACRO CALL("text", Name); */
    }
    if (!d->real_type && d->end != END_BODY && is_caps_name(token(s, id->name)) &&
        (token(s, id->name)->flags & TF_LINE_START) && !is_qualified(s, id) && !is_class_name(s, id) &&
        !are_parameters(s, params)) {
        return trailer.end; /* NAMESPACE_BEGIN <line end> DECLARE_HANDLES(FThing); */
    }
    bool can_be_variable = d->typed && trailer.end == i + 1 && d->end != END_BODY && !in_class(s) && !id->is_operator &&
                           !id->is_destructor;
    /* A member is not declared outside its class: const FKey EKeys::A(Names::A); */
    bool member_definition = can_be_variable && d->end == END_SEMICOLON && is_qualified(s, id) && !d->is_friend &&
                             !(s->st.flags & CBM_SYMF_TEMPLATE) && !are_parameters(s, params);
    if (can_be_variable && (member_definition || !looks_like_parameters(s, params))) {
        report_ident(s, d, id, true);
        return trailer.end;
    }
    report_function(s, d, id, d->end == END_BODY || trailer.defined, trailer.overrides);
    return trailer.end;
}

/* ---- classes and enumerations ---- */

typedef struct {
    ident_t name;
    bool has_name;
    bool complete;  /* nothing but the head of a type: name, attributes, bases */
    bool two_names; /* "struct A B": A is not an attribute macro */
    bool caps_last; /* "struct A MAX": the last one may be a macro or a variable */
    bool has_bases;
} head_t;

/* Takes a name of the head, unless it is a macro next to a real name. */
static void head_name(const scanner_t *s, head_t *h, const ident_t *id) {
    const token_t *t = token(s, id->name);
    if (!h->has_name) {
        h->name = *id;
        h->has_name = true;
        return;
    }
    slice_t text = token_text(s, t);
    if (same_slice(text, "sealed", 6) || same_slice(text, "abstract", 8)) {
        return;
    }
    const token_t *old = token(s, h->name.name);
    bool old_is_macro = is_caps_name(old);
    bool sure = contains(s, old, "_") || ends_with(token_text(s, old), "API") || contains(s, old, "PORT");
    h->two_names |= !(old_is_macro && sure) && (old_is_macro || !is_caps_name(t)); /* struct FURL LastURL, URL; */
    if (old_is_macro || !is_caps_name(t)) {
        h->name = *id;
    } else {
        h->caps_last = true;
    }
}

/* `key` is the token "class", "struct", "union", "enum". */
static head_t parse_head(scanner_t *s, decl_t *d, uint32_t key) {
    head_t h = {0};
    uint32_t i = key + 1;
    i += is_kw(token(s, key), KW_ENUM) && is_type_key(token(s, i));
    while (i < s->st.count) {
        const token_t *t = token(s, i);
        if (t->kind == T_NAME || t->kind == T_SCOPE) {
            ident_t id = parse_ident(s, i);
            bool call = token(s, id.end)->kind == T_PARENS;
            if (id.is_operator || id.is_destructor || token(s, id.name)->kind != T_NAME ||
                (call && !is_caps_name(t) && token(s, id.end + 1)->kind != T_NAME)) {
                return h; /* struct A f(int); but not: struct aligned(16) A */
            }
            if (call && h.has_name && id.end + 1 == s->st.count && are_parameters(s, token(s, id.end))) {
                return h; /* enum E FUNCNAME(int a) */
            }
            i = id.end + call;
            d->flags |= is_export_macro(s, t) ? CBM_SYMF_EXPORTED : 0;
            if (!call) {
                head_name(s, &h, &id);
            }
        } else if (is_ch(t, ':')) {
            h.has_bases = true;
            break;
        } else if (is_kw(t, KW_TRAIL)) {
            i++;
        } else if (t->kind == T_ATTRIBUTE || is_kw(t, KW_ATTR_PAREN)) {
            i = skip_specifier(s, d, i);
        } else {
            return h;
        }
    }
    h.complete = true;
    return h;
}

static cbm_sym_kind_t type_kind(const token_t *key) {
    switch (key->kw) {
    case KW_STRUCT:
        return CBM_SYM_STRUCT;
    case KW_UNION:
        return CBM_SYM_UNION;
    case KW_ENUM:
        return CBM_SYM_ENUM;
    case KW_INTERFACE:
        return CBM_SYM_INTERFACE;
    default:
        return CBM_SYM_CLASS;
    }
}

static const rename_t *find_rename(const scanner_t *s, slice_t macro) {
    uint32_t n = s->rename_count < MAX_RENAMES ? s->rename_count : MAX_RENAMES;
    for (uint32_t i = 0; i < n; i++) {
        if (same_slice(macro, s->renames[i].macro, s->renames[i].macro_len)) {
            return &s->renames[i];
        }
    }
    return NULL;
}

static int32_t report_type(scanner_t *s, const decl_t *d, cbm_sym_kind_t kind, const head_t *h, uint32_t flags) {
    if (!h->has_name) {
        return -1;
    }
    slice_t name = ident_text(s, &h->name);
    const rename_t *real = s->rename_count && is_caps_name(token(s, h->name.name)) ? find_rename(s, name) : NULL;
    if (real) {
        name.text = real->name;
        name.len = real->name_len;
        flags |= CBM_SYMF_VIA_MACRO;
    }
    return report(s, d, kind, name, ident_qualifier(s, &h->name), flags);
}

/* A class key inside a declaration that has no body. Returns true if it declares the type itself. */
static bool parse_type_mention(scanner_t *s, decl_t *d, uint32_t key) {
    head_t h = parse_head(s, d, key);
    if (d->is_typedef || !h.complete || ((h.two_names || h.caps_last) && !h.has_bases)) {
        return false; /* the type of a variable or function */
    }
    if (!d->is_friend) {
        bool defined = h.has_bases && !is_kw(token(s, key), KW_ENUM); /* class FDim : PERMUTATION_BOOL("X"); */
        uint32_t flags = defined ? CBM_SYMF_DEFINITION : CBM_SYMF_FORWARD;
        report_type(s, d, type_kind(token(s, key)), &h, flags);
    }
    return true;
}

/* ---- declarators ---- */

/* The last two names in "type name, *name = value, name(parameters)". */
typedef struct {
    ident_t name, before;
    bool has_name, has_before;
    bool before_typed; /* `before` already had a real type in front */
} names_t;

/* A new name makes the one before a part of the type. */
static void next_name(const scanner_t *s, decl_t *d, names_t *n, const ident_t *id) {
    n->has_before = n->has_name;
    if (n->has_name) {
        const token_t *t = token(s, n->name.name);
        n->before = n->name;
        n->before_typed = d->real_type;
        d->typed = true;
        d->real_type |= !is_caps_name(t);
        d->flags |= is_export_macro(s, t) ? CBM_SYMF_EXPORTED : 0;
    }
    n->name = *id;
    n->has_name = true;
}

/* "int32 Count GUARDED_BY(x)", "int Count MACRO": the name is the one in front of the macro. */
static bool ends_in_macro(const scanner_t *s, const names_t *n) {
    return n->has_before && n->before_typed && is_caps_name(token(s, n->name.name)) &&
           !is_caps_name(token(s, n->before.name));
}

static void end_declarator(scanner_t *s, decl_t *d, names_t *n, bool initialised) {
    bool macros_only = d->end == END_LOST && !d->real_type && n->has_name && is_caps_name(token(s, n->name.name));
    if (n->has_name && d->typed && !macros_only) {
        report_ident(s, d, ends_in_macro(s, n) ? &n->before : &n->name, initialised);
    }
    n->has_name = n->has_before = false;
}

static void use_as_type(const scanner_t *s, decl_t *d, names_t *n) {
    if (n->has_name) {
        const token_t *t = token(s, n->name.name);
        d->flags |= is_export_macro(s, t) ? CBM_SYMF_EXPORTED : 0;
        d->typed = true;
        d->real_type |= !is_caps_name(t);
        n->has_name = n->has_before = false;
    }
}

/* Parentheses at index i of the declaration. Returns the index to go on with. */
static uint32_t parse_parens(scanner_t *s, decl_t *d, names_t *n, uint32_t i) {
    const token_t *group = token(s, i);
    const token_t *next = token(s, i + 1);
    bool followed = next->kind == T_PARENS || next->kind == T_SQUARES;
    slice_t name = {0};
    bool is_function = false;
    if ((d->typed || n->has_name) && (followed || !n->has_name) && pointer_name(s, group, &name, &is_function, 0)) {
        use_as_type(s, d, n);
        if (is_function && !d->is_typedef) {
            report_function_name(s, d, name, 0);
        } else {
            slice_t none = {0};
            report_variable(s, d, name, none, false);
        }
        return to_comma(s, i + 1);
    }
    if (!n->has_name) {
        if (d->typed && next->kind == T_PARENS && last_name(s, group, &name)) {
            if (d->is_typedef) {
                report_alias(s, d, name);
                return to_comma(s, i + 1);
            }
            trailer_t trailer = parse_trailer(s, i + 2);
            report_function_name(s, d, name, trailer.defined ? CBM_SYMF_DEFINITION : 0);
            return trailer.end;
        }
        return i + 1;
    }
    if (token(s, 0)->kind == T_TYPE && !n->has_before && is_caps_name(token(s, n->name.name))) {
        n->has_name = false; /* struct X { ... } ALIGNED(8); */
        return i + 1;
    }
    if (ends_in_macro(s, n)) {
        n->name = n->before; /* int Count GUARDED_BY(x); but also: int f OF((int a)); */
        n->has_before = false;
        if (d->end != END_BODY && !are_parameters(s, group)) {
            return i + 1;
        }
    }
    n->has_name = n->has_before = false;
    return parse_function(s, d, &n->name, i);
}

/* A keyword between the names. Returns the index to go on with, or STOP. */
enum { STOP = UINT32_MAX };

static uint32_t parse_keyword(scanner_t *s, decl_t *d, names_t *n, uint32_t i) {
    const token_t *t = token(s, i);
    uint32_t next = skip_specifier(s, d, i);
    if (next != i) {
        if (t->kw == KW_CV) {
            use_as_type(s, d, n);
        }
        return next;
    }
    switch (t->kw) {
    case KW_TYPE:
    case KW_TYPE_PAREN:
        use_as_type(s, d, n);
        d->typed = d->real_type = true;
        return i + 1 + (t->kw == KW_TYPE_PAREN && token(s, i + 1)->kind == T_PARENS);
    case KW_CLASS:
    case KW_STRUCT:
    case KW_UNION:
    case KW_INTERFACE:
    case KW_ENUM:
        if (parse_type_mention(s, d, i)) {
            return STOP;
        }
        d->typed = true;
        n->has_name = n->has_before = false;
        return i + 1 + (t->kw == KW_ENUM && is_type_key(token(s, i + 1)));
    case KW_DEFAULT:
    case KW_TRAIL:
    case KW_TRY:
        return i + 1;
    default:
        return STOP;
    }
}

/* An operator between the names. */
static uint32_t parse_punctuation(scanner_t *s, decl_t *d, names_t *n, uint32_t i) {
    switch (token(s, i)->ch) {
    case '*':
    case '&':
    case '^':
    case CH_AND:
        use_as_type(s, d, n);
        return i + 1;
    case '=':
    case ':':
        end_declarator(s, d, n, true);
        return to_comma(s, i);
    case ',':
        end_declarator(s, d, n, false);
        return i + 1;
    case '~':
        return i + 1;
    default:
        return STOP;
    }
}

static void parse_declarators(scanner_t *s, decl_t *d, uint32_t i) {
    names_t n = {0};
    while (i < s->st.count) {
        const token_t *t = token(s, i);
        if (t->kind == T_NAME || t->kind == T_SCOPE || is_ch(t, '~') || is_kw(t, KW_OPERATOR)) {
            ident_t id = parse_ident(s, i);
            if (id.end > i && (id.is_operator || id.is_destructor || token(s, id.name)->kind == T_NAME)) {
                next_name(s, d, &n, &id);
                i = id.end;
                if ((id.is_operator || id.is_destructor) && token(s, i)->kind == T_PARENS) {
                    n.has_name = false;
                    i = parse_function(s, d, &id, i);
                }
                continue;
            }
        }
        switch (t->kind) {
        case T_KEYWORD:
            i = parse_keyword(s, d, &n, i);
            break;
        case T_PARENS:
            i = parse_parens(s, d, &n, i);
            break;
        case T_BRACES:
            end_declarator(s, d, &n, true);
            i = to_comma(s, i);
            break;
        case T_PUNCT:
            i = parse_punctuation(s, d, &n, i);
            break;
        case T_NUMBER:
            return;
        case T_SQUARES:
            n.has_before = false; /* ALIGN_16 int16 A1[4]: no macro stands in front of the bracket */
            i++;
            break;
        default:
            i++;
        }
        if (i == STOP) {
            return;
        }
    }
    end_declarator(s, d, &n, false);
}

/* ---- whole declarations ---- */

static void parse_using(scanner_t *s, decl_t *d, uint32_t i) {
    const token_t *name = token(s, i + 1);
    uint32_t next = i + 2;
    while (token(s, next)->kind == T_ATTRIBUTE || token(s, next)->kind == T_PARENS || is_caps_name(token(s, next))) {
        next++;
    }
    if (name->kind == T_NAME && is_ch(token(s, next), '=')) {
        report_alias(s, d, token_text(s, name));
    }
}

/* "export module a.b;", "module a;", "import b;". True if it is one. */
static bool parse_module(scanner_t *s, decl_t *d, uint32_t i, bool exported) {
    slice_t word = token_text(s, token(s, i));
    bool module = same_slice(word, "module", 6);
    if (token(s, i)->kind != T_NAME || (!module && !same_slice(word, "import", 6))) {
        return false;
    }
    if (!exported && (s->st.scopes || (module && s->sink->count))) {
        return false; /* a variable of a type called "module" */
    }
    const token_t *first = token(s, i + 1);
    if (module && exported && first->kind == T_NAME) {
        slice_t none = {0};
        slice_t name = plain_or_squeezed(s, first->pos, token(s, s->st.count - 1)->end);
        report(s, d, CBM_SYM_NAMESPACE, name, none, CBM_SYMF_DEFINITION);
    }
    return true;
}

/* Keywords at which a declaration of its own kind begins. */
static bool leads_no_name(const token_t *t) {
    return is_kw(t, KW_USING) || is_kw(t, KW_NAMESPACE) || is_kw(t, KW_CONCEPT) || is_kw(t, KW_TEMPLATE) ||
           is_kw(t, KW_STMT);
}

/* The declarators behind "struct X { ... }". */
static void continue_type(const scanner_t *s, decl_t *d) {
    int32_t type = (int32_t)token(s, 0)->pos;
    bool unnamed = type >= 0 && !s->sink->items[type].name_len;
    d->typed = d->real_type = true;
    d->unnamed = s->st.is_typedef && unnamed ? type : -1;
}

/* A function that nothing in front of it explains: prose or broken code may stand there. Tries again from the line of
 * the name, then from the one above. */
static void parse_last_lines(scanner_t *s) {
    enum { MAX_LINES = 2 };
    uint32_t i = s->st.count;
    while (i > 0 && token(s, i)->kind != T_PARENS) {
        i--;
    }
    uint32_t before = s->sink->count;
    for (int lines = 0; lines < MAX_LINES && i > 0; lines++) {
        do {
            i--;
        } while (i > 0 && !(token(s, i)->flags & TF_LINE_START));
        if (i > 0) {
            decl_t d = {0, END_BODY, false, false, false, false, false, -1};
            parse_declarators(s, &d, skip_specifiers(s, &d, i));
        }
        if (s->sink->count != before) {
            return;
        }
    }
}

static void note_unknown_call(scanner_t *s, const token_t *macro, const token_t *group);

static void parse_declaration(scanner_t *s, end_t end) {
    decl_t d = {0, end, false, false, s->st.is_typedef, false, false, -1};
    slice_t none = {0};
    uint32_t i = behind_constraint(s);
    if (token(s, 0)->kind == T_TYPE) {
        continue_type(s, &d);
        i = 1;
    }
    while (is_caps_name(token(s, i)) && leads_no_name(token(s, i + 1))) {
        i++; /* PRAGMA_DISABLE_WARNINGS using ... */
    }
    bool exported = is_kw(token(s, i), KW_EXPORT);
    i = skip_specifiers(s, &d, i);
    const token_t *t = token(s, i);
    const token_t *name = token(s, i + 1);
    switch (t->kind == T_KEYWORD ? t->kw : KW_NONE) {
    case KW_USING:
        parse_using(s, &d, i);
        return;
    case KW_NAMESPACE: /* namespace A = B::C; */
        if (name->kind == T_NAME && is_ch(token(s, i + 2), '=')) {
            report_alias(s, &d, token_text(s, name));
        }
        return;
    case KW_CONCEPT:
        if (is_caps_name(name) && token(s, i + 2)->kind == T_NAME) {
            name = token(s, i + 2); /* concept MACRO Name */
        }
        if (name->kind == T_NAME) {
            report(s, &d, CBM_SYM_INTERFACE, token_text(s, name), none, CBM_SYMF_DEFINITION);
        }
        return;
    case KW_TEMPLATE: /* explicit instantiation */
    case KW_STMT:
    case KW_ACCESS:
    case KW_VALUE:
        return;
    default:
        if (s->plain_c || !parse_module(s, &d, i, exported)) {
            uint32_t before = s->sink->count;
            parse_declarators(s, &d, i);
            bool known = s->repeated >= 0; /* reported by an earlier branch: X() : #if A a(1) #else a(2) #endif { } */
            if (s->sink->count != before) {
                return;
            }
            if (end == END_BODY && !known && !s->st.quiet) {
                parse_last_lines(s);
            } else if (end != END_BODY && s->st.count == 2 && t->kind == T_NAME && name->kind == T_PARENS) {
                note_unknown_call(s, t, name); /* ITEM(Red, 1); */
            }
        }
    }
}

/* "Name", "Name = 3", "Name MACRO = 3", behind any number of macro calls. */
static void parse_enumerator(scanner_t *s) {
    decl_t d = {0};
    d.unnamed = -1;
    uint32_t i = skip_specifiers(s, &d, 0);
    while (token(s, i)->kind == T_NAME && token(s, i + 1)->kind == T_PARENS) {
        note_unknown_call(s, token(s, i), token(s, i + 1));
        i = skip_specifiers(s, &d, i + 2);
    }
    while (is_caps_name(token(s, i)) && token(s, i + 1)->kind == T_NAME && !is_caps_name(token(s, i + 1))) {
        i++; /* MACRO Name */
    }
    const token_t *name = token(s, i);
    const token_t *next = token(s, i + 1);
    bool plausible = i + 1 >= s->st.count || is_ch(next, '=') || next->kind == T_NAME || next->kind == T_ATTRIBUTE ||
                     is_kw(next, KW_ATTR_PAREN);
    if (name->kind == T_NAME && plausible) {
        slice_t none = {0};
        report(s, &d, CBM_SYM_ENUM_MEMBER, token_text(s, name), none, CBM_SYMF_DEFINITION);
    }
}

/* First character of the declaration, with its template header; annotations are not part of it. */
static uint32_t declaration_start(const scanner_t *s) {
    const token_t *t = token(s, 0);
    if (s->st.template_pos) {
        return s->st.template_pos;
    }
    if (t->kind == T_TYPE) {
        return t->pos < s->sink->count ? s->sink->items[t->pos].decl_offset : 0;
    }
    return t->pos;
}

/* Reports what the tokens declare and starts afresh. `end` is the position of the last character. */
static void finish_declaration(scanner_t *s, end_t how, uint32_t end) {
    uint32_t first = s->sink->count;
    uint32_t start = declaration_start(s);
    if (s->st.count) {
        if (in_enum(s)) {
            parse_enumerator(s);
        } else {
            parse_declaration(s, how);
        }
    }
    if (s->sink->count > first) {
        uint32_t line = line_at(s, end);
        for (uint32_t i = first; i < s->sink->count; i++) {
            set_end_line(s, (int32_t)i, line);
            s->sink->items[i].decl_offset = start;
            set_end_offset(s, (int32_t)i, end);
        }
    }
    new_declaration(s);
}

static void finish_lost(scanner_t *s) {
    const token_t *last = s->st.count ? token(s, s->st.count - 1) : NULL;
    finish_declaration(s, END_LOST, last && last->kind != T_TYPE ? last->end : offset_of(s, s->p));
}
