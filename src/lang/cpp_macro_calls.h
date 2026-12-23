/* Macro calls at declaration level: what the table in cpp_tables.c says about them. */

/* ---- arguments ---- */

typedef struct {
    slice_t name;      /* last name in the argument, or the text of a string literal */
    slice_t qualifier; /* "A::B" of "A::B::name" */
    slice_t text;      /* the whole argument */
    bool is_string;
} argument_t;

static slice_t string_content(const scanner_t *s, const token_t *t) {
    uint32_t end = t->end > t->pos + 1 && s->src[t->end - 1] == '"' ? t->end - 1 : t->end;
    return slice(s, t->pos + 1, end);
}

/* TEXT("name"), LOCTEXT("name", ...) */
static bool wrapped_string(scanner_t *s, const token_t *group, slice_t *content) {
    reader_t r = read_inside(s, group);
    token_t t;
    while (read_token(&r, &t)) {
        if (t.kind == T_STRING) {
            *content = string_content(s, &t);
            return true;
        }
    }
    return false;
}

/* Adds one token of the argument. `done` = the name is complete: "Name[3]", "Name = 1". */
static void extend_argument(scanner_t *s, argument_t *a, const token_t *t, uint32_t *chain, bool *after_scope,
                            bool *done) {
    if (!a->text.len) {
        a->text = token_text(s, t);
    }
    a->text.len = t->end - a->text.pos;
    if (*done) {
        return;
    }
    if (t->kind == T_STRING && s->src[t->pos] == '"') {
        a->name = string_content(s, t);
        a->is_string = *done = true;
    } else if (t->kind == T_PARENS && a->name.len && wrapped_string(s, t, &a->name)) {
        a->is_string = *done = true;
    } else if (t->kind == T_NAME) {
        *chain = *after_scope && a->name.len ? *chain : t->pos;
        a->name = token_text(s, t);
        slice_t none = {0};
        a->qualifier = *chain < t->pos ? slice(s, *chain, t->pos - 2) : none;
    } else if (a->name.len && (t->kind == T_SQUARES || t->kind == T_PARENS || is_ch(t, '='))) {
        *done = true;
    }
    *after_scope = t->kind == T_SCOPE;
}

/* Argument number `index`, or with ARG_STRING the first one that is a string literal. */
static bool get_argument(scanner_t *s, const token_t *group, uint32_t index, argument_t *a) {
    reader_t r = read_inside(s, group);
    token_t t;
    uint32_t number = 0;
    uint32_t chain = 0;
    bool after_scope = false;
    bool done = false;
    memset(a, 0, sizeof *a);
    while (read_token(&r, &t)) {
        if (!is_ch(&t, ',')) {
            if (number == index || index == ARG_STRING) {
                extend_argument(s, a, &t, &chain, &after_scope, &done);
            }
            continue;
        }
        if (number == index || a->is_string) {
            break;
        }
        number++;
        done = after_scope = false;
        memset(a, 0, sizeof *a);
    }
    return index == ARG_STRING ? a->is_string : a->text.len != 0;
}

/* The argument with the name; a macro called with fewer arguments than expected has it in the last one. */
static bool get_name_argument(scanner_t *s, const token_t *group, uint32_t index, argument_t *a) {
    if (get_argument(s, group, index, a)) {
        return a->name.len != 0;
    }
    if (index == ARG_STRING) {
        return get_argument(s, group, 0, a) && a->name.len;
    }
    while (index > 0) {
        if (get_argument(s, group, --index, a)) {
            return a->name.len != 0;
        }
    }
    return false;
}

/* "NAME_$1": the text with the arguments filled in. */
static slice_t format_name(scanner_t *s, const token_t *group, const char *format, uint32_t pos) {
    enum { LONGEST = 256 };
    char buffer[LONGEST];
    uint32_t len = 0;
    slice_t name = {0};
    for (const char *f = format; *f; f++) {
        slice_t part = {f, 1, 0};
        argument_t a;
        if (*f == '!') {
            if (get_argument(s, group, (uint32_t)(*++f - '0'), &a)) {
                return name;
            }
            continue;
        }
        if (*f == '$') {
            get_argument(s, group, (uint32_t)(*++f - '0'), &a);
            part = a.text;
        }
        if (len + part.len > LONGEST) {
            return name;
        }
        if (part.len) {
            memcpy(buffer + len, part.text, part.len);
            len += part.len;
        }
    }
    name.text = cbm_sym_sink_text(s->sink, buffer, len);
    name.len = name.text ? len : 0;
    name.pos = pos;
    return name;
}

