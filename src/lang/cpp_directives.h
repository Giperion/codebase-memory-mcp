/* Preprocessor lines: macros become symbols, the branches of a conditional are all read, each from the same state. */

static void finish_lost(scanner_t *s); /* the declaration ends without its ';' or '{' */

/* From inside a directive to its line end, over continuation lines and comments. */
static const char *skip_directive_slowly(scanner_t *s, const char *p) {
    while (p < s->end) {
        if (*p == '\n') {
            if (!continues(s, p)) {
                return p;
            }
            p++;
        } else if (*p == '\'') {
            p += p[1] && p[2] == '\'' ? 3 : 1; /* prose in #error has apostrophes */
        } else {
            p = skip_literal_or_comment(s, p);
        }
    }
    return s->end;
}

static const char *skip_directive(scanner_t *s, const char *from) {
    for (const char *p = from; p < s->end; p += STRIDE) {
        block_t v = load_block(p);
        uint32_t m = to_mask(either(equal_block(v, '\n'), equal_block(v, '/')));
        for (; m; m &= m - 1) {
            const char *q = p + first_bit(m);
            if (q >= s->end) {
                return s->end;
            }
            if (*q == '/' && q[1] == '*') {
                return skip_directive_slowly(s, from); /* a comment may go on behind the line end; or a string */
            }
            if (*q == '\n' && !continues(s, q)) {
                return q;
            }
        }
    }
    return s->end;
}

/* ---- conditionals ---- */

static void take_snapshot(scanner_t *s, snapshot_t *shot) {
    uint32_t scopes = s->st.scopes * (uint32_t)sizeof(scope_t);
    uint32_t tokens = s->st.count * (uint32_t)sizeof(token_t);
    shot->state = s->st;
    shot->scopes_at = s->save_top;
    shot->tokens_at = s->save_top + scopes;
    memcpy(s->save + shot->scopes_at, s->scopes, scopes);
    memcpy(s->save + shot->tokens_at, s->tokens, tokens);
    s->save_top += (scopes + tokens + 15u) & ~15u;
}

static void restore_snapshot(scanner_t *s, const snapshot_t *shot) {
    s->st = shot->state;
    memcpy(s->scopes, s->save + shot->scopes_at, s->st.scopes * sizeof(scope_t));
    memcpy(s->tokens, s->save + shot->tokens_at, s->st.count * sizeof(token_t));
}

static bool has_room(const scanner_t *s) {
    return s->save_top + 2 * (sizeof s->scopes + sizeof s->tokens) < SAVE_BYTES;
}

static bool same_nesting(const scanner_t *s, const state_t *other, const scope_t *scopes) {
    const state_t *st = &s->st;
    if (st->mode != other->mode || st->scopes != other->scopes) {
        return false;
    }
    if (st->mode != IN_DECLARATION && (st->depth != other->depth || st->braces != other->braces)) {
        return false;
    }
    return !st->scopes || (s->scopes[st->scopes - 1].own == scopes[st->scopes - 1].own &&
                           s->scopes[st->scopes - 1].parent == scopes[st->scopes - 1].parent);
}

static bool nesting_changed(const scanner_t *s, const frame_t *f) {
    return !same_nesting(s, &f->before.state, (const scope_t *)(const void *)(s->save + f->before.scopes_at));
}

/* What the branches of a conditional tell about a name: 1 = it is defined and not 0, -1 = it is not, 0 = nothing. */
typedef struct {
    int branch, others;
} truth_t;

/* Over "!", "defined" and "(" to the first name of a condition. */
static const char *first_operand(const char *p, const char *end, bool *negative) {
    for (;; p++) {
        if (*p == '!') {
            *negative = !*negative;
        } else if (*p == 'd' && end - p > 7 && memcmp(p, "defined", 7) == 0 && !is_name_char(p[7])) {
            p += 6;
        } else if (*p != ' ' && *p != '\t' && *p != '(') {
            return p;
        }
    }
}

/* "CPP && WITH_EDITOR // comment": `p` is at the first operand, `negative` if a "!" stands in front. */
static truth_t truth_of(const char *name, const char *p, const char *end, bool negative) {
    truth_t none = {0, 0};
    size_t len = strlen(name);
    if (*p != *name || (size_t)(end - p) < len || memcmp(p, name, len) != 0 || is_name_char(p[len])) {
        return none;
    }
    int value = negative ? -1 : 1;
    truth_t truth = {value, -value};
    for (p += len; p < end && !(*p == '/' && (p[1] == '/' || p[1] == '*')); p++) {
        if (*p == '<' || *p == '!') {
            return none; /* __cplusplus < 201103L */
        }
        truth.others = *p == '&' || *p == '>' || *p == '=' ? 0 : truth.others;
        truth.branch = *p == '|' ? 0 : truth.branch;
    }
    return truth;
}

