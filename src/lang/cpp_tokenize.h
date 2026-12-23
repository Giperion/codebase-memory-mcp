/* C and C++ source to tokens. Included once by each build of the core, behind cpp_core.h.
 *
 * Unlike the scanner this reads every token, bodies included, and needs no recovery: a wrong brace is just a token.
 * Comments are gone, literals are reduced to their kind. */
#include "lang/cpp_tokens.h"

enum { MADE_TEXT = 2048 }; /* bytes for names that do not stand in the source */
enum { NAME_SLOTS = 1 << 17, LEAST_NAME_SLOTS = 1 << 10, BYTES_PER_SLOT = 16 };

typedef struct {
    uint64_t hash;
    uint32_t stamp, name;
} name_slot_t;

/* Kept from file to file. */
typedef struct {
    uint32_t stamp; /* of this file: slots with another one are empty */
    uint32_t made_used; /* bytes of `made` */
    char made[MADE_TEXT];
    name_slot_t slots[NAME_SLOTS];
} name_table_t;

typedef struct {
    const char *src, *end;
    cbm_token_sink_t *out;
    name_table_t *table;
    uint32_t mask;
    uint32_t line_tokens;
    bool plain_c, in_directive;
} tokenizer_t;

typedef enum { C_PUNCT, C_BLANK, C_NEWLINE, C_NAME, C_DIGIT, C_QUOTE, C_HASH, C_SLASH, C_APOSTROPHE } char_class_t;
static const uint8_t char_classes[256] = {
    [0 ... 9] = C_BLANK, [11 ... 32] = C_BLANK, ['\n'] = C_NEWLINE, ['"'] = C_QUOTE, ['#'] = C_HASH,      ['$'] = C_NAME,
    ['\''] = C_APOSTROPHE,    ['/'] = C_SLASH,    ['0' ... '9'] = C_DIGIT, ['A' ... 'Z'] = C_NAME, ['_'] = C_NAME,
    ['a' ... 'z'] = C_NAME,   [128 ... 255] = C_NAME};

/* ---- output ---- */

/* Makes room for one more element. */
static RARE bool grow_array(tokenizer_t *t, void **items, uint32_t *cap, size_t size) {
    uint64_t wanted = *cap < 4096 ? 4096 : (uint64_t)*cap * 2;
    void *grown = wanted < UINT32_MAX ? realloc(*items, wanted * size) : NULL;
    if (!grown) {
        t->out->failed = true;
        return false;
    }
    *items = grown;
    *cap = (uint32_t)wanted;
    return true;
}

static RARE bool grow_tokens(tokenizer_t *t) {
    cbm_token_sink_t *out = t->out;
    uint32_t cap = out->cap, positions_cap = out->cap;
    if (!grow_array(t, (void **)&out->tokens, &cap, sizeof *out->tokens) ||
        !grow_array(t, (void **)&out->positions, &positions_cap, sizeof *out->positions)) {
        return false;
    }
    out->cap = cap;
    return true;
}

static inline void push(tokenizer_t *t, uint32_t token, const char *at) {
    cbm_token_sink_t *out = t->out;
    if (out->count == out->cap && !grow_tokens(t)) {
        return;
    }
    out->tokens[out->count] = (uint16_t)token;
    out->positions[out->count++] = (uint32_t)(at - t->src);
    t->line_tokens++;
}

static void clear_table(name_table_t *table) {
    if (++table->stamp == 0) {
        memset(table->slots, 0, sizeof table->slots);
        table->stamp = 1;
    }
}

/* Uses twice as many slots. */
static RARE void widen_table(tokenizer_t *t) {
    clear_table(t->table);
    t->mask = t->mask * 2 + 1;
    for (uint32_t i = 0; i < t->out->name_count; i++) {
        uint64_t hash = t->out->names[i].hash;
        uint32_t at = (uint32_t)(hash >> 40) & t->mask;
        while (t->table->slots[at].stamp == t->table->stamp) {
            at = (at + 1) & t->mask;
        }
        t->table->slots[at] = (name_slot_t){hash, t->table->stamp, i};
    }
}

