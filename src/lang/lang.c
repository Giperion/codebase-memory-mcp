/* The table of language modules and the symbol sink they write to. */
#include "lang/lang.h"

#include <stdlib.h>
#include <string.h>

extern const cbm_lang_module_t cbm_lang_cpp;

const cbm_lang_module_t *const cbm_lang_modules[] = {&cbm_lang_cpp, NULL};

static bool same_extension(const char *ext, const char *wanted) {
    for (; *ext && *wanted; ext++, wanted++) {
        char c = *ext;
        if (c >= 'A' && c <= 'Z') {
            c = (char)(c + ('a' - 'A'));
        }
        if (c != *wanted) {
            return false;
        }
    }
    return *ext == *wanted;
}

const cbm_lang_module_t *cbm_lang_for_path(const char *path) {
    const char *ext = NULL;
    for (const char *p = path; p && *p; p++) {
        if (*p == '.') {
            ext = p;
        } else if (*p == '/' || *p == '\\') {
            ext = NULL;
        }
    }
    if (!ext) {
        return NULL;
    }
    for (size_t m = 0; cbm_lang_modules[m]; m++) {
        for (const char *const *e = cbm_lang_modules[m]->extensions; *e; e++) {
            if (same_extension(ext, *e)) {
                return cbm_lang_modules[m];
            }
        }
    }
    return NULL;
}

const char *cbm_sym_kind_name(cbm_sym_kind_t kind) {
    static const char *const names[CBM_SYM_KIND_COUNT] = {
        "",       "namespace", "class",    "struct",   "union", "interface", "enum",  "enum_member", "function",
        "method", "field",     "property", "variable", "alias", "delegate",  "macro", "test"};
    return (unsigned)kind < CBM_SYM_KIND_COUNT ? names[kind] : "";
}

/* ---- sink ---- */

/* The arena is a chain of blocks; sink->text points behind the header of the newest one. */
typedef struct text_block {
    struct text_block *prev;
    size_t cap;
} text_block_t;

enum { FIRST_ITEMS = 1024, FIRST_TEXT = 16 * 1024 };

static text_block_t *text_head(const cbm_sym_sink_t *sink) {
    return sink->text ? (text_block_t *)(void *)sink->text - 1 : NULL;
}

static void free_blocks(text_block_t *block) {
    while (block) {
        text_block_t *prev = block->prev;
        free(block);
        block = prev;
    }
}

void cbm_sym_sink_init(cbm_sym_sink_t *sink) {
    memset(sink, 0, sizeof *sink);
}

void cbm_sym_sink_reset(cbm_sym_sink_t *sink) {
    text_block_t *head = text_head(sink);
    if (head) {
        free_blocks(head->prev);
        head->prev = NULL;
    }
    sink->count = 0;
    sink->text_used = 0;
    sink->failed = false;
}

void cbm_sym_sink_free(cbm_sym_sink_t *sink) {
    free(sink->items);
    free_blocks(text_head(sink));
    free(sink->scratch);
    cbm_sym_sink_init(sink);
}

static bool grow_items(cbm_sym_sink_t *sink) {
    uint32_t cap = sink->cap ? sink->cap * 2 : FIRST_ITEMS;
    cbm_symbol_t *items = sink->count < INT32_MAX / 2 ? realloc(sink->items, cap * sizeof *items) : NULL;
    if (!items) {
        sink->failed = true;
        return false;
    }
    sink->items = items;
    sink->cap = cap;
    return true;
}

int32_t cbm_sym_sink_add(cbm_sym_sink_t *sink) {
    if (sink->count == sink->cap && !grow_items(sink)) {
        return -1;
    }
    memset(&sink->items[sink->count], 0, sizeof *sink->items);
    sink->items[sink->count].parent = -1;
    return (int32_t)sink->count++;
}

const char *cbm_sym_sink_text(cbm_sym_sink_t *sink, const char *text, size_t len) {
    if (!sink->text || len > sink->text_cap - sink->text_used) {
        size_t cap = sink->text_cap ? sink->text_cap * 2 : FIRST_TEXT;
        cap = cap < len ? len : cap;
        text_block_t *block = malloc(sizeof *block + cap);
        if (!block) {
            sink->failed = true;
            return NULL;
        }
        block->prev = text_head(sink);
        block->cap = cap;
        sink->text = (char *)(block + 1);
        sink->text_cap = cap;
        sink->text_used = 0;
    }
    char *copy = sink->text + sink->text_used;
    memcpy(copy, text, len);
    sink->text_used += len;
    return copy;
}

/* ---- tokens ---- */

void cbm_token_sink_init(cbm_token_sink_t *sink) {
    memset(sink, 0, sizeof *sink);
}

void cbm_token_sink_reset(cbm_token_sink_t *sink) {
    sink->count = sink->line_count = sink->name_count = 0;
    sink->place_count = sink->link_count = 0;
    sink->truncated = sink->failed = false;
}

void cbm_token_sink_free(cbm_token_sink_t *sink) {
    free(sink->tokens);
    free(sink->positions);
    free(sink->lines);
    free(sink->names);
    free(sink->places);
    free(sink->links);
    free(sink->scratch);
    cbm_token_sink_init(sink);
}

/* ---- printing ---- */

typedef struct {
    char *out;
    size_t cap;
    size_t len;
} writer_t;

static void put(writer_t *w, const char *text, size_t len) {
    if (w->len < w->cap) {
        size_t room = w->cap - w->len;
        memcpy(w->out + w->len, text, len < room ? len : room);
    }
    w->len += len;
}

static void put_part(writer_t *w, const char *separator, const char *text, size_t len) {
    if (len) {
        if (w->len) {
            put(w, separator, strlen(separator));
        }
        put(w, text, len);
    }
}

size_t cbm_sym_scope(const cbm_sym_sink_t *sink, int32_t index, const char *separator, char *out, size_t cap) {
    enum { MAX_CHAIN = 64 };
    int32_t chain[MAX_CHAIN];
    int depth = 0;
    writer_t w = {out, cap ? cap - 1 : 0, 0};
    for (int32_t i = sink->items[index].parent; i >= 0 && depth < MAX_CHAIN; i = sink->items[i].parent) {
        chain[depth++] = i;
    }
    while (depth--) {
        const cbm_symbol_t *s = &sink->items[chain[depth]];
        put_part(&w, separator, s->qualifier, s->qualifier_len);
        put_part(&w, separator, s->name, s->name_len);
    }
    put_part(&w, separator, sink->items[index].qualifier, sink->items[index].qualifier_len);
    if (cap) {
        out[w.len < cap ? w.len : cap - 1] = 0;
    }
    return w.len;
}

static void print_text(FILE *out, const char *text, size_t len) {
    for (size_t i = 0; i < len; i++) {
        fputc((unsigned char)text[i] < ' ' ? ' ' : text[i], out);
    }
}

void cbm_sym_print_tsv(FILE *out, const char *path, const cbm_lang_module_t *lang, const cbm_sym_sink_t *sink) {
    char scope[4096];
    for (uint32_t i = 0; i < sink->count; i++) {
        const cbm_symbol_t *s = &sink->items[i];
        size_t len = cbm_sym_scope(sink, (int32_t)i, lang->scope_separator, scope, sizeof scope);
        fprintf(out, "%s\t%u\t%s\t", path, s->line, cbm_sym_kind_name((cbm_sym_kind_t)s->kind));
        print_text(out, scope, len < sizeof scope ? len : sizeof scope - 1);
        fputc('\t', out);
        print_text(out, s->name, s->name_len);
        fputc('\n', out);
    }
}