/* `p` is behind the "if", "ifdef" or "ifndef" at `word`. */
static void read_condition(scanner_t *s, frame_t *f, const char *word, const char *p, const char *end) {
    bool negative = p - word > 2 && word[2] == 'n';
    f->plain_c = f->other_plain_c = s->plain_c;
    f->mirror = f->other_mirror = s->mirror;
    const char *name = first_operand(p, end, &negative);
    if (s->plain_c) {
        truth_t cpp = truth_of("__cplusplus", name, end, negative);
        s->plain_c = cpp.branch != 1;
        f->other_plain_c = cpp.others != 1;
    }
    if (p - word == 2 && !s->mirror) {
        truth_t compiled = truth_of(cpp_compiled_macro, name, end, negative);
        s->mirror = compiled.branch == -1;
        f->other_mirror = compiled.others == -1;
    }
}

static void open_conditional(scanner_t *s, bool taken, const char *word, const char *p, const char *end) {
    if (s->frames == MAX_FRAMES || s->dead_frames) {
        s->dead_frames++; /* nested too deeply: read all branches one after the other */
        return;
    }
    frame_t *f = &s->frame[s->frames++];
    f->save_top = s->save_top;
    f->saved = has_room(s);
    f->has_branch = false;
    f->taken = taken;
    read_condition(s, f, word, p, end);
    if (f->saved) {
        take_snapshot(s, &f->before);
    }
}

/* The declaration at the end of a branch goes on behind the "#endif": report it now, it is about to be replaced. */
static void finish_branch(scanner_t *s, const frame_t *f) {
    bool changed = s->st.serial != f->before.state.serial || s->st.count != f->before.state.count;
    if (s->st.mode == IN_DECLARATION && s->st.count && changed) {
        finish_lost(s);
    }
}

static void end_abandoned_scopes(scanner_t *s, const frame_t *f) {
    uint32_t line = line_at(s, offset_of(s, s->p));
    for (uint32_t i = f->before.state.scopes; i < s->st.scopes; i++) {
        set_end_line(s, s->scopes[i].own, line);
    }
}

static void change_branch(scanner_t *s, frame_t *f) {
    finish_branch(s, f);
    if (nesting_changed(s, f)) {
        end_abandoned_scopes(s, f);
        if (!f->has_branch) {
            take_snapshot(s, &f->branch);
            f->has_branch = true;
        }
    }
    restore_snapshot(s, &f->before);
}

static void next_branch(scanner_t *s) {
    if (s->dead_frames || !s->frames) {
        return;
    }
    frame_t *f = &s->frame[s->frames - 1];
    if (f->saved) {
        change_branch(s, f);
    }
    s->plain_c = f->other_plain_c;
    s->mirror = f->other_mirror;
}

/* Scopes and bodies that every branch opens anew end together. */
static void link_twins(scanner_t *s, const frame_t *f) {
    const scope_t *others = (const scope_t *)(const void *)(s->save + f->branch.scopes_at);
    uint32_t depth = s->st.scopes < f->branch.state.scopes ? s->st.scopes : f->branch.state.scopes;
    for (uint32_t i = f->before.state.scopes; i < depth; i++) {
        if (s->scopes[i].own != others[i].own) {
            s->scopes[i].twin = others[i].own;
        }
    }
    if (s->st.mode == IN_BODY && f->branch.state.mode == IN_BODY && f->before.state.mode != IN_BODY) {
        s->st.body_twin = f->branch.state.body_first;
    }
}

/* Goes on with the last branch, unless only an earlier one opened or closed something: a missing "#else" counts as an
 * empty branch, and "#ifdef __cplusplus / extern "C" { / #endif" must stay open. */
static void close_conditional(scanner_t *s) {
    if (s->dead_frames) {
        s->dead_frames--;
        return;
    }
    if (!s->frames) {
        return;
    }
    frame_t *f = &s->frame[--s->frames];
    if (f->saved && f->has_branch) {
        if (nesting_changed(s, f)) {
            link_twins(s, f);
        } else {
            finish_branch(s, f);
            restore_snapshot(s, &f->branch);
        }
    }
    s->save_top = f->save_top;
    s->plain_c = f->plain_c;
    s->mirror = f->mirror;
}

