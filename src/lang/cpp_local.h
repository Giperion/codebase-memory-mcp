/* Classes inside of function bodies. The bodies are skipped, so this is a second look at them: a search for the words
 * at vector speed, and then the scanner itself for the few classes that are found. They come out as if they were
 * written outside, "struct Run::FLocal { ... }", with the function in their scope. Enumerations, aliases and classes
 * without a name are left out. */

/* The next "struct", "class" or "union" in [p, end), or end. In comments and strings, too. */
static const char *find_type_word(const char *p, const char *end) {
    for (; p < end; p += STRIDE - 2) { /* the third letter is in the same block */
        block_t v = load_block(p);
        uint32_t m = (equal_mask(v, 's') & equal_mask(v, 'r') >> 2) | (equal_mask(v, 'c') & equal_mask(v, 'a') >> 2) |
                     (equal_mask(v, 'u') & equal_mask(v, 'i') >> 2);
        for (; m; m &= m - 1) {
            const char *q = p + first_bit(m);
            size_t len = *q == 's' ? 6 : 5;
            if (q >= end || (size_t)(end - q) <= len) {
                return end;
            }
            if (is_blank(q[len]) && !is_name_char(q[-1]) &&
                (memcmp(q, "struct", 6) == 0 || memcmp(q, "class", 5) == 0 || memcmp(q, "union", 5) == 0)) {
                return q;
            }
        }
    }
    return end;
}

/* Is it the start of a statement? `before`: the last character in front, blanks and comments left out. */
static bool begins_statement(const char *start, const char *before) {
    static const char *const words[] = {"static", "typedef", "const"};
    if (before < start) {
        return true;
    }
    for (size_t i = 0; i < sizeof words / sizeof *words; i++) {
        size_t len = strlen(words[i]);
        if ((size_t)(before + 1 - start) > len && memcmp(before + 1 - len, words[i], len) == 0) {
            return !is_name_char(before[-(ptrdiff_t)len]);
        }
    }
    return *before == '{' || *before == '}' || *before == ';' || *before == ':';
}

/* '{' of "struct X final : A, B<int> {"; NULL if it is something else, as "struct X y = {" or a class without a name.
 */
static const char *find_class_brace(scanner_t *s, const char *word, const char *end) {
    enum { LONGEST = 2000 };
    bool ignored = false;
    const char *p = skip_space(s, name_end(word, end), &ignored);
    end = end - p > LONGEST ? p + LONGEST : end;
    uint32_t parens = 0;
    if (p >= end || !is_name_start(*p)) {
        return NULL;
    }
    while (p < end) {
        char c = *p;
        if (c == '{') {
            return parens ? NULL : p;
        }
        parens += (c == '(') - (c == ')' && parens);
        if (!is_blank(c) && !is_name_char(c) && !strchr(":,<>()*&/", c)) {
            return NULL;
        }
        p = is_name_char(c) ? name_end(p, end) : skip_literal_or_comment(s, p);
    }
    return NULL;
}

/* Behind the '}' that belongs to the '{' at p, or NULL. */
static const char *behind_braces(scanner_t *s, const char *p, const char *end) {
    uint32_t depth = 0;
    const char *from = p;
    while (p < end) {
        uint32_t m = stop_mask(p, STOP_BRACES);
        if (!m) {
            p += STRIDE;
            continue;
        }
        p += first_bit(m);
        if (p >= end) {
            break;
        }
        depth += *p == '{';
        if (*p == '}' && --depth == 0) {
            return spend(s, p - from) ? p + 1 : NULL;
        }
        p = *p == '#' && starts_line(s, p) ? skip_directive(s, p + 1) : skip_literal_or_comment(s, p);
    }
    spend(s, end - from);
    return NULL;
}

/* "A::f" of "void A::f() {" */
static slice_t scope_in_function(scanner_t *s, const cbm_symbol_t *function) {
    slice_t scope = {function->name, function->name_len, 0};
    if (function->qualifier_len) {
        size_t len = (size_t)function->qualifier_len + 2 + function->name_len;
        char *text = (char *)(uintptr_t)cbm_sym_sink_text(s->sink, s->src, len);
        if (text) {
            memcpy(text, function->qualifier, function->qualifier_len);
            memcpy(text + function->qualifier_len, "::", 2);
            memcpy(text + function->qualifier_len + 2, function->name, function->name_len);
        }
        scope.text = text;
        scope.len = text ? (uint32_t)len : 0;
    }
    return scope;
}