/* ---- effects ---- */

/* '{' at s->p: skip to its end. The symbols [first, last] end there. */
static void start_body(scanner_t *s, int32_t first, int32_t last) {
    state_t *st = &s->st;
    st->mode = IN_BODY;
    st->depth = 1;
    st->body_first = first;
    st->body_last = last;
    st->body_twin = -1;
    st->body_indent = s->recovering ? line_indent(s, s->p) : 0;
    for (int32_t i = first; i >= 0 && i <= last; i++) {
        s->sink->items[i].body_offset = offset_of(s, s->p);
    }
    s->p++;
}

/* The table names the kind at namespace level. */
static cbm_sym_kind_t kind_here(const scanner_t *s, uint8_t kind) {
    if (!in_class(s)) {
        return (cbm_sym_kind_t)kind;
    }
    return kind == CBM_SYM_VARIABLE ? CBM_SYM_FIELD : kind == CBM_SYM_FUNCTION ? CBM_SYM_METHOD : (cbm_sym_kind_t)kind;
}

/* Reports the name a row of the table finds in the call. */
static int32_t report_row(scanner_t *s, const cpp_macro_t *row, const token_t *group) {
    argument_t a;
    slice_t none = {0};
    if (!get_name_argument(s, group, row->arg, &a)) {
        if (!row->format) {
            return -1;
        }
        a.name.pos = group->pos;
    }
    slice_t name = row->format ? format_name(s, group, row->format, a.name.pos) : a.name;
    slice_t qualifier = row->format ? none : a.qualifier;
    argument_t scope;
    if (row->qual != ARG_NONE && row->qual != row->arg && get_argument(s, group, row->qual, &scope) &&
        !scope.is_string && scope.name.pos != a.name.pos) {
        qualifier = scope.name;
        if (scope.qualifier.len) { /* TEST(A::B, name) */
            qualifier = slice(s, scope.qualifier.pos, scope.name.pos + scope.name.len);
        }
    }
    return name.len ? add_symbol(s, kind_here(s, row->kind), name, qualifier, row->flags | CBM_SYMF_VIA_MACRO) : -1;
}

static void report_member(scanner_t *s, const cpp_macro_t *row, const argument_t *a, int32_t owner) {
    slice_t none = {0};
    if (a->name.len && !a->is_string) {
        int32_t index = add_symbol(s, (cbm_sym_kind_t)row->kind, a->name, none, row->flags | CBM_SYMF_VIA_MACRO);
        if (owner >= 0) {
            set_parent(s, index, owner);
        }
    }
}

/* UE_DECLARE_ERROR(..., (FString, Name, TEXT("")), (int32, Count)) */
static void report_tuples(scanner_t *s, const cpp_macro_t *row, const token_t *group, int32_t owner) {
    reader_t r = read_inside(s, group);
    token_t t;
    bool starts = true;
    while (read_token(&r, &t)) {
        argument_t a;
        if (starts && t.kind == T_PARENS && get_argument(s, &t, 1, &a)) {
            report_member(s, row, &a, owner);
        }
        starts = is_ch(&t, ',');
    }
}

/* DEFINE_LATENT_AUTOMATION_COMMAND_TWO_PARAMETER(FCommand, int32, Count, FString, Name) */
static void report_pairs(scanner_t *s, const cpp_macro_t *row, const token_t *group, int32_t owner) {
    enum { MAX_ARGUMENTS = 32 };
    argument_t a;
    for (uint32_t i = row->qual; i < MAX_ARGUMENTS && get_argument(s, group, i, &a); i += 2) {
        report_member(s, row, &a, owner);
    }
}

/* TF_DEBUG_CODES(CODE_A, CODE_B) */
static void report_each(scanner_t *s, const cpp_macro_t *row, const token_t *group) {
    reader_t r = read_inside(s, group);
    token_t t;
    bool starts = true;
    while (read_token(&r, &t)) {
        argument_t a = {.name = token_text(s, &t)};
        if (starts && t.kind == T_NAME) {
            report_member(s, row, &a, -1);
        }
        starts = is_ch(&t, ',');
    }
}