static uint32_t add_name(tokenizer_t *t, const char *text, uint32_t len, uint64_t hash) {
    cbm_token_sink_t *out = t->out;
    if (out->name_count > t->mask / 2 && t->mask + 1 < NAME_SLOTS) {
        widen_table(t);
    }
    uint32_t at = (uint32_t)(hash >> 40) & t->mask;
    for (; t->table->slots[at].stamp == t->table->stamp; at = (at + 1) & t->mask) {
        if (t->table->slots[at].hash == hash) {
            return CBM_FIRST_NAME + t->table->slots[at].name;
        }
    }
    if (out->name_count == CBM_MAX_FILE_NAMES) {
        out->truncated = true;
        return TK_NUMBER;
    }
    if (out->name_count == out->name_cap &&
        !grow_array(t, (void **)&out->names, &out->name_cap, sizeof *out->names)) {
        return TK_NUMBER;
    }
    t->table->slots[at] = (name_slot_t){hash, t->table->stamp, out->name_count};
    out->names[out->name_count] = (cbm_token_name_t){text, hash, len};
    return CBM_FIRST_NAME + out->name_count++;
}

static inline uint32_t word_token(tokenizer_t *t, const char *text, uint32_t len) {
    uint64_t hash = cbm_name_hash(text, len, true);
    for (uint32_t i = cpp_token_slot(hash); cpp_token_slots[i].hash; i = (i + 1) % CPP_TOKEN_SLOTS) {
        if (cpp_token_slots[i].hash == hash && !(t->plain_c && cpp_token_slots[i].cpp_only)) {
            return cpp_token_slots[i].token;
        }
    }
    return add_name(t, text, len, hash);
}

static void push_line(tokenizer_t *t, uint8_t tokens) {
    cbm_token_sink_t *out = t->out;
    if (out->line_count < out->line_cap || grow_array(t, (void **)&out->lines, &out->line_cap, sizeof *out->lines)) {
        out->lines[out->line_count++] = tokens;
    }
}

static void end_line(tokenizer_t *t) {
    for (; t->line_tokens >= 255; t->line_tokens -= 255) {
        push_line(t, 255);
    }
    push_line(t, (uint8_t)t->line_tokens);
    t->line_tokens = 0;
}

static void pass_lines(tokenizer_t *t, const char *from, const char *to) {
    for (from = find_char(from, to, '\n'); from < to; from = find_char(from + 1, to, '\n')) {
        end_line(t);
    }
}

/* ---- skipping ---- */

/* The first of three characters in [p, end), or end. */
static const char *find_any(const char *p, const char *end, char a, char b, char c) {
    for (; p < end; p += STRIDE) {
        block_t v = load_block(p);
        uint32_t m = to_mask(either(equal_block(v, a), either(equal_block(v, b), equal_block(v, c))));
        if (m) {
            p += first_bit(m);
            return p < end ? p : end;
        }
    }
    return end;
}

static bool is_continued(const tokenizer_t *t, const char *newline) {
    const char *p = newline - 1;
    p -= p > t->src && *p == '\r';
    return p >= t->src && *p == '\\';
}

/* The end of the logical line. */
static const char *line_stop(const tokenizer_t *t, const char *p) {
    for (;; p++) {
        p = find_char(p, t->end, '\n');
        if (p >= t->end || !is_continued(t, p)) {
            return p;
        }
    }
}

/* `p` is behind the opening quote. */
static const char *string_stop(const tokenizer_t *t, const char *p) {
    while ((p = find_any(p, t->end, '"', '\\', '\n')) < t->end && *p == '\\') {
        p += p[1] == '\r' ? 3 : 2;
    }
    return p >= t->end ? t->end : p + (*p == '"');
}

static const char *raw_string_stop(const tokenizer_t *t, const char *p) {
    enum { LONGEST_MARK = 16 };
    const char *open = p;
    while (open < t->end && *open != '(' && open - p <= LONGEST_MARK) {
        open++;
    }
    size_t mark = (size_t)(open - p);
    for (const char *q = find_char(open, t->end, ')'); q < t->end; q = find_char(q + 1, t->end, ')')) {
        if ((size_t)(t->end - q) > mark + 1 && memcmp(q + 1, p, mark) == 0 && q[mark + 1] == '"') {
            return q + mark + 2;
        }
    }
    return t->end;
}