static void read_local_class(scanner_t *s, uint32_t function, const char *start, const char *end) {
    uint32_t from = offset_of(s, start), back = s->line_pos > from ? s->line_pos - from : 0; /* see line_at() */
    if (s->budget < end - start + (int64_t)back) {
        return;
    }
    spend(s, end - start);
    const char *whole = s->end;
    bool broken = s->broken, mirror = s->mirror, plain_c = s->plain_c;
    uint32_t first = s->sink->count;
    s->p = start;
    s->end = end;
    s->line_start = false;
    s->frames = s->dead_frames = s->save_top = 0;
    s->st.scopes = 0;
    new_declaration(s);
    read_all(s);
    s->end = whole;
    s->broken = broken; /* the file itself is sound */
    s->mirror = mirror;
    s->plain_c = plain_c;
    cbm_symbol_t *own = first < s->sink->count ? &s->sink->items[first] : NULL;
    if (!own || own->parent >= 0 || own->kind < CBM_SYM_CLASS || own->kind > CBM_SYM_INTERFACE || !own->body_offset) {
        s->sink->count = first;
        return;
    }
    const cbm_symbol_t *around = &s->sink->items[function];
    slice_t scope = scope_in_function(s, around);
    for (uint32_t i = first; i < s->sink->count; i++) {
        cbm_symbol_t *sym = &s->sink->items[i];
        if (sym->parent < 0) {
            sym->parent = around->parent;
            sym->qualifier = scope.text;
            sym->qualifier_len = scope.len;
        }
    }
}

static void read_body(scanner_t *s, uint32_t function) {
    const cbm_symbol_t *sym = &s->sink->items[function];
    const char *start = s->src + sym->body_offset + 1, *end = s->src + sym->end_offset;
    const char *p = start, *before = start - 1; /* the last character that counts */
    for (const char *word = find_type_word(p, end); word < end && s->budget > 0;) {
        while (p < word) {
            const char *next =
                *p == '#' && starts_line(s, p) ? skip_directive(s, p + 1) : skip_literal_or_comment(s, p);
            bool code = !is_blank(*p) && *p != '#' && !(*p == '/' && next > p + 1);
            before = code ? next - 1 : before;
            p = next;
        }
        const char *next = p > word ? p : word + 1; /* it was in a comment or a string */
        if (p == word && begins_statement(start, before)) {
            const char *brace = find_class_brace(s, word, end), *close = brace ? behind_braces(s, brace, end) : NULL;
            if (close) {
                read_local_class(s, function, word, close);
                before = close - 1;
                p = next = close;
            }
        }
        word = find_type_word(next, end);
    }
}

typedef struct {
    uint32_t position, index;
} order_t;

static int compare_order(const void *a, const void *b) {
    const order_t *x = a, *y = b;
    return x->position != y->position ? (x->position < y->position ? -1 : 1) : x->index < y->index ? -1 : 1;
}

/* Puts the symbols from `from` on where they stand in the source, each behind its parent. */
static void sort_in(cbm_sym_sink_t *sink, uint32_t first, uint32_t from) {
    uint32_t count = sink->count - first, added = sink->count - from;
    cbm_symbol_t *copy = malloc(count * sizeof *copy);
    int32_t *moved = malloc(count * sizeof *moved);
    order_t *order = malloc(added * sizeof *order);
    if (!copy || !moved || !order) {
        free(copy);
        free(moved);
        free(order);
        sink->failed = true;
        return;
    }
    memcpy(copy, sink->items + first, count * sizeof *copy);
    for (uint32_t i = 0; i < added; i++) {
        order[i] = (order_t){copy[count - added + i].name_offset, count - added + i};
    }
    qsort(order, added, sizeof *order, compare_order);
    uint32_t a = 0, b = 0, out = 0;
    while (a < count - added || b < added) {
        bool old = b == added || (a < count - added && copy[a].name_offset < order[b].position);
        uint32_t i = old ? a++ : order[b++].index;
        moved[i] = (int32_t)(first + out);
        sink->items[first + out++] = copy[i];
    }
    for (uint32_t i = first; i < sink->count; i++) {
        int32_t parent = sink->items[i].parent;
        parent = parent >= (int32_t)first ? moved[(uint32_t)parent - first] : parent;
        sink->items[i].parent = parent < (int32_t)i ? parent : -1;
    }
    free(copy);
    free(moved);
    free(order);
}

/* Of all functions from symbol `first` on; also of the member functions of the classes that are found. */
static void read_local_classes(scanner_t *s, uint32_t first) {
    uint32_t from = s->sink->count, last_body = 0;
    for (uint32_t i = first; i < s->sink->count; i++) {
        const cbm_symbol_t *sym = &s->sink->items[i];
        bool has_code = sym->kind == CBM_SYM_FUNCTION || sym->kind == CBM_SYM_METHOD || sym->kind == CBM_SYM_TEST;
        if (has_code && sym->name_len && sym->body_offset && sym->body_offset != last_body &&
            sym->end_offset > sym->body_offset + 1) {
            last_body = sym->body_offset; /* a macro may declare two functions with one body */
            read_body(s, i);
        }
    }
    if (s->sink->count > from) {
        sort_in(s->sink, first, from);
    }
}