/* Reports the rows of a macro. Returns the first symbol, -1 if none; *last = the last one. */
static int32_t report_rows(scanner_t *s, const cpp_macro_t *row, int rows, const token_t *group, int32_t *last) {
    int32_t first = -1;
    *last = -1;
    uint32_t before = s->sink->count;
    for (int i = 0; i < rows; i++) {
        argument_t a;
        if (i && row[i].arg == ARG_STRING && !get_argument(s, group, ARG_STRING, &a)) {
            continue; /* no second name */
        }
        if (row[i].arg == ARG_TUPLES) {
            report_tuples(s, &row[i], group, first);
            continue;
        }
        if (row[i].arg == ARG_EACH) {
            report_each(s, &row[i], group);
            continue;
        }
        if (row[i].arg == ARG_PAIRS) {
            report_pairs(s, &row[i], group, first);
            continue;
        }
        int32_t index = report_row(s, &row[i], group);
        if (index >= 0) {
            first = first < 0 ? index : first;
            *last = index;
            set_end_line(s, index, line_at(s, group->end));
        }
    }
    for (uint32_t i = before; i < s->sink->count; i++) {
        s->sink->items[i].decl_offset = group->pos;
        s->sink->items[i].end_offset = group->end;
    }
    return first;
}

static void open_class(scanner_t *s, scope_kind_t kind, int32_t own, const char *name, uint32_t len, char close) {
    scope_t *scope = push_scope(s, kind, own, close);
    if (scope) {
        scope->name = name;
        scope->name_len = len;
        scope->type = close != 0;
        scope->is_typedef = s->st.is_typedef;
        scope->indent = s->recovering ? line_indent(s, s->p) : 0;
    }
}

static void close_macro_scope(scanner_t *s) {
    scope_t *scope = top_scope(s);
    if (scope && !scope->close) {
        set_end_line(s, scope->own, line_at(s, offset_of(s, s->p)));
        set_end_line(s, scope->twin, line_at(s, offset_of(s, s->p)));
        set_end_offset(s, scope->own, offset_of(s, s->p));
        s->st.scopes--;
    }
}

/* Goes back to `p` inside the call that has just been skipped. Never twice to one position: a "#else" in the
 * arguments brings back the state from before the call. The conditionals of the arguments will be read again. */
static bool go_back(scanner_t *s, const char *p) {
    uint32_t pos = offset_of(s, p);
    uint32_t frames = s->st.group_frames;
    if (pos <= s->entered || s->dead_frames || s->frames < frames || !spend(s, s->p - p)) {
        return false;
    }
    if (s->frames > frames) {
        const frame_t *f = &s->frame[frames];
        s->save_top = f->save_top;
        s->plain_c = f->plain_c;
        s->mirror = f->mirror;
        s->frames = frames;
    }
    s->entered = pos;
    s->p = p;
    s->line_start = starts_line(s, p);
    return true;
}

/* EOS_STRUCT(Name, (int a; int b;)); EOS_ENUM(Name, A = 1, B): reads on inside the call. */
static void enter_arguments(scanner_t *s, const cpp_macro_t *row, const token_t *call) {
    token_t group = *call;
    int32_t last;
    int32_t own = report_rows(s, row, 1, &group, &last);
    reader_t r = read_inside(s, &group);
    token_t t;
    while (read_token(&r, &t) && !is_ch(&t, ',')) {}
    bool ignored = false;
    const char *p = skip_space(s, r.p, &ignored);
    bool is_class = row->action == MA_CLASS_ARGS;
    if (own < 0 || (is_class && *p != '(') || s->st.scopes == MAX_SCOPES || !go_back(s, p + is_class)) {
        new_declaration(s);
        return;
    }
    s->st.is_typedef = false;
    const cbm_symbol_t *sym = &s->sink->items[own];
    open_class(s, is_class ? IN_CLASS : IN_ENUM, own, sym->name, sym->name_len, ')');
    top_scope(s)->type = false;
    new_declaration(s);
}