/* Over a branch that is never compiled, to the '#' of the directive that ends it. */
static const char *skip_dead_branch(scanner_t *s, const char *p) {
    uint32_t depth = 0;
    while (p < s->end) {
        block_t v = load_block(p);
        uint32_t m = to_mask(either(equal_block(v, '#'), either(equal_block(v, '/'), equal_block(v, '"'))));
        if (!m) {
            p += STRIDE;
            continue;
        }
        p += first_bit(m);
        if (p >= s->end) {
            break;
        }
        if (*p != '#') {
            p = skip_literal_or_comment(s, p);
            continue;
        }
        const char *word = p + 1;
        if (starts_line(s, p)) {
            while (*word == ' ' || *word == '\t') {
                word++;
            }
            if (word[0] == 'i' && word[1] == 'f') {
                depth++;
            } else if (word[0] == 'e' && (word[1] == 'l' || (word[1] == 'n' && word[2] == 'd'))) {
                if (!depth) {
                    return p;
                }
                depth -= word[1] == 'n';
            }
        }
        p = word;
    }
    return s->end;
}

/* The value of a condition that is a plain literal: 0, 1, true, false; -1 for everything else. */
static int literal_condition(const char *p, const char *end) {
    while (p < end && (*p == ' ' || *p == '\t')) {
        p++;
    }
    const char *q = p;
    while (q < end && is_name_char(*q)) {
        q++;
    }
    const char *rest = q;
    while (rest < end && is_blank(*rest)) {
        rest++;
    }
    if (rest < end && !(rest[0] == '/' && (rest[1] == '/' || rest[1] == '*'))) {
        return -1;
    }
    if ((q - p == 1 && *p == '0') || (q - p == 5 && memcmp(p, "false", 5) == 0)) {
        return 0;
    }
    return (q - p == 1 && *p == '1') || (q - p == 4 && memcmp(p, "true", 4) == 0) ? 1 : -1;
}

/* ---- #define ---- */

static bool has_lower(slice_t name) {
    return !is_caps(name.text, name.len);
}

/* The last argument of a pasting macro: "UE_JOIN(PREFIX, MapBase)" -> MapBase. */
static bool pasted_suffix(const char *p, const char *end, slice_t *suffix) {
    const char *open = find_char(p, end, '(');
    const char *comma = open < end ? find_char(open, end, ',') : end;
    if (comma == end || !is_caps(p, (uint32_t)(open - p))) {
        return false;
    }
    for (p = comma + 1; p < end && is_blank(*p); p++) {}
    suffix->text = p;
    suffix->len = (uint32_t)(name_end(p, end) - p);
    p += suffix->len;
    while (p < end && is_blank(*p)) {
        p++;
    }
    return suffix->len && p < end && *p == ')';
}

static bool ends_with_any_case(slice_t text, slice_t suffix) {
    if (suffix.len >= text.len) {
        return false;
    }
    for (uint32_t i = 0; i < suffix.len; i++) {
        char c = suffix.text[i];
        if (text.text[text.len - suffix.len + i] != (is_lower(c) ? (char)(c - 'a' + 'A') : c)) {
            return false;
        }
    }
    return true;
}

/* Remembers what a class whose head names this macro is really called:
 *   #define UE_STRING_CLASS FString             the name itself
 *   #define TMAP UE_JOIN(UE_TMAP_PREFIX, Map)   TMAP, spelled with the suffix that is pasted on: TMap
 * True if the value is a plain name. */
static bool remember_rename(scanner_t *s, slice_t macro, const char *value, const char *end) {
    slice_t name = {value, (uint32_t)(name_end(value, end) - value), macro.pos};
    if (!is_caps(macro.text, macro.len) || !is_upper(*value)) {
        return false;
    }
    bool plain = value + name.len == end;
    if (!plain) {
        slice_t suffix;
        if (!pasted_suffix(value, end, &suffix) || !ends_with_any_case(macro, suffix)) {
            return false;
        }
        const char *copy = cbm_sym_sink_text(s->sink, macro.text, macro.len);
        if (!copy) {
            return false;
        }
        memcpy((char *)(uintptr_t)copy + macro.len - suffix.len, suffix.text, suffix.len);
        name.text = copy;
        name.len = macro.len;
    } else if (!has_lower(name)) {
        return false;
    }
    rename_t *r = &s->renames[s->rename_count++ % MAX_RENAMES];
    r->macro = macro.text;
    r->macro_len = macro.len;
    r->name = name.text;
    r->name_len = name.len;
    return plain;
}

static bool ends_with(slice_t text, const char *suffix) {
    size_t len = strlen(suffix);
    return text.len >= len && memcmp(text.text + text.len - len, suffix, len) == 0;
}