static const char *comment_stop(const tokenizer_t *t, const char *p) { /* a block comment */
    for (p = find_char(p + 2, t->end, '*'); p < t->end; p = find_char(p + 1, t->end, '*')) {
        if (p[1] == '/') {
            return p + 2 < t->end ? p + 2 : t->end;
        }
    }
    return t->end;
}

/* ---- directives ---- */

static const char *skip_blanks(const char *p) {
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    return p;
}

/* From behind "#if 0" to the '#' that ends the branch. */
static const char *skip_dead(tokenizer_t *t, const char *start) {
    int depth = 0;
    for (const char *p = start; p < t->end;) {
        const char *hash = skip_blanks(p);
        if (*hash == '#') {
            const char *word = skip_blanks(hash + 1);
            if (word[0] == 'i' && word[1] == 'f') {
                depth++;
            } else if (word[0] == 'e' && (word[1] == 'l' || word[1] == 'n')) {
                if (!depth) {
                    pass_lines(t, start, hash);
                    return hash;
                }
                depth -= word[1] == 'n';
            }
        }
        p = find_char(p, t->end, '\n');
        p += p < t->end;
    }
    pass_lines(t, start, t->end);
    return t->end;
}

static const char *take_define(tokenizer_t *t, const char *name) {
    const char *end = name_end(name, t->end);
    if (end == name || *end != '(') {
        return name;
    }
    uint32_t len = (uint32_t)(end - name);
    push(t, word_token(t, name, len), name);
    push(t, TK_MACRO_PARAMETERS, end);
    return end;
}

/* Behind "#if" or "#elif". */
static const char *take_condition(tokenizer_t *t, const char *p, bool first) {
    const char *zero = skip_blanks(p);
    const char *stop = line_stop(t, p);
    if (first && *zero == '0' && !is_name_char(zero[1])) {
        const char *rest = zero + 1;
        while (rest < stop && is_blank(*rest)) {
            rest++;
        }
        if (rest >= stop || *rest == '/') {
            push(t, TK_LINE_END, stop);
            pass_lines(t, p, stop);
            if (stop < t->end) {
                end_line(t);
                stop++;
            }
            return skip_dead(t, stop);
        }
    }
    t->in_directive = true;
    return p;
}

/* "COMPILED_PLATFORM_HEADER(PlatformFile.h)" as the file that it means: one more "#include". `open` is its '('. */
static void include_made(tokenizer_t *t, const char *format, const char *open, const char *stop) {
    name_table_t *table = t->table;
    char *out = table->made + table->made_used;
    size_t room = MADE_TEXT - table->made_used;
    size_t len = 0;
    for (; *format; format++) {
        const char *from = format;
        const char *to = format + 1;
        if (*format == '$') { /* argument "$1" */
            from = skip_blanks(open + 1);
            for (int skip = *++format - '0'; skip > 0 && from < stop; skip--) {
                from = find_any(from, stop, ',', ')', ')');
                from = *from == ',' ? skip_blanks(from + 1) : stop;
            }
            to = find_any(from, stop, ',', ')', ' ');
        }
        if (from >= to || (size_t)(to - from) > room - len) {
            return;
        }
        memcpy(out + len, from, (size_t)(to - from));
        len += (size_t)(to - from);
    }
    table->made_used += (uint32_t)len;
    push(t, TK_INCLUDE, open);
    push(t, add_name(t, out, (uint32_t)len, cbm_name_hash(out, len, true)), open);
    push(t, TK_LINE_END, open);
}

static void take_include(tokenizer_t *t, const char *hash, const char *p, const char *stop) {
    enum { LONGEST_PATH = 4096 };
    if (is_name_char(*p) && !is_digit(*p)) {
        const char *end = name_end(p, stop);
        push(t, TK_INCLUDE_BY, hash);
        push(t, word_token(t, p, (uint32_t)(end - p)), p);
        if (*skip_blanks(end) == '(') {
            push(t, '(', end);
            push(t, ')', end);
        }
        push(t, TK_LINE_END, end);
        const char *format = cpp_include_format(p, (uint32_t)(end - p));
        if (format && *end == '(') {
            include_made(t, format, end, stop);
        }
        return;
    }
    if ((*p != '"' && *p != '<') || p >= stop) {
        return;
    }
    const char *close = find_any(p + 1, stop, *p == '"' ? '"' : '>', '\n', '\n');
    uint32_t len = (uint32_t)(close - p - 1);
    if (!len || len > LONGEST_PATH) {
        return; /* the index has no name without characters */
    }
    push(t, TK_INCLUDE, hash);
    push(t, add_name(t, p + 1, len, cbm_name_hash(p + 1, len, true)), p + 1);
    push(t, TK_LINE_END, close);
}

