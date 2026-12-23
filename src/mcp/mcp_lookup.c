/* Exact names and places, looked up in the index of C and C++. */
#include "foundation/compat.h"
#include "mcp/mcp_code.h"
#include "names/name_internal.h"

#include <ctype.h>
#include <stdio.h>

typedef struct {
    cbm_symbol_list_t *out;
    const cbm_name_index_t *ix;
    char **texts; /* the memory of the list: scopes and names, NULL-terminated */
    int limit;
    bool failed;
} lookup_t;

/* ---- the question ---- */

/* The line number behind the last ':' of a place, else 0. */
static uint32_t line_of_place(const char *text, size_t *path_len) {
    const char *colon = strrchr(text, ':');
    if (!colon || colon == text || colon[-1] == ':' || !isdigit((unsigned char)colon[1])) {
        return 0;
    }
    char *end;
    unsigned long line = strtoul(colon + 1, &end, 10);
    size_t len = (size_t)(colon - text);
    if (*end || !line || line > INT32_MAX) {
        return 0;
    }
    if (isdigit((unsigned char)colon[-1])) { /* file:line:column */
        const char *first = colon;
        while (first > text && isdigit((unsigned char)first[-1])) {
            first--;
        }
        if (first > text + 1 && first[-1] == ':' && first[-2] != ':') {
            line = strtoul(first, NULL, 10);
            len = (size_t)(first - 1 - text);
        }
    }
    if (!memchr(text, '.', len)) {
        return 0;
    }
    *path_len = len;
    return (uint32_t)line;
}

bool cbm_symbol_is_place(const char *text) {
    size_t len;
    return line_of_place(text, &len) != 0;
}

char *cbm_symbol_clean_name(const char *text) {
    char *out = malloc(strlen(text) + 1), *to = out;
    bool is_operator = strstr(text, "operator") != NULL;
    int angles = 0;
    for (const char *p = text; out && *p; p++) {
        if (!is_operator && (*p == '<' || *p == '>')) {
            angles += *p == '<' ? 1 : -1;
        } else if (!is_operator && !angles && *p == '(') {
            break;
        } else if (!angles && (is_operator || !isspace((unsigned char)*p))) {
            *to++ = *p;
        }
    }
    while (out && to > out && isspace((unsigned char)to[-1])) {
        to--;
    }
    if (out) {
        *to = '\0';
    }
    return out;
}

/* ---- the answer ---- */

static char *keep(lookup_t *l, char *text) {
    int at = 2 * l->out->count;
    at += l->texts[at] != NULL;
    l->texts[at] = text;
    l->failed |= !text;
    return text;
}

/* "A::B", with a name "A::B::name". */
char *cbm_symbol_scope_text(const cbm_name_index_t *ix, uint32_t scope, uint32_t name) {
    size_t len = 0;
    int depth = 0;
    uint32_t part, last_len = 0;
    const char *last = name == NI_NO_ID ? "" : ni_name(ix, name, &last_len);
    for (uint32_t s = scope; s && s < ix->head->scopes && depth <= NI_MAX_DEPTH; s = ix->scopes[s].parent, depth++) {
        (void)ni_name(ix, ix->scopes[s].name, &part);
        len += part + 2;
    }
    char *text = malloc(len + last_len + 1), *at = text ? text + len : NULL;
    if (!text) {
        return NULL;
    }
    memcpy(at, last, last_len);
    text[len + last_len] = '\0';
    for (uint32_t s = scope; depth-- > 0; s = ix->scopes[s].parent) {
        const char *own = ni_name(ix, ix->scopes[s].name, &part);
        at -= part + 2;
        memcpy(at, own, part);
        memcpy(at + part, "::", 2);
    }
    if (name == NI_NO_ID && len) {
        text[len - 2] = '\0';
    }
    return text;
}

static void add(lookup_t *l, uint32_t name, uint32_t scope, uint32_t file, uint32_t line, uint32_t end_line,
                uint16_t flags, uint8_t kind) {
    if (l->out->total++ >= l->limit || l->failed) {
        return;
    }
    uint32_t len;
    const char *text = ni_name(l->ix, name, &len);
    char *copy = malloc(len + 1);
    if (copy) {
        memcpy(copy, text, len);
        copy[len] = '\0';
    }
    cbm_ref_symbol_t *s = &l->out->items[l->out->count];
    *s = (cbm_ref_symbol_t){
        .path = ni_file_path(l->ix, file), .line = line, .end_line = end_line, .flags = flags, .kind = kind};
    s->name = keep(l, copy);
    s->scope = keep(l, cbm_symbol_scope_text(l->ix, scope, NI_NO_ID));
    l->out->count += !l->failed;
}

/* ---- by name ---- */

/* True if the scope is `text`, or ends with "::" and it. `len` 0: only the file level, or any without `file_level`. */
static bool scope_fits(const cbm_name_index_t *ix, uint32_t scope, const char *text, size_t len, bool file_level) {
    if (!len) {
        return !file_level || scope == 0;
    }
    while (len) {
        if (!scope || scope >= ix->head->scopes) {
            return false;
        }
        uint32_t part;
        const char *name = ni_name(ix, ix->scopes[scope].name, &part);
        if (part > len || memcmp(text + len - part, name, part) != 0) {
            return false;
        }
        len -= part;
        if (len) {
            if (len < 2 || memcmp(text + len - 2, "::", 2) != 0) {
                return false;
            }
            len -= 2;
        }
        scope = ix->scopes[scope].parent;
    }
    return !file_level || scope == 0;
}