/* A macro that heads a block in braces. */
static void open_block(scanner_t *s, const cpp_macro_t *row, const token_t *group, const char *brace) {
    int32_t last;
    int32_t own = *brace == '{' || row->action != MA_NAMESPACE ? report_rows(s, row, 1, group, &last) : -1;
    if (*brace == '{' && s->st.scopes < MAX_SCOPES) {
        s->p = brace;
        if (own >= 0) {
            s->sink->items[own].body_offset = offset_of(s, brace);
        }
        bool is_enum = row->action == MA_ENUM_BRACE;
        scope_kind_t kind = is_enum ? IN_ENUM : row->action == MA_NAMESPACE ? IN_NAMESPACE : IN_CLASS;
        const char *name = own >= 0 ? s->sink->items[own].name : NULL;
        open_class(s, kind, own, name, own >= 0 ? s->sink->items[own].name_len : 0, '}');
        top_scope(s)->type = kind != IN_NAMESPACE;
        s->p++;
    }
    new_declaration(s);
}

/* Only macros and specifiers stand in front of token `end`. */
static bool only_prefixes(const scanner_t *s, uint32_t end) {
    decl_t ignored = {0};
    for (uint32_t i = behind_constraint(s); i < end;) {
        uint32_t next = skip_specifier(s, &ignored, i);
        if (next == i && !is_caps_name(token(s, i)) && !is_export_macro(s, token(s, i)) &&
            token(s, i)->kind != T_TYPE) {
            return false;
        }
        i = next == i ? i + 1 : next;
    }
    return true;
}

/* ---- lists of unknown macros ---- */

/* "Name" in "(Name)" or "(Name, ...)", nothing else. */
static slice_t first_name(scanner_t *s, const token_t *group) {
    reader_t r = read_inside(s, group);
    token_t name;
    token_t next;
    slice_t none = {0};
    bool single = read_token(&r, &name) && name.kind == T_NAME && (!read_token(&r, &next) || is_ch(&next, ','));
    return single ? token_text(s, &name) : none;
}

static void report_listed(scanner_t *s, slice_t name) {
    cbm_sym_kind_t kind = in_enum(s) ? CBM_SYM_ENUM_MEMBER : in_class(s) ? CBM_SYM_FIELD : CBM_SYM_VARIABLE;
    slice_t none = {0};
    int32_t index = add_symbol(s, kind, name, none, CBM_SYMF_DEFINITION | CBM_SYMF_VIA_MACRO);
    set_end_line(s, index, line_at(s, name.pos));
}

/* FName, UObject, EKind, TArray, IThing, int32, size_t: the macro does something with a type that exists already. */
static bool looks_like_type(slice_t name) {
    const char *p = name.text;
    bool engine_type = name.len > 2 && memchr("FUETI", p[0], 5) && is_upper(p[1]) && is_lower(p[2]);
    const char *digits = p + (*p == 'u');
    bool number = name.len > 4 && memcmp(digits, "int", 3) == 0 && is_digit(digits[3]);
    return engine_type || number || ends_with(name, "_t") || (p[0] == '_' && p[1] == '_');
}

static bool is_repeated_name(const series_t *list, slice_t name) {
    for (uint32_t i = 0; i < list->count && i < SERIES_MIN; i++) {
        if (same_slice(name, list->names[i].text, list->names[i].len)) {
            return true;
        }
    }
    return false;
}

/* Has this file declared one of the first names already? */
static bool lists_known_names(scanner_t *s, const series_t *list) {
    const cbm_sym_sink_t *sink = s->sink;
    if (!spend(s, sink->count)) {
        return true;
    }
    for (uint32_t i = 0; i < sink->count; i++) {
        const cbm_symbol_t *sym = &sink->items[i];
        for (uint32_t k = 0; sym->kind != CBM_SYM_MACRO && k < SERIES_MIN; k++) {
            if (same_slice(list->names[k], sym->name, sym->name_len)) {
                return true;
            }
        }
    }
    return false;
}

/* A complete call of a macro that the table does not know. A list of such calls, each with another name in front,
 * makes something of these names: enumerators, constants, members. */