/* `hash` is the '#'. Returns where to go on. */
static const char *take_line(tokenizer_t *t, const char *hash) {
    const char *word = skip_blanks(hash + 1);
    const char *p = word;
    while (is_lower(*p)) {
        p++;
    }
    if (is_word(word, p, "define")) {
        push(t, TK_DEFINE, hash);
        t->in_directive = true;
        return take_define(t, skip_blanks(p));
    }
    bool is_if = is_word(word, p, "if");
    if (is_if || is_word(word, p, "elif")) {
        push(t, is_if ? TK_IF : TK_ELIF, hash);
        return take_condition(t, p, is_if);
    }
    bool ifdef = is_word(word, p, "ifdef");
    if (ifdef || is_word(word, p, "ifndef")) {
        push(t, ifdef ? TK_IFDEF : TK_IFNDEF, hash);
        t->in_directive = true;
        return p;
    }
    if (is_word(word, p, "else")) {
        push(t, TK_ELSE_IF, hash);
    } else if (is_word(word, p, "endif")) {
        push(t, TK_ENDIF, hash);
    }
    const char *stop = line_stop(t, p);
    if (is_word(word, p, "include")) {
        take_include(t, hash, skip_blanks(p), stop);
    }
    const char *comment = find_char(p, stop, '/'); /* it may go on behind the line */
    while (comment < stop && comment[1] != '*') {
        comment = find_char(comment + 1, stop, '/');
    }
    pass_lines(t, p, comment);
    return comment;
}

/* ---- the rest ---- */

static const char *take_number(tokenizer_t *t, const char *from) {
    const char *p = from;
    bool hex = from[1] == 'x' || from[1] == 'X';
    bool real = false;
    while (p < t->end && (is_name_char(*p) || *p == '.' || (*p == '\'' && is_name_char(p[1])))) {
        char low = (char)(*p | 0x20);
        real |= *p == '.' || (low == 'f' && !hex);
        p += (low == 'e' || low == 'p') && (p[1] == '+' || p[1] == '-') && from[1] != 'x' ? 2 : 1;
    }
    push(t, real                            ? TK_FLOAT
            : p - from > 1 || *from > '1' ? TK_NUMBER
            : *from == '0'                ? TK_ZERO
                                          : TK_ONE,
         from);
    return p;
}

static const char *take_word(tokenizer_t *t, const char *p) {
    const char *end = name_end(p, t->end);
    size_t len = (size_t)(end - p);
    if ((*end == '"' || *end == '\'') && len <= 3) {
        char last = end[-1];
        if (last == 'R' && *end == '"') {
            const char *stop = raw_string_stop(t, end + 1);
            push(t, TK_STRING, p);
            pass_lines(t, end, stop);
            return stop;
        }
        if (last == 'L' || last == 'u' || last == 'U' || last == '8') {
            return end; /* the literal comes next */
        }
    }
    push(t, word_token(t, p, (uint32_t)len), p);
    return end;
}

static const char *take_char(tokenizer_t *t, const char *p) {
    const char *q = p + 1;
    while (q < t->end && *q != '\'' && *q != '\n') {
        q += *q == '\\' ? 2 : 1;
    }
    if (q >= t->end || *q != '\'') {
        return p + 1;
    }
    push(t, TK_CHAR, p);
    return q + 1;
}

static const char *take_string(tokenizer_t *t, const char *p) {
    const char *stop = string_stop(t, p + 1);
    push(t, TK_STRING, p);
    pass_lines(t, p, stop); /* continued with a backslash */
    return stop;
}

static const char *take_slash(tokenizer_t *t, const char *p) {
    if (p[1] == '/' || p[1] == '*') {
        const char *stop = p[1] == '/' ? line_stop(t, p) : comment_stop(t, p);
        pass_lines(t, p, stop);
        return stop;
    }
    bool assigns = p[1] == '=';
    push(t, assigns ? TK_ASSIGN_OP : '/', p);
    return p + 1 + assigns;
}

typedef struct {
    uint16_t token;
    uint8_t len;
} operator_t;