static void look_for_name(lookup_t *l, const char *text, uint32_t kinds) {
    const cbm_name_index_t *ix = l->ix;
    bool file_level = strncmp(text, "::", 2) == 0;
    text += file_level ? 2 : 0;
    const char *name = strstr(text, "operator");
    if (!name || (name > text && name[-1] != ':')) {
        name = text;
        for (const char *p = text; (p = strstr(p, "::")) != NULL; p += 2) {
            name = p + 2;
        }
    }
    size_t scope_len = name > text + 2 ? (size_t)(name - text) - 2 : 0;
    uint32_t id = *name ? ni_find_name(ix, name, strlen(name)) : NI_NO_ID;
    if (id >= ix->head->names) {
        return;
    }
    for (int forward = 0; forward < 2 && !l->out->total; forward++) {
        uint32_t end, first = ni_group(ix, id, false, &end);
        if (forward) {
            first = end;
            (void)ni_group(ix, id, true, &end);
        }
        for (uint32_t s = first; s < end; s++) {
            uint32_t kind = ni_meta_kind(ix->sym_meta[s]);
            uint16_t flags = (uint16_t)(ix->sym_meta[s] & 0xFFFF);
            if ((!kinds || kinds >> kind & 1) && !(flags & CBM_SYMF_MIRROR) &&
                scope_fits(ix, ix->sym_scope[s], text, scope_len, file_level)) {
                add(l, id, ix->sym_scope[s], ix->sym_file[s], ix->sym_line[s], ix->sym_end[s], flags, (uint8_t)kind);
            }
        }
    }
}

/* ---- by place ---- */

/* The file with this path below the root, else the only one whose path ends like this. */
static int32_t find_file(const cbm_name_index_t *ix, const char *text, size_t len) {
    char path[4096];
    if (len >= sizeof(path)) {
        return NI_NONE;
    }
    memcpy(path, text, len);
    path[len] = '\0';
    for (char *c = path; *c; c++) {
        *c = *c == '\\' ? '/' : *c;
    }
    size_t root = strlen(ix->root);
    const char *relative = path;
    if (_strnicmp(path, ix->root, root) == 0 && path[root] == '/') {
        relative += root + 1;
    }
    relative += strncmp(relative, "./", 2) == 0 ? 2 : 0;
    int32_t found = ni_find_file(ix, relative);
    size_t tail = strlen(relative);
    for (uint32_t f = 0; found == NI_NONE && f < ix->head->files; f++) {
        const char *there = ni_file_path(ix, f);
        size_t size = strlen(there);
        if (size > tail && there[size - tail - 1] == '/' && _stricmp(there + size - tail, relative) == 0) {
            for (uint32_t g = f + 1; g < ix->head->files; g++) {
                there = ni_file_path(ix, g);
                size = strlen(there);
                if (size > tail && there[size - tail - 1] == '/' && _stricmp(there + size - tail, relative) == 0) {
                    return NI_NONE; /* several */
                }
            }
            found = (int32_t)f;
        }
    }
    return found;
}

static void look_at_place(lookup_t *l, const char *text, size_t path_len, uint32_t line, uint32_t kinds) {
    const cbm_name_index_t *ix = l->ix;
    int32_t file = find_file(ix, text, path_len);
    if (file == NI_NONE) {
        return;
    }
    const ni_file_t *f = &ix->files[file];
    if (f->first > ix->head->symbols || f->count > ix->head->symbols - f->first) {
        return;
    }
    const ni_decl_t *around = NULL;
    for (uint32_t i = 0; i < f->count; i++) {
        const ni_decl_t *d = &ix->decls[f->first + i];
        if (kinds && !(kinds >> d->kind & 1)) {
            continue;
        }
        if (d->line == line) {
            add(l, d->name, d->shown, (uint32_t)file, d->line, d->end_line, d->flags, d->kind);
        } else if (d->line < line && line <= d->end_line && d->body_token != NI_NO_ID &&
                   (!around || d->end_line - d->line <= around->end_line - around->line)) {
            around = d;
        }
    }
    if (!l->out->total && around) {
        add(l, around->name, around->shown, (uint32_t)file, around->line, around->end_line, around->flags,
            around->kind);
    }
}

/* ---- public ---- */

bool cbm_symbol_lookup(const cbm_name_index_t *ix, const char *text, uint32_t kinds, int limit,
                       cbm_symbol_list_t *out) {
    *out = (cbm_symbol_list_t){0};
    limit = limit < 1 ? 1 : limit;
    lookup_t l = {.out = out, .ix = ix, .limit = limit};
    out->items = calloc((size_t)limit, sizeof(*out->items));
    out->memory = l.texts = calloc(2 * (size_t)limit + 1, sizeof(*l.texts));
    char *name = cbm_symbol_clean_name(text);
    l.failed = !out->items || !l.texts || !name;
    size_t path_len = 0;
    uint32_t line = line_of_place(text, &path_len);
    if (!l.failed && line) {
        look_at_place(&l, text, path_len, line, kinds);
    } else if (!l.failed) {
        look_for_name(&l, name, kinds);
    }
    free(name);
    if (l.failed) {
        cbm_symbol_list_free(out);
    }
    return !l.failed;
}

void cbm_symbol_list_free(cbm_symbol_list_t *list) {
    for (char **text = list->memory; text && *text; text++) {
        free(*text);
    }
    free(list->memory);
    free(list->items);
    *list = (cbm_symbol_list_t){0};
}

char *cbm_symbol_full_name(const cbm_ref_symbol_t *s) {
    size_t len = strlen(s->scope) + strlen(s->name) + 3;
    char *text = malloc(len);
    if (text) {
        snprintf(text, len, "%s%s%s", s->scope, *s->scope ? "::" : "", s->name);
    }
    return text;
}