/* The word behind the '#' of the next line that is not empty; `*p` moves behind it and the blanks that follow. */
static slice_t next_directive(const char **p) {
    const char *at = *p;
    slice_t word = {0};
    while (is_blank(*at) || *at == '\r' || *at == '\n') {
        at++;
    }
    if (*at != '#') {
        return word;
    }
    for (at++; is_blank(*at); at++) {}
    word.text = at;
    while (is_lower(*at)) {
        at++;
    }
    word.len = (uint32_t)(at - word.text);
    while (is_blank(*at)) {
        at++;
    }
    *p = at;
    return word;
}

/* The macro has the name of a class for one shared file: "#define UE_TSPARSE_SET TSet", then #include
 * "SparseSet.h.inl", which defines "class UE_TSPARSE_SET", then "#undef UE_TSPARSE_SET". `p`: behind the #define. */
static bool names_a_class(slice_t macro, const char *p) {
    if (ends_with(macro, "_CLASS")) {
        return true;
    }
    slice_t include = next_directive(&p), file = {p + 1, 0, 0};
    if (include.len != 7 || memcmp(include.text, "include", 7) != 0 || *p != '"') {
        return false;
    }
    for (p++; *p && *p != '"' && *p != '\n'; p++) {
        file.len++;
    }
    while (*p && *p != '\n') {
        p++;
    }
    slice_t undef = next_directive(&p);
    return undef.len == 5 && memcmp(undef.text, "undef", 5) == 0 && strncmp(p, macro.text, macro.len) == 0 &&
           !is_name_char(p[macro.len]) && ends_with(file, ".h.inl") && !ends_with(macro, "_PREFIX");
}

static void read_define(scanner_t *s, const char *p, const char *end) {
    slice_t none = {0};
    slice_t name = {p, (uint32_t)(word_end(s, p, end) - p), offset_of(s, p)};
    if (!name.len || is_digit(*p)) {
        return;
    }
    uint16_t annotations = s->st.flags;
    s->st.flags = 0;
    int32_t index = add_symbol(s, CBM_SYM_MACRO, name, none, CBM_SYMF_DEFINITION);
    const char *value = p + name.len;
    bool plain = *value != '(';
    while (value < end && is_blank(*value)) {
        value++;
    }
    while (end > value && is_blank(end[-1])) {
        end--;
    }
    if (plain && value < end && remember_rename(s, name, value, end) && names_a_class(name, end) && s->header) {
        /* The class itself is in a shared file that this one includes: "#include "UnrealString.h.inl"". */
        slice_t real = {value, (uint32_t)(end - value), offset_of(s, value)};
        int32_t type = add_symbol(s, CBM_SYM_CLASS, real, none, CBM_SYMF_DEFINITION | CBM_SYMF_VIA_MACRO);
        if (type >= 0) {
            s->sink->items[type].parent = -1;
            s->sink->items[type].flags &= (uint16_t)~CBM_SYMF_NON_PUBLIC;
        }
    }
    s->st.flags = annotations;
    if (index >= 0) {
        cbm_symbol_t *sym = &s->sink->items[index];
        sym->parent = -1; /* macros have no scope */
        sym->flags &= (uint16_t)~CBM_SYMF_NON_PUBLIC;
        sym->end_line = line_at(s, offset_of(s, end));
        sym->end_offset = offset_of(s, end);
    }
}

/* ---- any directive ---- */

static bool is_word(const char *p, const char *end, const char *word) {
    size_t len = strlen(word);
    return (size_t)(end - p) == len && memcmp(p, word, len) == 0;
}

/* s->p is at the '#' that starts a line. Moves behind the directive; may replace the whole state. */
static void read_directive(scanner_t *s) {
    const char *p = s->p + 1;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    const char *word = p;
    while (is_lower(*p)) {
        p++;
    }
    const char *line_end = skip_directive(s, p);
    const char *next = line_end;
    if (is_word(word, p, "define")) {
        while (p < line_end && is_blank(*p)) {
            p++;
        }
        read_define(s, p, line_end);
    } else if (word[0] == 'i' && word[1] == 'f') {
        int value = p - word == 2 ? literal_condition(p, line_end) : -1;
        open_conditional(s, value == 1, word, p, line_end);
        if (value == 0) {
            next = skip_dead_branch(s, line_end);
        }
    } else if (word[0] == 'e' && word[1] == 'l') {
        bool dead = !s->dead_frames && s->frames && s->frame[s->frames - 1].taken;
        next_branch(s);
        if (dead) {
            next = skip_dead_branch(s, line_end);
        }
    } else if (is_word(word, p, "endif")) {
        close_conditional(s);
    } else if (is_word(word, p, "include") && s->st.mode == IN_DECLARATION && s->st.has_equals) {
        finish_lost(s); /* int table[] = <line end> #include "table.h" */
    }
    s->p = next;
    s->line_start = true;
}
