/* As much Objective-C as Apple headers and mixed sources need: "@interface Name ... @end" is a class, "- (void)name:"
 * a method. Everything else behind an '@' is ignored. */

/* The class of "@interface Name : Base <Protocol>" and "@implementation Name (Category)". */
static void open_objc_class(scanner_t *s, const char *p, cbm_sym_kind_t kind) {
    bool ignored = false;
    p = skip_space(s, p, &ignored);
    const char *end = name_end(p, s->end);
    slice_t none = {0};
    const char *line_end = find_char(end, s->end, '\n');
    s->p = line_end;
    if (kind == CBM_SYM_INTERFACE && find_char(end, line_end, ';') < line_end) {
        return; /* "@protocol A, B;" */
    }
    new_declaration(s);
    int32_t own = add_symbol(s, kind, slice(s, offset_of(s, p), offset_of(s, end)), none, CBM_SYMF_DEFINITION);
    scope_t *scope = push_scope(s, IN_CLASS, own, 0);
    if (scope) {
        scope->objc = true;
    }
    const char *brace = find_char(end, line_end, '{');
    if (brace == line_end) {
        bool next_line = false;
        const char *next = skip_space(s, line_end, &next_line);
        brace = next < s->end && *next == '{' ? next : line_end;
    }
    s->p = brace;
    if (brace != line_end && push_scope(s, IN_CLASS, -1, '}')) {
        s->p++; /* its variables */
    }
}

/* At '@'. */
static void read_at_sign(scanner_t *s) {
    const char *word = s->p + 1;
    const char *end = name_end(word, s->end);
    s->p = word;
    if (is_word(word, end, "interface") || is_word(word, end, "implementation")) {
        open_objc_class(s, end, CBM_SYM_CLASS);
    } else if (is_word(word, end, "protocol")) {
        open_objc_class(s, end, CBM_SYM_INTERFACE);
    } else if (is_word(word, end, "end")) {
        s->p = end;
        if (s->st.scopes && top_scope(s)->objc) {
            close_macro_scope(s);
        }
        new_declaration(s);
    } else if (is_word(word, end, "property") || is_word(word, end, "optional") || is_word(word, end, "required")) {
        s->p = end;
        new_declaration(s);
    } else if (is_word(word, end, "class") || is_word(word, end, "synthesize") || is_word(word, end, "dynamic")) {
        s->p = find_char(end, s->end, ';');
    }
}

/* '-' or '+' where a declaration starts: "- (int)indexOf:(id)thing from:(int)start;" is the method "indexOf". */
static bool read_objc_method(scanner_t *s) {
    if (s->st.count || !s->st.scopes || !top_scope(s)->objc) {
        return false;
    }
    reader_t r = {s, s->p + 1, s->end};
    token_t t = {0};
    slice_t name = {0};
    slice_t none = {0};
    bool stopped = false;
    while (!stopped && read_token(&r, &t)) {
        name = !name.len && t.kind == T_NAME ? token_text(s, &t) : name;
        stopped = is_ch(&t, ';') || is_ch(&t, '@') || t.kind == T_BRACES;
    }
    bool body = stopped && t.kind == T_BRACES;
    int32_t index = name.len ? add_symbol(s, CBM_SYM_METHOD, name, none, body ? CBM_SYMF_DEFINITION : 0) : -1;
    s->p = stopped ? s->src + t.pos : s->end;
    if (body) {
        start_body(s, index, index);
    }
    return true;
}
