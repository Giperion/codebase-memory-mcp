#include "discover/cs_text.h"

#include <string.h>

static bool is_name_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || (c & 0x80);
}

static const char *skip_blank(const char *s) {
    for (;;) {
        if (*s == '/' && s[1] == '/') {
            s += strcspn(s, "\n");
        } else if (*s == '/' && s[1] == '*') {
            const char *end = strstr(s + 2, "*/");
            s = end ? end + 2 : s + strlen(s);
        } else if (*s && (unsigned char)*s <= ' ') {
            s++;
        } else {
            return s;
        }
    }
}

static const char *string_end(const char *s, char quote, bool verbatim) {
    while (*s && *s != quote && (verbatim || *s != '\n')) {
        s += *s == '\\' && !verbatim && s[1] ? 2 : 1;
    }
    return s;
}

bool cbm_cs_next(cbm_cs_lexer_t *lexer) {
    const char *s = skip_blank(lexer->at);
    bool verbatim = false;
    lexer->filled_in = false;
    while ((*s == '@' || *s == '$') && (s[1] == '"' || s[1] == '@' || s[1] == '$')) {
        lexer->filled_in |= *s == '$';
        verbatim |= *s++ == '@';
    }
    lexer->text = s;
    if (!*s) {
        lexer->kind = CBM_CS_END;
        lexer->len = 0;
    } else if (*s == '"' || *s == '\'') {
        const char *end = string_end(s + 1, *s, verbatim);
        lexer->kind = *s == '"' ? CBM_CS_STRING : CBM_CS_LETTER;
        lexer->text = s + 1;
        lexer->len = (size_t)(end - s - 1);
        s = *end == *s ? end + 1 : end;
    } else if (is_name_char(*s)) {
        lexer->kind = CBM_CS_NAME;
        while (is_name_char(*s)) {
            s++;
        }
        lexer->len = (size_t)(s - lexer->text);
    } else {
        lexer->kind = CBM_CS_SIGN;
        lexer->len = 1;
        s++;
    }
    lexer->at = s;
    return lexer->kind != CBM_CS_END;
}

bool cbm_cs_is(const cbm_cs_lexer_t *lexer, const char *text) {
    return (lexer->kind == CBM_CS_NAME || lexer->kind == CBM_CS_SIGN) && strlen(text) == lexer->len &&
           memcmp(lexer->text, text, lexer->len) == 0;
}

static bool in_conditional_block(const cbm_cs_flow_t *flow) {
    return flow->branches || flow->depth > CBM_CS_BLOCKS || (flow->depth > 0 && flow->conditional[flow->depth - 1]);
}

bool cbm_cs_always(const cbm_cs_flow_t *flow) {
    return !flow->statement_conditional && !in_conditional_block(flow);
}

/* "#if UE_5_0_OR_LATER": no part of a statement. */
static void follow_directive(cbm_cs_flow_t *flow, cbm_cs_lexer_t *lexer) {
    const char *line_end = lexer->at + strcspn(lexer->at, "\n");
    if (cbm_cs_next(lexer) && lexer->at <= line_end) {
        flow->branches += cbm_cs_is(lexer, "if");
        flow->branches -= cbm_cs_is(lexer, "endif") && flow->branches > 0;
    }
    *lexer = (cbm_cs_lexer_t){.at = line_end, .kind = CBM_CS_SIGN, .text = "#", .len = 1};
}

void cbm_cs_follow(cbm_cs_flow_t *flow, cbm_cs_lexer_t *lexer) {
    static const char *const sometimes[] = {"if",     "else", "for", "foreach", "while",
                                            "switch", "case", "try", "catch",   NULL};
    if (cbm_cs_is(lexer, "#")) {
        follow_directive(flow, lexer);
        return;
    }
    if (flow->statement_starts) {
        flow->statement_starts = flow->statement_conditional = false;
        for (size_t i = 0; sometimes[i]; i++) {
            flow->statement_conditional |= cbm_cs_is(lexer, sometimes[i]);
        }
    }
    if (cbm_cs_is(lexer, "{")) {
        bool conditional = in_conditional_block(flow) || flow->statement_conditional;
        if (flow->depth < CBM_CS_BLOCKS) {
            flow->conditional[flow->depth] = conditional;
        }
        flow->depth++;
    } else if (cbm_cs_is(lexer, "}")) {
        flow->depth -= flow->depth > 0;
    } else if (!cbm_cs_is(lexer, ";")) {
        return;
    }
    flow->statement_starts = true;
}