static void note_unknown_call(scanner_t *s, const token_t *macro, const token_t *group) {
    series_t *list = &s->series;
    slice_t text = token_text(s, macro);
    slice_t name = first_name(s, group);
    bool same = list->count && same_slice(text, list->macro.text, list->macro.len) && list->symbols == s->sink->count &&
                list->scope == scope_symbol(s);
    if (name.len && (looks_like_type(name) || (same && is_repeated_name(list, name)))) {
        name.len = 0;
    }
    if (!same || !name.len) {
        list->count = 0;
        list->macro = text;
        list->scope = scope_symbol(s);
    }
    if (name.len) {
        if (list->count < SERIES_MIN) {
            list->names[list->count] = name;
        }
        list->count++;
        if (list->count == SERIES_MIN) {
            list->known = cpp_macro_uses_names(text.text, text.len) || lists_known_names(s, list);
            for (uint32_t i = 0; !list->known && i < SERIES_MIN; i++) {
                report_listed(s, list->names[i]);
            }
        } else if (list->count > SERIES_MIN && !list->known) {
            report_listed(s, name);
        }
    }
    list->symbols = s->sink->count;
}

/* A call nobody knows, alone on its line: it is complete without a ';'. Or it is a type: LOCAL(void) <line> f(x); */
static void drop_unknown_call(scanner_t *s, uint32_t macro) {
    bool new_line = false;
    const char *next = peek(s, &new_line);
    bool ends = next == s->end || *next == '}';
    bool attribute = *next == '[' && next[1] == '[';
    if ((ends || (new_line && (attribute || !strchr("{:;=([,-)&*", *next)))) && only_prefixes(s, macro) &&
        !in_enum(s)) {
        note_unknown_call(s, token(s, macro), token(s, macro + 1));
        s->st.count = 0;
        s->st.after_macro = true;
    }
}

/* The call starts a declaration of its own although the one before has no ';'. */
static void separate_from_pending(scanner_t *s, uint32_t macro, uint32_t *group) {
    if (!only_prefixes(s, macro)) {
        token_t call[2] = {s->tokens[macro], s->tokens[*group]};
        s->st.count = macro;
        finish_lost(s);
        s->tokens[0] = call[0];
        s->tokens[1] = call[1];
        s->st.count = 2;
        *group = 1;
    }
}

/* MY_TEST(Suite) { int a; TEST_METHOD(One) { ... } }: a class, not a function. */
static bool holds_test_methods(scanner_t *s, const char *p) {
    enum { LOOK_AHEAD = 4096 };
    static const char method[] = "TEST_METHOD";
    const char *end = s->end - p > LOOK_AHEAD ? p + LOOK_AHEAD : s->end;
    for (; (p = find_char(p, end, 'T')) < end; p++) {
        if (memcmp(p, method, sizeof method - 1) == 0) {
            return true;
        }
        if (p[-1] == '\n' && p[1] == 'E') {
            return false; /* the next test */
        }
    }
    return false;
}

static void apply_macro(scanner_t *s, const cpp_macro_t *row, int rows, uint32_t macro) {
    uint32_t at = macro + 1;
    const char *next = peek(s, NULL);
    if (row->action == MA_ATTR) {
        if (row->flags & CBM_SYMF_REFLECTED) {
            separate_from_pending(s, macro, &at);
        }
        s->st.count = at - 1;
        s->st.flags |= row->flags;
        return;
    }
    if (row->action >= MA_CLASS_BRACE && row->action <= MA_ENUM_BRACE && *next != '{') {
        drop_unknown_call(s, macro);
        return;
    }
    if (row->action == MA_BODY && *next != '{') {
        return;
    }
    if (row->action == MA_TERMINATES) {
        s->st.count = macro;
        if (*next != ';') {
            finish_declaration(s, END_SEMICOLON, offset_of(s, s->p));
        }
        return;
    }
    if (row->action == MA_BODY && holds_test_methods(s, next + 1)) {
        separate_from_pending(s, macro, &at);
        token_t suite = s->tokens[at];
        open_block(s, row, &suite, next);
        return;
    }
    separate_from_pending(s, macro, &at);
    token_t group = s->tokens[at];
    int32_t last;
    switch (row->action) {
    case MA_NAME:
    case MA_BODY: {
        int32_t first = report_rows(s, row, rows, &group, &last);
        new_declaration(s);
        if (*next == '{') {
            s->p = next;
            start_body(s, first, last);
        }
        return;
    }
    case MA_OPEN:
    case MA_OPEN_ARGS: {
        int32_t own = report_rows(s, row, 1, &group, &last);
        if (own >= 0) {
            scope_kind_t kind = row->kind == CBM_SYM_NAMESPACE ? IN_NAMESPACE : IN_CLASS;
            open_class(s, kind, own, s->sink->items[own].name, s->sink->items[own].name_len, 0);
        }
        s->st.quiet = row->action == MA_OPEN_ARGS && (*next == ':' || *next == '{');
        if (!s->st.quiet) {
            new_declaration(s);
        }
        return;
    }
    case MA_CLOSE:
        close_macro_scope(s);
        new_declaration(s);
        return;
    case MA_CLASS_ARGS:
    case MA_ENUM_ARGS:
        enter_arguments(s, row, &group);
        return;
    default:
        open_block(s, row, &group, next);
    }
}

