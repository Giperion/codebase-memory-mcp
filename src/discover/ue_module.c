#include "discover/ue_module.h"

#include "discover/cs_text.h"

#include <string.h>

enum { LONGEST_PATH = 1024 };

typedef struct {
    CBMArena *arena;
    cbm_cs_lexer_t lexer;
    cbm_cs_flow_t flow;
    cbm_ue_module_t pch, forced;
    bool sources_include, maybe_none; /* PCHUsage */
} reader_t;

/* One value of an assignment while it is read. */
typedef struct {
    char path[LONGEST_PATH];
    size_t len;
    bool any, unknown;
} value_t;

static void add_header(reader_t *r, cbm_ue_module_t *to, const value_t *value, bool likely) {
    const char *path = value->any && !value->unknown && value->len && to->count < CBM_FORCED_HEADERS
                           ? cbm_arena_strndup(r->arena, value->path, value->len)
                           : NULL;
    if (path) {
        to->headers[to->count++] = (cbm_forced_header_t){path, likely};
    }
}

static void add_text(value_t *value, const cbm_cs_lexer_t *lexer) {
    value->any = true;
    value->unknown |= (lexer->filled_in && memchr(lexer->text, '{', lexer->len)) ||
                      value->len + lexer->len + 1 >= sizeof(value->path);
    for (size_t i = 0; !value->unknown && i < lexer->len; i++) {
        value->path[value->len++] = lexer->text[i] == '\\' ? '/' : lexer->text[i];
    }
}

/* Behind '=' or '(': "A.h", Path.Combine(ModuleDirectory, "Private", "A.h"), bX ? "A.h" : "B.h". Up to the ';' that
 * ends the statement. `list`: every string is a value of its own. */
static void read_values(reader_t *r, cbm_ue_module_t *to, bool likely, bool list) {
    static const char *const neutral[] = {"Path", "Combine", "System", "IO", "ModuleDirectory", "new", "string", NULL};
    value_t value = {0};
    while (cbm_cs_next(&r->lexer) && !cbm_cs_is(&r->lexer, ";")) {
        const cbm_cs_lexer_t *t = &r->lexer;
        if (t->kind == CBM_CS_STRING) {
            add_text(&value, t);
        } else if (cbm_cs_is(t, "?")) {
            likely = true;
            value = (value_t){0}; /* that was the condition */
        } else if (cbm_cs_is(t, ":") || (list && cbm_cs_is(t, ","))) {
            add_header(r, to, &value, likely);
            value = (value_t){0};
        } else if (cbm_cs_is(t, ",") && value.any && value.len + 1 < sizeof(value.path)) {
            value.path[value.len++] = '/'; /* of Path.Combine() */
        } else if (t->kind == CBM_CS_NAME) {
            bool known = false;
            for (size_t i = 0; neutral[i]; i++) {
                known |= cbm_cs_is(t, neutral[i]);
            }
            value.unknown |= !known;
        }
    }
    add_header(r, to, &value, likely);
}

/* The last value that is certain counts; what is set under a condition may be there instead. */
static void read_pch(reader_t *r, bool always) {
    if (always) {
        r->pch.count = 0;
    }
    size_t before = r->pch.count;
    read_values(r, &r->pch, !always, false);
    for (size_t i = 0; i < before; i++) {
        r->pch.headers[i].likely = true;
    }
}

static void read_usage(reader_t *r, bool always) {
    bool none = false;
    while (cbm_cs_next(&r->lexer) && !cbm_cs_is(&r->lexer, ";")) {
        always &= !cbm_cs_is(&r->lexer, "?");
        none |= cbm_cs_is(&r->lexer, "NoPCHs") || cbm_cs_is(&r->lexer, "UseSharedPCHs");
    }
    if (always) {
        r->sources_include = none;
        r->maybe_none = false;
    } else {
        r->maybe_none |= none || r->sources_include;
        r->sources_include = false;
    }
}

/* Is the last token `name`, and does a value follow? Then the lexer stands behind the '='. */
static bool is_set(reader_t *r, const char *name) {
    cbm_cs_lexer_t next = r->lexer;
    if (!cbm_cs_is(&r->lexer, name) || !cbm_cs_next(&next) || !cbm_cs_is(&next, "=") || *next.at == '=') {
        return false;
    }
    r->lexer = next;
    return true;
}

/* ForceIncludeFiles.Add("A.h"), ForceIncludeFiles.AddRange(new string[] { "A.h", "B.h" }) */
static bool adds_files(reader_t *r) {
    cbm_cs_lexer_t next = r->lexer;
    if (!cbm_cs_is(&r->lexer, "ForceIncludeFiles") || !cbm_cs_next(&next) || !cbm_cs_is(&next, ".") ||
        !cbm_cs_next(&next) || !(cbm_cs_is(&next, "Add") || cbm_cs_is(&next, "AddRange"))) {
        return false;
    }
    bool list = cbm_cs_is(&next, "AddRange");
    r->lexer = next;
    read_values(r, &r->forced, !cbm_cs_always(&r->flow), list);
    return true;
}

void cbm_ue_module_read(CBMArena *arena, const char *text, cbm_ue_module_t *out) {
    reader_t r = {.arena = arena, .lexer = {.at = text}, .flow = {.statement_starts = true}};
    while (cbm_cs_next(&r.lexer)) {
        cbm_cs_follow(&r.flow, &r.lexer);
        bool always = cbm_cs_always(&r.flow), read = true;
        if (is_set(&r, "PrivatePCHHeaderFile")) {
            read_pch(&r, always);
        } else if (is_set(&r, "PCHUsage")) {
            read_usage(&r, always);
        } else {
            read = adds_files(&r);
        }
        r.flow.statement_starts |= read;
    }
    *out = r.forced;
    for (size_t i = 0; !r.sources_include && i < r.pch.count && out->count < CBM_FORCED_HEADERS; i++) {
        out->headers[out->count] = r.pch.headers[i];
        out->headers[out->count++].likely |= r.maybe_none;
    }
}

const char *cbm_ue_module_path(CBMArena *arena, const char *dir, const char *path) {
    size_t len = strlen(dir);
    char *out = cbm_arena_alloc(arena, len + strlen(path) + 2);
    if (!out) {
        return NULL;
    }
    memcpy(out, dir, len);
    while (*path) {
        size_t part = strcspn(path, "/");
        if (part == 2 && memcmp(path, "..", 2) == 0) {
            if (!len) {
                return NULL;
            }
            while (len && out[len - 1] != '/') {
                len--;
            }
            len -= len > 0;
        } else if (part && !(part == 1 && *path == '.')) {
            if (len) {
                out[len++] = '/';
            }
            memcpy(out + len, path, part);
            len += part;
        }
        path += part + (path[part] == '/');
    }
    out[len] = '\0';
    return out;
}