static inline operator_t operator_at(const char *p) {
    char c = p[0], d = p[1];
    operator_t assign = {TK_ASSIGN_OP, 2}, compare = {TK_COMPARE, 2}, single = {(unsigned char)c, 1};
    switch (c) {
    case ':':
        return d == ':' ? (operator_t){TK_SCOPE, 2} : single;
    case '-':
        return d == '>' ? (operator_t){TK_ARROW, 2} : d == '-' ? (operator_t){TK_INCDEC, 2} : d == '=' ? assign : single;
    case '+':
        return d == '+' ? (operator_t){TK_INCDEC, 2} : d == '=' ? assign : single;
    case '&':
        return d == '&' ? (operator_t){TK_AND, 2} : d == '=' ? assign : single;
    case '|':
        return d == '|' ? (operator_t){TK_OR, 2} : d == '=' ? assign : single;
    case '<':
        if (d == '<') {
            return p[2] == '=' ? (operator_t){TK_ASSIGN_OP, 3} : (operator_t){TK_SHIFT_LEFT, 2};
        }
        return d == '=' ? (operator_t){TK_COMPARE, p[2] == '>' ? 3 : 2} : single;
    case '>': /* ">>" stays two: it may close two lists of template arguments */
    case '=':
    case '!':
        return d == '=' ? compare : single;
    case '*':
    case '%':
    case '^':
        return d == '=' ? assign : single;
    case '.':
        return d == '.' && p[2] == '.' ? (operator_t){TK_ELLIPSIS, 3} : single;
    default:
        return single;
    }
}

/* Anything but blanks, line ends and directives. */
static const char *take_token(tokenizer_t *t, const char *p, char_class_t kind) {
    switch (kind) {
    case C_NAME:
        return take_word(t, p);
    case C_DIGIT:
        return take_number(t, p);
    case C_QUOTE:
        return take_string(t, p);
    case C_APOSTROPHE:
        return take_char(t, p);
    case C_SLASH:
        return take_slash(t, p);
    case C_HASH:
        if (t->in_directive) {
            push(t, p[1] == '#' ? TK_PASTE : '#', p);
            p += p[1] == '#';
        }
        return p + 1;
    default:
        break;
    }
    if (*p == '.' && is_digit(p[1])) {
        return take_number(t, p);
    }
    if (*p == '\\') { /* a continued line */
        return p + 1;
    }
    operator_t op = operator_at(p);
    push(t, op.token, p);
    return p + op.len;
}

static void take_tokens(tokenizer_t *t) {
    bool line_start = true;
    for (const char *p = t->src; p < t->end;) {
        char_class_t kind = (char_class_t)char_classes[(unsigned char)*p];
        if (kind == C_BLANK) {
            p++;
        } else if (kind == C_NEWLINE) {
            if (t->in_directive && !is_continued(t, p)) {
                push(t, TK_LINE_END, p);
                t->in_directive = false;
            }
            end_line(t);
            line_start = !t->in_directive;
            p++;
        } else if (kind == C_HASH && line_start && !t->in_directive) {
            p = take_line(t, p);
        } else {
            bool comment = kind == C_SLASH && (p[1] == '/' || p[1] == '*');
            p = take_token(t, p, kind);
            line_start &= comment || *p == '\\';
        }
    }
    if (t->in_directive) {
        push(t, TK_LINE_END, t->end);
    }
    end_line(t);
}

static name_table_t *get_table(cbm_token_sink_t *out) {
    name_table_t *table = out->scratch;
    if (!table) {
        table = out->scratch = calloc(1, sizeof *table);
        out->failed |= !table;
    }
    if (table) {
        table->made_used = 0;
        clear_table(table);
    }
    return table;
}

void CPP_TOKENIZE(const char *source, size_t len, bool plain_c, cbm_token_sink_t *out) {
    tokenizer_t t = {.src = source, .end = source + len, .out = out, .table = get_table(out), .plain_c = plain_c};
    if (!t.table) {
        return;
    }
    t.mask = LEAST_NAME_SLOTS; /* most files are small: then the table stays in the cache */
    while (t.mask < NAME_SLOTS && t.mask < len / BYTES_PER_SLOT) {
        t.mask *= 2;
    }
    t.mask--;
    take_tokens(&t);
}