/* Does the call wrap whole declarations? PACK(struct X { ... }), STAT(int32 Count = 0;), DEPRECATEDIN_1_1(int f(int)),
 * DEPRECATED_CALL("use g", int f(int)) */
static bool wraps_declarations(scanner_t *s, uint32_t macro, uint32_t *start) {
    reader_t r = read_inside(s, token(s, macro + 1));
    token_t t;
    bool wrapper = contains(s, token(s, macro), "DEPRECATED");
    bool any = read_token(&r, &t);
    if (any && wrapper && t.kind == T_STRING) {
        any = read_token(&r, &t) && is_ch(&t, ',') && read_token(&r, &t);
    }
    if (!any || (t.kind != T_KEYWORD && t.kind != T_NAME)) {
        return false;
    }
    *start = t.pos;
    bool type = is_type_key(&t) || is_kw(&t, KW_TYPEDEF);
    bool comma = false;
    uint32_t words = 1;
    while (read_token(&r, &t)) {
        if (is_ch(&t, ';') || (type && t.kind == T_BRACES)) {
            return !comma;
        }
        if (wrapper && t.kind == T_PARENS && words > 1) {
            return true;
        }
        comma |= is_ch(&t, ',') && words == 1;
        words++;
    }
    return false;
}

/* Reads the argument of such a call as if the macro was not there. */
static bool enter_wrapper(scanner_t *s, uint32_t macro) {
    uint32_t start = 0;
    if (!only_prefixes(s, macro) || s->st.scopes == MAX_SCOPES || !wraps_declarations(s, macro, &start) ||
        !go_back(s, s->src + start)) {
        return false;
    }
    const scope_t *outer = top_scope(s);
    scope_t *scope = push_scope(s, outer ? (scope_kind_t)outer->kind : IN_NAMESPACE, -1, ')');
    if (outer) {
        scope->name = outer->name;
        scope->name_len = outer->name_len;
        scope->non_public = outer->non_public;
    }
    new_declaration(s);
    return true;
}

/* Worth a look into the table: two capital letters or '_' at the start, and a '_' or no small letter in the name. */
static bool may_be_macro(const scanner_t *s, const token_t *t) {
    const char *p = s->src + t->pos;
    uint32_t len = t->end - t->pos;
    if (is_lower(p[1])) {
        return cpp_macro_is_mixed_case(p, len);
    }
    return (is_upper(p[0]) || p[0] == '_') && (is_upper(p[1]) || p[1] == '_') &&
           ((t->flags & TF_CAPS) || memchr(p, '_', len));
}

/* The last two tokens are a name and its parentheses. */
static void after_call(scanner_t *s) {
    uint32_t macro = s->st.count - 2;
    const token_t *t = token(s, macro);
    if (!may_be_macro(s, t) || s->st.has_equals || s->st.in_operator || s->st.quiet) {
        return;
    }
    if (macro && (token(s, macro - 1)->kind == T_SCOPE || is_ch(token(s, macro - 1), '~'))) {
        return;
    }
    int rows = 0;
    const cpp_macro_t *row = cpp_macro_find(s->src + t->pos, t->end - t->pos, &rows);
    if (row) {
        apply_macro(s, row, rows, macro);
    } else if ((t->flags & TF_CAPS) && !enter_wrapper(s, macro)) {
        drop_unknown_call(s, macro);
    }
}
