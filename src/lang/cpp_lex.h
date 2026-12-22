/* Skipping what is not code: blanks, comments, strings. All functions take a position and return the one behind. */

static bool starts_line(scanner_t *s, const char *p) {
    while (p > s->src && (p[-1] == ' ' || p[-1] == '\t')) {
        p--;
    }
    return p == s->src || p[-1] == '\n' || p[-1] == '\r' || (p[-1] == '/' && p - s->src > 1 && p[-2] == '*');
}

/* `p` is at a line end: true if a backslash joins the next line. */
static inline bool continues(scanner_t *s, const char *p) {
    if (p > s->src && p[-1] == '\r') {
        p--;
    }
    return p > s->src && p[-1] == '\\';
}

static const char *skip_line_comment(scanner_t *s, const char *p) {
    for (;;) {
        p = find_char(p, s->end, '\n');
        if (p == s->end || !continues(s, p)) {
            return p;
        }
        p++;
    }
}

/* `p` is behind the opening characters. */
static const char *skip_block_comment(scanner_t *s, const char *p) {
    for (; p < s->end; p += STRIDE) {
        uint32_t m = equal_mask(load_block(p), '*');
        while (m) {
            const char *q = p + first_bit(m);
            if (q[1] == '/') {
                return q + 2 < s->end ? q + 2 : s->end;
            }
            m &= m - 1;
        }
    }
    return s->end;
}

/* Up to the closing quote; an unclosed literal ends with its line. */
static const char *skip_quoted(scanner_t *s, const char *p, char quote) {
    p++;
    while (p < s->end) {
        block_t v = load_block(p);
        uint32_t m = to_mask(either(equal_block(v, quote), either(equal_block(v, '\\'), equal_block(v, '\n'))));
        if (!m) {
            p += STRIDE;
            continue;
        }
        p += first_bit(m);
        if (*p == quote) {
            p++;
            break;
        }
        if (*p == '\n') {
            break;
        }
        p += p[1] == '\r' && p[2] == '\n' ? 3 : 2;
    }
    return p < s->end ? p : s->end;
}

static bool is_raw_prefix(scanner_t *s, const char *quote) {
    const char *p = quote - 1;
    if (p < s->src || *p != 'R') {
        return false;
    }
    if (p > s->src && p[-1] == '8' && p - s->src > 1 && p[-2] == 'u') {
        p -= 2;
    } else if (p > s->src && (p[-1] == 'L' || p[-1] == 'u' || p[-1] == 'U')) {
        p--;
    }
    return p == s->src || !is_name_char(p[-1]);
}

/* R"delimiter( ... )delimiter"; NULL if it is not one. */
static const char *skip_raw_string(scanner_t *s, const char *quote) {
    enum { MAX_DELIMITER = 16, MAX_UNCLOSED = 8 };
    if (s->unclosed_raw >= MAX_UNCLOSED) {
        return NULL; /* every failed search reads the rest of the file */
    }
    const char *delimiter = quote + 1;
    size_t len = 0;
    while (len <= MAX_DELIMITER && delimiter[len] != '(' && !is_blank(delimiter[len]) && delimiter[len] != '"') {
        len++;
    }
    if (len > MAX_DELIMITER || delimiter[len] != '(') {
        return NULL;
    }
    for (const char *p = delimiter + len; (p = find_char(p, s->end, ')')) < s->end; p++) {
        if ((size_t)(s->end - p) > len + 1 && p[len + 1] == '"' && memcmp(p + 1, delimiter, len) == 0) {
            return p + len + 2;
        }
    }
    s->unclosed_raw++;
    return NULL;
}

static const char *skip_string(scanner_t *s, const char *p) {
    if (is_raw_prefix(s, p)) {
        const char *raw_end = skip_raw_string(s, p);
        if (raw_end) {
            return raw_end;
        }
    }
    return skip_quoted(s, p, '"');
}

/* A quote between digits separates them: 1'000'000. */
static bool is_digit_separator(scanner_t *s, const char *p) {
    enum { LONGEST_NUMBER = 80 };
    if (p == s->src || !is_name_char(p[-1]) || !is_name_char(p[1])) {
        return false;
    }
    const char *first = p - 1;
    while (first > s->src && p - first < LONGEST_NUMBER && (is_name_char(first[-1]) || first[-1] == '\'')) {
        first--;
    }
    return is_digit(*first);
}

static const char *skip_char_literal(scanner_t *s, const char *p) {
    return is_digit_separator(s, p) ? p + 1 : skip_quoted(s, p, '\'');
}

/* Handles the characters every skipping loop stops at: quotes and slashes. */
static const char *skip_literal_or_comment(scanner_t *s, const char *p) {
    switch (*p) {
    case '"':
        return skip_string(s, p);
    case '\'':
        return skip_char_literal(s, p);
    case '/':
        if (p[1] == '/') {
            return skip_line_comment(s, p);
        }
        return p[1] == '*' ? skip_block_comment(s, p + 2) : p + 1;
    default:
        return p + 1;
    }
}

