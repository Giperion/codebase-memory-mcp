#include "names/name_text.h"

#include <stdlib.h>
#include <string.h>

size_t cbm_text_line(const char *text, size_t len, uint32_t line) {
    size_t at = 0;
    for (uint32_t i = 1; i < line; i++) {
        const char *end = at < len ? memchr(text + at, '\n', len - at) : NULL;
        if (!end) {
            return len;
        }
        at = (size_t)(end - text) + 1;
    }
    return at;
}

size_t cbm_text_line_length(const char *text, size_t len, size_t start) {
    const char *end = start < len ? memchr(text + start, '\n', len - start) : NULL;
    size_t stop = end ? (size_t)(end - text) : len;
    return stop > start && text[stop - 1] == '\r' ? stop - start - 1 : stop - start;
}

/* The length of the character in bytes; 1 for what is no UTF-8. */
static size_t character(const char *text, size_t len) {
    unsigned char c = (unsigned char)text[0];
    size_t size = c < 0xC2 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : c < 0xF5 ? 4 : 1;
    for (size_t i = 1; i < size; i++) {
        if (i >= len || (text[i] & 0xC0) != 0x80) {
            return 1;
        }
    }
    return size;
}

uint32_t cbm_text_units(const char *text, size_t len) {
    uint32_t units = 0;
    for (size_t i = 0; i < len;) {
        size_t size = character(text + i, len - i);
        units += size == 4 ? 2 : 1;
        i += size;
    }
    return units;
}

size_t cbm_text_bytes(const char *text, size_t len, uint32_t units) {
    size_t i = 0;
    for (uint32_t seen = 0; i < len && seen < units;) {
        size_t size = character(text + i, len - i);
        seen += size == 4 ? 2 : 1;
        i += size;
    }
    return i;
}

static bool stands_alone(const char *line, size_t len, size_t at, size_t end) {
    return (!at || !cbm_text_is_word(line[at]) || !cbm_text_is_word(line[at - 1])) &&
           (end >= len || !cbm_text_is_word(line[end - 1]) || !cbm_text_is_word(line[end]));
}

/* `at` behind "operator": the end of the sign if it is `sign`, else 0. */
static size_t behind_sign(const char *line, size_t len, size_t at, const char *sign) {
    while (at < len && (line[at] == ' ' || line[at] == '\t')) {
        at++;
    }
    size_t size = strlen(sign);
    return size <= len - at && memcmp(line + at, sign, size) == 0 ? at + size : 0;
}

size_t cbm_text_find(const char *line, size_t len, size_t from, const char *name) {
    static const char word[] = "operator";
    size_t size = strlen(name), head = sizeof(word) - 1;
    bool sign = strncmp(name, word, head) == 0 && name[head] && !cbm_text_is_word(name[head]);
    size_t first = sign ? head : size;
    for (size_t i = from; first && i + first <= len; i++) {
        const char *next = memchr(line + i, name[0], len - first + 1 - i);
        if (!next) {
            break;
        }
        i = (size_t)(next - line);
        if (memcmp(next, name, first) == 0 && stands_alone(line, len, i, i + first) &&
            (!sign || behind_sign(line, len, i + head, name + head + strspn(name + head, " ")))) {
            return i;
        }
    }
    return len;
}

/* ---- parameters ---- */

enum { MOST_PARAMETERS = 400, MOST_READ = 8192 };

/* Behind the comment, text or raw text that starts at i; i if there is none. */
static size_t skip_opaque(const char *t, size_t i, size_t end) {
    if (t[i] == '/' && i + 1 < end && (t[i + 1] == '/' || t[i + 1] == '*')) {
        bool line = t[i + 1] == '/';
        for (i += 2; i < end && !(line ? t[i] == '\n' : t[i] == '*' && i + 1 < end && t[i + 1] == '/'); i++) {}
        return i < end ? i + (line ? 1 : 2) : end;
    }
    if (t[i] == '"' || t[i] == '\'') {
        char quote = t[i++];
        while (i < end && t[i] != quote && t[i] != '\n') {
            i += t[i] == '\\' ? 2 : 1;
        }
        return i < end ? i + 1 : end;
    }
    return i;
}

char *cbm_text_parameters(const char *text, size_t len, size_t at) {
    size_t end = len - at < MOST_READ ? len : at + MOST_READ;
    while (at < end && cbm_text_is_word(text[at])) {
        at++;
    }
    if (at < end && text[at] != '(') { /* a sign: "operator ==(" and "operator()(" */
        while (at < end && text[at] != '(' && text[at] != '\n' && text[at] != ';' && text[at] != '{') {
            at++;
        }
    }
    if (at + 1 < end && text[at] == '(' && text[at + 1] == ')') {
        size_t next = at + 2;
        while (next < end && (text[next] == ' ' || text[next] == '\t')) {
            next++;
        }
        at = next < end && text[next] == '(' ? next : at;
    }
    if (at >= end || text[at] != '(') {
        return NULL;
    }
    char *out = malloc(MOST_PARAMETERS + 8);
    size_t used = 0;
    int depth = 0;
    bool blank = false;
    for (size_t i = at; out && i < end;) {
        size_t next = skip_opaque(text, i, end);
        bool comment = next > i && text[i] == '/';
        if (comment || strchr(" \t\r\n\\", text[i])) {
            blank = used > 1;
            i = comment ? next : i + 1;
            continue;
        }
        if (blank && text[i] != ')' && text[i] != ',') {
            out[used++] = ' ';
        }
        blank = false;
        size_t size = next > i ? next - i : 1;
        depth += text[i] == '(' ? 1 : text[i] == ')' ? -1 : 0;
        if (used + size > MOST_PARAMETERS) {
            memcpy(out + used, "...", 3);
            used += 3;
            break;
        }
        memcpy(out + used, text + i, size);
        used += size;
        i += size;
        if (!depth) {
            break;
        }
    }
    if (out) {
        out[used] = '\0';
    }
    return out;
}

const char *cbm_text_trimmed_line(const char *text, size_t len, size_t at, size_t *indent, size_t *length) {
    enum { LONGEST = 400 };
    size_t start = at < len ? at : len;
    while (start && text[start - 1] != '\n') {
        start--;
    }
    size_t size = cbm_text_line_length(text, len, start), skip = 0;
    while (skip < size && strchr(" \t\r\f\v", text[start + skip]) && text[start + skip]) {
        skip++;
    }
    while (size > skip && strchr(" \t\r\f\v", text[start + size - 1]) && text[start + size - 1]) {
        size--;
    }
    size_t cut = size - skip;
    const char *line = text + start + skip;
    if (cut > LONGEST) {
        cut = LONGEST;
        while (cut && (line[cut] & 0xC0) == 0x80) { /* not within a character */
            cut--;
        }
    }
    *indent = skip;
    *length = cut;
    return line;
}