/* Next character that is neither blank nor comment, or the end. Sets *new_line if a line end was passed. */
static const char *skip_space(scanner_t *s, const char *p, bool *new_line) {
    while (p < s->end) {
        if (is_blank(*p)) {
            block_t v = load_block(p);
            uint32_t text = ~blank_mask(v);
            uint32_t blanks = text ? first_bit(text) : STRIDE;
            *new_line |= (equal_mask(v, '\n') & below(blanks)) != 0;
            p += blanks;
        } else if (*p == '/' && p[1] == '/') {
            p = skip_line_comment(s, p);
        } else if (*p == '/' && p[1] == '*') {
            const char *from = p;
            p = skip_block_comment(s, p + 2);
            *new_line |= find_char(from, p, '\n') != p;
        } else if (*p == '\\' && is_blank(p[1])) {
            p++;
        } else {
            return p;
        }
    }
    return s->end;
}

/* The same without a scanner position: what comes after s->p. */
static const char *peek(scanner_t *s, bool *new_line) {
    bool ignored = false;
    return skip_space(s, s->p, new_line ? new_line : &ignored);
}

/* The end of the name at `p`, also over "\<line end>" in the middle of it. */
static RARE const char *word_end(scanner_t *s, const char *p, const char *end) {
    const char *q = name_end(p, end);
    while (q < end && *q == '\\') {
        const char *next = q + (q[1] == '\r' ? 2 : 1);
        if (*next != '\n' || next + 1 >= end || !is_name_char(next[1])) {
            break;
        }
        s->split_names = true;
        q = name_end(next + 1, end);
    }
    return q;
}

/* ---- a small lexer for text inside brackets ---- */

typedef struct {
    scanner_t *s;
    const char *p, *end;
} reader_t;

static bool read_token_until(reader_t *r, token_t *t) {
    scanner_t *s = r->s;
    bool ignored = false;
    const char *p = skip_space(s, r->p, &ignored);
    if (p >= r->end) {
        r->p = r->end;
        return false;
    }
    memset(t, 0, sizeof *t);
    t->pos = offset_of(s, p);
    t->kind = T_PUNCT;
    t->ch = *p;
    if (is_name_start(*p)) {
        const char *q = word_end(s, p, r->end);
        t->kw = (uint8_t)cpp_keyword(p, (uint32_t)(q - p), s->plain_c);
        t->kind = t->kw ? T_KEYWORD : T_NAME;
        p = q;
    } else if (is_digit(*p)) {
        t->kind = T_NUMBER;
        while (p < r->end && (is_name_char(*p) || *p == '.' || *p == '\'')) {
            p++;
        }
    } else if (*p == '"' || *p == '\'') {
        t->kind = T_STRING;
        p = skip_literal_or_comment(s, p);
    } else if (*p == ':' && p[1] == ':') {
        t->kind = T_SCOPE;
        p += 2;
    } else if (*p == '(' || *p == '[' || *p == '{') {
        char open = *p;
        char close = open == '(' ? ')' : (char)(open + 2);
        uint32_t depth = 0;
        t->kind = open == '(' ? T_PARENS : open == '[' ? T_SQUARES : T_BRACES;
        do {
            depth += *p == open;
            depth -= *p == close;
            p = skip_literal_or_comment(s, p);
        } while (depth && p < r->end);
    } else {
        p++;
    }
    p = p < r->end ? p : r->end;
    t->end = offset_of(s, p);
    r->p = p;
    return true;
}

/* The next token between brackets; nested brackets count as one. False at the end. */
static bool read_token(reader_t *r, token_t *t) {
    scanner_t *s = r->s;
    const char *from = r->p;
    const char *end = s->end;
    uint32_t unclosed_raw = s->unclosed_raw;
    s->end = r->end; /* an unclosed comment or string ends here, too */
    bool found = s->budget >= 0 && read_token_until(r, t);
    s->end = end;
    s->budget -= s->unclosed_raw > unclosed_raw ? r->end - from : r->p - from; /* it was looked for up to the end */
    s->unclosed_raw = unclosed_raw;
    return found;
}

static reader_t read_inside(scanner_t *s, const token_t *group) {
    reader_t r = {s, s->src + group->pos + 1, s->src + group->end - 1};
    r.end = r.end < r.p ? r.p : r.end;
    return r;
}

static bool is_caps(const char *text, uint32_t len) {
    for (uint32_t i = 0; i < len; i += STRIDE) {
        if (range_mask(load_block(text + i), 'a', 26) & below(len - i)) {
            return false;
        }
    }
    return true;
}
