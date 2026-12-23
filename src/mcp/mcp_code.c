/* The parts of search_graph, get_code_snippet and check_index_coverage about C and C++. */
#include "mcp/mcp_code.h"

#include "foundation/compat.h"
#include "foundation/compat_regex.h"
#include "mcp/compact_out.h"
#include "mcp/mcp_internal.h"
#include "mcp/mcp_refs.h"
#include "names/name_internal.h"
#include "names/name_source.h"
#include "names/pool.h"

#include <ctype.h>
#include <stdio.h>

static bool wants_json(const char *args) {
    char *format = cbm_mcp_get_string_arg(args, "format");
    bool json = format && strcmp(format, "json") == 0;
    free(format);
    return json;
}

/* The text for the caller; frees the document. */
static char *write_answer(yyjson_mut_doc *doc, const char *args) {
    char *json = cbm_mcp_doc_to_str(doc);
    yyjson_mut_doc_free(doc);
    if (!json || wants_json(args)) {
        return json;
    }
    char *tree = cbm_json_to_tree(json);
    free(json);
    return tree;
}

static void add_symbol_row(yyjson_mut_doc *doc, yyjson_mut_val *rows, const cbm_ref_symbol_t *s) {
    char flags[128];
    yyjson_mut_val *row = yyjson_mut_arr_add_obj(doc, rows);
    char *qn = cbm_symbol_full_name(s);
    cbm_sb_t at;
    cbm_sb_init(&at);
    cbm_sb_append(&at, s->path);
    cbm_put(&at, ":%u-%u", s->line, s->end_line > s->line ? s->end_line : s->line);
    char *place = cbm_sb_finish(&at);
    cbm_names_describe_flags(s->kind, s->flags, flags, sizeof(flags));
    yyjson_mut_obj_add_strcpy(doc, row, "qn", qn ? qn : "");
    yyjson_mut_obj_add_str(doc, row, "kind", cbm_sym_kind_name((cbm_sym_kind_t)s->kind));
    yyjson_mut_obj_add_strcpy(doc, row, "at", place ? place : "");
    yyjson_mut_obj_add_strcpy(doc, row, "flags", flags);
    free(place);
    free(qn);
}

/* ---- search_graph ---- */

enum { NAMES_PER_JOB = 16384, MAX_THREADS = 64 };

typedef struct {
    const cbm_name_index_t *ix;
    const atomic_int *cancelled;
    char *qn_literal;   /* the same for the qualified name */
    bool *scope_has_it; /* per scope: a part of it contains qn_literal */
    uint32_t kinds;
    const char *name_pattern, *qn_pattern;
    char *literal;    /* every matching name has it, in any case; "" = unknown */
    bool *files;      /* wanted; NULL = all */
    uint64_t *counts; /* per job */
    atomic_int failed;
    /* second pass: the symbols of one job that are on the page */
    uint64_t skip;
    int wanted, found;
    uint32_t *page; /* symbols */
} scan_t;

static bool contains(const char *text, size_t len, const char *part) {
    size_t size = strlen(part);
    for (size_t i = 0; i + size <= len; i++) {
        if (tolower((unsigned char)text[i]) == tolower((unsigned char)part[0]) &&
            _strnicmp(text + i, part, size) == 0) {
            return true;
        }
    }
    return size == 0;
}

/* '*' and '?' match across '/'; a pattern without them may stand anywhere in the path. Any case. */
static bool glob_matches(const char *pattern, const char *path) {
    if (!strpbrk(pattern, "*?")) {
        return contains(path, strlen(path), pattern);
    }
    const char *star = NULL, *retry = NULL;
    while (*path) {
        if (*pattern == '*') {
            star = ++pattern;
            retry = path;
        } else if (*pattern == '?' || tolower((unsigned char)*pattern) == tolower((unsigned char)*path)) {
            pattern++;
            path++;
        } else if (star) {
            pattern = star;
            path = ++retry;
        } else {
            return false;
        }
    }
    while (*pattern == '*') {
        pattern++;
    }
    return !*pattern;
}

/* The longest run of plain characters that a match must contain: spares most names the regular expression. */
static char *literal_of(const char *pattern) {
    char *best = calloc(strlen(pattern) + 1, 1);
    size_t best_len = 0;
    if (!best || strpbrk(pattern, "|\\")) {
        return best;
    }
    int depth = 0;
    for (const char *p = pattern; *p;) {
        size_t run = 0;
        while (isalnum((unsigned char)p[run]) || p[run] == '_') {
            run++;
        }
        size_t sure = run && p[run] && strchr("?*{", p[run]) ? run - 1 : run; /* the last one may be missing */
        if (!depth && sure > best_len) {
            memcpy(best, p, sure);
            best[best_len = sure] = '\0';
        }
        p += run;
        depth += *p == '(' || *p == '[' || *p == '{';
        depth -= (*p == ')' || *p == ']' || *p == '}') && depth;
        p += *p != '\0';
    }
    return best;
}

static bool compile(cbm_regex_t *regex, const char *pattern, char **error) {
    int code = cbm_regcomp(regex, pattern, CBM_REG_EXTENDED | CBM_REG_NOSUB | CBM_REG_ICASE);
    if (code == CBM_REG_OK) {
        return true;
    }
    if (error) {
        char text[256];
        snprintf(text, sizeof(text), "search_graph: %s regular expression: %.150s",
                 code == CBM_REG_ETOOBIG ? "too large a" : "invalid", pattern);
        *error = _strdup(text);
    }
    return false;
}

static bool is_regex(const char *pattern, char **error) {
    cbm_regex_t regex;
    if (pattern && !compile(&regex, pattern, error)) {
        return false;
    }
    if (pattern) {
        cbm_regfree(&regex);
    }
    return true;
}

/* One job: counts its symbols, and with `page` also notes those that are wanted. */
static void scan_names(scan_t *s, int job, bool page) {
    const cbm_name_index_t *ix = s->ix;
    cbm_regex_t name_regex, qn_regex;
    bool has_name = s->name_pattern && compile(&name_regex, s->name_pattern, NULL);
    bool has_qn = s->qn_pattern && compile(&qn_regex, s->qn_pattern, NULL);
    if (has_name != (s->name_pattern != NULL) || has_qn != (s->qn_pattern != NULL)) {
        atomic_store(&s->failed, 1);
    }
    uint32_t first = (uint32_t)job * NAMES_PER_JOB, end = first + NAMES_PER_JOB;
    end = end < ix->head->names ? end : ix->head->names;
    uint64_t count = 0;
    char *text = malloc(NI_MAX_NAME + 1);
    for (uint32_t n = first; text && n < end && !atomic_load(&s->failed); n++) {
        if (s->kinds && !(ix->kinds[n] & s->kinds)) {
            continue;
        }
        uint32_t len;
        const char *name = ni_name(ix, n, &len);
        if (has_name) {
            if (len > NI_MAX_NAME || !contains(name, len, s->literal)) {
                continue;
            }
            memcpy(text, name, len);
            text[len] = '\0';
            if (cbm_regexec(&name_regex, text, 0, NULL, 0) != CBM_REG_OK) {
                continue;
            }
        }
        bool in_name = has_qn && contains(name, len, s->qn_literal);
        uint32_t last;
        for (uint32_t i = ni_group(ix, n, false, &last); i < last; i++) {
            uint32_t meta = ix->sym_meta[i], file = ix->sym_file[i];
            if (ix->sym_scope[i] >= ix->head->scopes || (s->kinds && !(s->kinds >> ni_meta_kind(meta) & 1)) ||
                (meta & CBM_SYMF_MIRROR) || (s->files && (file >= ix->head->files || !s->files[file]))) {
                continue;
            }
            if (has_qn && !in_name && !s->scope_has_it[ix->sym_scope[i]]) {
                continue;
            }
            if (has_qn) {
                char *qn = cbm_symbol_scope_text(ix, ix->sym_scope[i], n);
                bool fits = qn && cbm_regexec(&qn_regex, qn, 0, NULL, 0) == CBM_REG_OK;
                free(qn);
                if (!fits) {
                    continue;
                }
            }
            if (page && count >= s->skip && s->found < s->wanted) {
                s->page[s->found++] = i;
            }
            count++;
        }
        if (page && s->found == s->wanted) {
            break;
        }
    }
    if (!text) {
        atomic_store(&s->failed, 1);
    }
    free(text);
    if (has_name) {
        cbm_regfree(&name_regex);
    }
    if (has_qn) {
        cbm_regfree(&qn_regex);
    }
    if (!page) {
        s->counts[job] = count;
    }
}

static void count_names(int job, void *context) {
    scan_t *s = context;
    if (s->cancelled && atomic_load(s->cancelled)) {
        atomic_store(&s->failed, 1);
    } else {
        scan_names(s, job, false);
    }
}

static bool mark_scopes(scan_t *s) {
    const cbm_name_index_t *ix = s->ix;
    s->qn_literal = literal_of(s->qn_pattern ? s->qn_pattern : "");
    s->scope_has_it = calloc((size_t)ix->head->scopes + 1, sizeof(*s->scope_has_it));
    if (!s->qn_literal || !s->scope_has_it) {
        return false;
    }
    for (uint32_t i = 1; s->qn_pattern && i < ix->head->scopes; i++) { /* parents come first */
        uint32_t len;
        const char *name = ni_name(ix, ix->scopes[i].name, &len);
        s->scope_has_it[i] =
            (ix->scopes[i].parent < i && s->scope_has_it[ix->scopes[i].parent]) || contains(name, len, s->qn_literal);
    }
    return true;
}

/* All symbols that fit, in the order of the index: short names first. */
static bool scan(scan_t *s, int offset, int limit, uint64_t *total) {
    int jobs = (int)((s->ix->head->names + NAMES_PER_JOB - 1) / NAMES_PER_JOB);
    s->counts = calloc((size_t)jobs + 1, sizeof(*s->counts));
    s->page = calloc((size_t)limit, sizeof(*s->page));
    s->literal = literal_of(s->name_pattern ? s->name_pattern : "");
    if (!s->counts || !s->page || !s->literal || !mark_scopes(s)) {
        return false;
    }
    cbm_pool_for(jobs, 0, count_names, s);
    uint64_t before = 0;
    s->wanted = limit;
    for (int j = 0; j < jobs && !atomic_load(&s->failed); j++) {
        uint64_t behind = before + s->counts[j];
        if (behind > (uint64_t)offset && s->found < limit) {
            s->skip = (uint64_t)offset > before ? (uint64_t)offset - before : 0;
            scan_names(s, j, true);
        }
        before = behind;
    }
    *total = before;
    return !atomic_load(&s->failed);
}

static void add_page(yyjson_mut_doc *doc, yyjson_mut_val *root, uint64_t total, int offset, int count) {
    yyjson_mut_obj_add_uint(doc, root, "total", total);
    yyjson_mut_obj_add_int(doc, root, "returned", count);
    yyjson_mut_obj_add_bool(doc, root, "has_more", (uint64_t)offset + (uint64_t)count < total);
    if ((uint64_t)offset + (uint64_t)count < total) {
        yyjson_mut_obj_add_int(doc, root, "next_offset", offset + count);
    }
}

static cbm_ref_symbol_t symbol_at(const cbm_name_index_t *ix, uint32_t i, char **name) {
    cbm_ref_symbol_t s = {.path = ni_file_path(ix, ix->sym_file[i]),
                          .line = ix->sym_line[i],
                          .end_line = ix->sym_end[i],
                          .flags = (uint16_t)(ix->sym_meta[i] & 0xFFFF),
                          .kind = (uint8_t)ni_meta_kind(ix->sym_meta[i])};
    *name = cbm_symbol_scope_text(ix, ix->sym_scope[i], ni_name_of_symbol(ix, i));
    s.name = *name ? *name : "";
    s.scope = "";
    return s;
}

/* Words are looked up as find_symbol does it. */
static bool search_words(const cbm_name_index_t *ix, const char *words, uint32_t kinds, const char *file_pattern,
                         int offset, int limit, yyjson_mut_doc *doc, yyjson_mut_val *root, uint64_t *total) {
    enum { MOST = 5000 };
    cbm_name_query_t query = {.text = words, .kinds = kinds, .third_party_last = true, .limit = MOST};
    cbm_name_result_t found;
    if (!cbm_name_index_search(ix, &query, &found)) {
        return false;
    }
    yyjson_mut_val *rows = yyjson_mut_arr(doc);
    int seen = 0, shown = 0;
    for (int i = 0; i < found.count; i++) {
        const cbm_name_hit_t *hit = &found.hits[i];
        if ((file_pattern && !glob_matches(file_pattern, hit->path)) || seen++ < offset || shown == limit) {
            continue;
        }
        cbm_ref_symbol_t s = {.name = hit->name,
                              .scope = hit->scope,
                              .path = hit->path,
                              .line = hit->line,
                              .end_line = hit->end_line,
                              .flags = hit->flags,
                              .kind = hit->kind};
        add_symbol_row(doc, rows, &s);
        shown++;
    }
    *total = file_pattern ? (uint64_t)seen : found.total;
    add_page(doc, root, *total, offset, shown);
    if (file_pattern && found.total > MOST) {
        yyjson_mut_obj_add_str(doc, root, "incomplete", "file_pattern was applied to the best 5000 names only");
    }
    yyjson_mut_obj_add_val(doc, root, "symbols", rows);
    cbm_name_result_free(&found);
    return true;
}

char *cbm_code_search(const cbm_code_request_t *request, uint64_t *total, char **error) {
    const char *args = request->args;
    const cbm_name_index_t *ix = cbm_name_cache_index(request->cache, request->project);
    *total = 0;
    *error = NULL;
    char *label = cbm_mcp_get_string_arg(args, "label"), *query = cbm_mcp_get_string_arg(args, "query");
    char *name_pattern = cbm_mcp_get_string_arg(args, "name_pattern");
    char *qn_pattern = cbm_mcp_get_string_arg(args, "qn_pattern");
    char *file_pattern = cbm_mcp_get_string_arg(args, "file_pattern");
    char *relationship = cbm_mcp_get_string_arg(args, "relationship");
    int limit = cbm_mcp_get_int_arg(args, "limit", 50), offset = cbm_mcp_get_int_arg(args, "offset", 0);
    limit = limit < 1 ? 1 : limit > 500 ? 500 : limit;
    offset = offset < 0 ? 0 : offset;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    if (request->notice) {
        yyjson_mut_obj_add_strcpy(doc, root, "outdated", request->notice);
    }
    scan_t s = {.ix = ix, .cancelled = request->cancelled};
    char *kind_error = NULL;
    bool done = true;
    if (!ix || !cbm_names_parse_kinds(label, &s.kinds, &kind_error)) {
        yyjson_mut_obj_add_str(doc, root, "note", ix ? "no kind of C and C++ symbol has this label" : "no index");
    } else if (relationship || cbm_mcp_get_int_arg(args, "min_degree", -1) >= 0 ||
               cbm_mcp_get_int_arg(args, "max_degree", -1) >= 0 || cbm_mcp_get_bool_arg(args, "exclude_entry_points")) {
        yyjson_mut_obj_add_str(doc, root, "note",
                               "not searched: relationship, degree and entry points are known for C# and Rust only. "
                               "For C and C++ ask find_references about one symbol.");
    } else if (query && *query) {
        done = search_words(ix, query, s.kinds, file_pattern && *file_pattern ? file_pattern : NULL, offset, limit, doc,
                            root, total);
    } else if (!is_regex(name_pattern, error) || !is_regex(qn_pattern, error)) {
        done = false;
    } else {
        s.name_pattern = name_pattern;
        s.qn_pattern = qn_pattern;
        if (file_pattern && *file_pattern) {
            s.files = calloc(ix->head->files + 1, sizeof(*s.files));
            for (uint32_t f = 0; s.files && f < ix->head->files; f++) {
                s.files[f] = glob_matches(file_pattern, ni_file_path(ix, f));
            }
        }
        done = (s.files || !file_pattern || !*file_pattern) && scan(&s, offset, limit, total);
        yyjson_mut_val *rows = yyjson_mut_arr(doc);
        for (int i = 0; done && i < s.found; i++) {
            char *name;
            cbm_ref_symbol_t symbol = symbol_at(ix, s.page[i], &name);
            add_symbol_row(doc, rows, &symbol);
            free(name);
        }
        add_page(doc, root, *total, offset, s.found);
        yyjson_mut_obj_add_val(doc, root, "symbols", rows);
    }
    free(kind_error);
    free(s.files);
    free(s.counts);
    free(s.page);
    free(s.literal);
    free(s.qn_literal);
    free(s.scope_has_it);
    free(label);
    free(query);
    free(name_pattern);
    free(qn_pattern);
    free(file_pattern);
    free(relationship);
    char *json = done ? cbm_mcp_doc_to_str(doc) : NULL;
    yyjson_mut_doc_free(doc);
    if (!json && !*error) {
        *error = _strdup("search_graph: cancelled, or out of memory");
    }
    return json;
}

/* ---- get_code_snippet ---- */

enum { MOST_LINES = 500, OUTLINED_FROM = 200, MAX_OVERLOADS = 50 };

/* Has the file still the size and time that the index knows? */
static const char *freshness_of(const cbm_name_index_t *ix, uint32_t file) {
    cbm_sb_t text;
    cbm_sb_init(&text);
    cbm_sb_append(&text, ix->root);
    cbm_sb_append(&text, "/");
    cbm_sb_append(&text, ni_file_path(ix, file));
    char *path = cbm_sb_finish(&text);
    wchar_t *wide = path ? cbm_path_to_wide(path) : NULL;
    WIN32_FILE_ATTRIBUTE_DATA data = {0};
    bool there = wide && GetFileAttributesExW(wide, GetFileExInfoStandard, &data);
    free(wide);
    free(path);
    uint64_t size = (uint64_t)data.nFileSizeHigh << 32 | data.nFileSizeLow;
    uint64_t mtime = (uint64_t)data.ftLastWriteTime.dwHighDateTime << 32 | data.ftLastWriteTime.dwLowDateTime;
    return !there ? "missing" : size == ix->files[file].size && mtime == ix->files[file].mtime ? "current" : "changed";
}

/* The line on which the declaration starts: "template <...>" and the result type may stand above the name. */
static uint32_t first_line(const cbm_name_index_t *ix, uint32_t file, const cbm_ref_symbol_t *s) {
    const ni_file_t *f = &ix->files[file];
    for (uint32_t i = 0; f->first <= ix->head->symbols && i < f->count && f->first + i < ix->head->symbols; i++) {
        const ni_decl_t *d = &ix->decls[f->first + i];
        uint32_t len;
        const char *name = ni_name(ix, d->name, &len);
        if (d->line != s->line || d->kind != s->kind || strlen(s->name) != len || memcmp(name, s->name, len) != 0 ||
            d->decl_token == NI_NO_ID) {
            continue;
        }
        uint32_t line = 1, tokens = 0;
        for (const uint8_t *p = ix->lines + f->lines, *end = p + f->line_count; p < end; p++) {
            tokens += *p;
            if (tokens > d->decl_token) {
                return line < s->line ? line : s->line;
            }
            line += *p != 255;
        }
    }
    return s->line;
}

/* All symbols that a name may stand for. */
typedef struct {
    const cbm_ref_symbol_t *items[2 * MAX_OVERLOADS];
    bool nested[2 * MAX_OVERLOADS]; /* the full name is longer than the one asked for */
    int count, total;
} candidates_t;

static void add_candidates(candidates_t *c, const cbm_symbol_list_t *list, const char *wanted) {
    c->total += list->total;
    for (int i = 0; i < list->count && c->count < 2 * MAX_OVERLOADS; i++) {
        char *full = cbm_symbol_full_name(&list->items[i]);
        c->nested[c->count] = wanted && full && strcmp(full, wanted) != 0;
        c->items[c->count++] = &list->items[i];
        free(full);
    }
}

static bool is_function(const cbm_ref_symbol_t *s) {
    return s->kind == CBM_SYM_FUNCTION || s->kind == CBM_SYM_METHOD;
}

/* The one to show, or -1 if that is not clear. Definitions go before declarations, just the name before a longer one.
 * Of several types, macros or fields it is the first: the list has the best first. Functions may be overloads. */
static int choose(const candidates_t *c) {
    for (int strict = 3; strict >= 0; strict--) {
        int found = -1, functions = 0, others = 0;
        for (int i = 0; i < c->count; i++) {
            bool defined = (c->items[i]->flags & CBM_SYMF_DEFINITION) != 0;
            if (((strict & 1) && !defined) || ((strict & 2) && c->nested[i])) {
                continue;
            }
            found = found < 0 ? i : found;
            *(is_function(c->items[i]) ? &functions : &others) += 1;
        }
        if (functions + others) {
            return functions + (others > 0) == 1 ? found : -1;
        }
    }
    return -1;
}

static char *answer_several(const candidates_t *c, const char *name, const char *args) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    char text[512];
    snprintf(text, sizeof(text),
             "%d symbols are called \"%.200s\". Ask again with a full name, or for one overload with file:line.",
             c->total, name);
    yyjson_mut_obj_add_str(doc, root, "status", "ambiguous");
    yyjson_mut_obj_add_strcpy(doc, root, "message", text);
    yyjson_mut_val *rows = yyjson_mut_arr(doc);
    for (int i = 0; i < c->count; i++) {
        add_symbol_row(doc, rows, c->items[i]);
    }
    yyjson_mut_obj_add_val(doc, root, "suggestions", rows);
    return write_answer(doc, args);
}

static void add_members(const cbm_name_index_t *ix, const cbm_ref_symbol_t *s, const char *args, yyjson_mut_doc *doc,
                        yyjson_mut_val *root) {
    int limit = cbm_mcp_get_int_arg(args, "member_limit", 50), offset = cbm_mcp_get_int_arg(args, "member_offset", 0);
    limit = limit < 1 ? 1 : limit > 500 ? 500 : limit;
    offset = offset < 0 ? 0 : offset;
    cbm_name_result_t all;
    yyjson_mut_val *rows = yyjson_mut_arr(doc);
    int total = 0, shown = 0;
    if (cbm_name_index_file_symbols(ix, s->path, &all)) {
        for (int i = 0; i < all.count; i++) {
            const cbm_name_hit_t *m = &all.hits[i];
            bool itself = m->line == s->line && strcmp(m->name, s->name) == 0;
            if (itself || m->line < s->line || m->end_line > s->end_line || (m->flags & CBM_SYMF_FORWARD) ||
                total++ < offset || shown == limit) {
                continue;
            }
            char lines[48];
            snprintf(lines, sizeof(lines), "%u-%u", m->line, m->end_line);
            yyjson_mut_val *row = yyjson_mut_arr_add_obj(doc, rows);
            yyjson_mut_obj_add_strcpy(doc, row, "name", m->name);
            yyjson_mut_obj_add_str(doc, row, "kind", cbm_sym_kind_name((cbm_sym_kind_t)m->kind));
            yyjson_mut_obj_add_strcpy(doc, row, "lines", lines);
            shown++;
        }
        cbm_name_result_free(&all);
    }
    yyjson_mut_obj_add_str(doc, root, "source_mode", "outline");
    yyjson_mut_obj_add_int(doc, root, "members_total", total);
    yyjson_mut_obj_add_int(doc, root, "members_returned", shown);
    yyjson_mut_obj_add_bool(doc, root, "members_has_more", offset + shown < total);
    if (offset + shown < total) {
        yyjson_mut_obj_add_int(doc, root, "next_member_offset", offset + shown);
    }
    yyjson_mut_obj_add_val(doc, root, "members", rows);
}

/* Whole lines from `start` to `end`, at most `cap` bytes; `*end` becomes the last one. free() it. */
static char *cut_lines(const char *text, size_t len, uint32_t start, uint32_t *end, size_t cap) {
    const char *p = text, *stop = text + len;
    for (uint32_t line = 1; line < start && p < stop; line++) {
        const char *newline = memchr(p, '\n', (size_t)(stop - p));
        p = newline ? newline + 1 : stop;
    }
    const char *from = p;
    uint32_t line = start;
    for (; line <= *end && p < stop; line++) {
        const char *newline = memchr(p, '\n', (size_t)(stop - p));
        const char *next = newline ? newline + 1 : stop;
        if ((size_t)(next - from) > cap) {
            break;
        }
        p = next;
    }
    *end = line - 1;
    char *raw = malloc((size_t)(p - from) + 1);
    if (!raw) {
        return NULL;
    }
    char *to = raw;
    for (const char *c = from; c < p; c++) {
        *to = *c;
        to += *c != '\r' && *c != '\0';
    }
    *to = '\0';
    char *clean = cbm_mcp_utf8_lossy(raw);
    free(raw);
    return clean;
}

static void add_source(const cbm_name_index_t *ix, uint32_t file, const cbm_ref_symbol_t *s, const char *args,
                       bool whole, yyjson_mut_doc *doc, yyjson_mut_val *root) {
    uint32_t first = first_line(ix, file, s), last = s->end_line > s->line ? s->end_line : s->line;
    int asked = cbm_mcp_get_int_arg(args, "start_line", 0), lines = cbm_mcp_get_int_arg(args, "max_lines", MOST_LINES);
    int tokens = cbm_mcp_get_int_arg(args, "max_output_tokens", whole ? 0 : 2500);
    uint32_t start = asked > (int)first && asked <= (int)last ? (uint32_t)asked : first;
    lines = lines < 1 || lines > MOST_LINES ? MOST_LINES : lines;
    uint32_t end = last - start >= (uint32_t)lines ? start + (uint32_t)lines - 1 : last;
    cbm_source_t source = {0};
    cbm_sb_t text;
    cbm_sb_init(&text);
    cbm_sb_append(&text, ix->root);
    cbm_sb_append(&text, "/");
    cbm_sb_append(&text, s->path);
    char *path = cbm_sb_finish(&text);
    wchar_t *wide = path ? cbm_path_to_wide(path) : NULL;
    cbm_source_status_t status = wide ? cbm_source_read(&source, wide, ix->files[file].size) : CBM_SOURCE_NO_MEMORY;
    char *code = status == CBM_SOURCE_OK
                     ? cut_lines(source.text, source.len, start, &end, tokens > 0 ? (size_t)tokens * 4 : SIZE_MAX)
                     : NULL;
    yyjson_mut_obj_add_uint(doc, root, "start_line", start);
    yyjson_mut_obj_add_uint(doc, root, "end_line", code ? end : last);
    yyjson_mut_obj_add_str(doc, root, "source_mode", "full");
    if (!code) {
        yyjson_mut_obj_add_strcpy(doc, root, "error", cbm_source_status_text(status));
    } else if (end < last) {
        yyjson_mut_obj_add_bool(doc, root, "source_truncated", true);
        yyjson_mut_obj_add_uint(doc, root, "next_start_line", end + 1);
        yyjson_mut_obj_add_uint(doc, root, "original_end_line", last);
        if (end < start) {
            yyjson_mut_obj_add_str(doc, root, "hint", "raise max_output_tokens: not even one line fits");
        }
    }
    yyjson_mut_obj_add_strcpy(doc, root, "source", code ? code : "");
    free(code);
    free(wide);
    free(path);
    cbm_source_free(&source);
}

/* The others of the same rank as the one that is shown. */
static void add_others(const candidates_t *c, const cbm_ref_symbol_t *shown, yyjson_mut_doc *doc,
                       yyjson_mut_val *root) {
    enum { MOST = 5 };
    yyjson_mut_val *rows = yyjson_mut_arr(doc);
    for (int i = 0; i < c->count && yyjson_mut_arr_size(rows) < MOST; i++) {
        const cbm_ref_symbol_t *s = c->items[i];
        if (s != shown && (s->flags & CBM_SYMF_DEFINITION) && !is_function(s) && !c->nested[i]) {
            char place[1024];
            snprintf(place, sizeof(place), "%s:%u", s->path, s->line);
            yyjson_mut_arr_add_strcpy(doc, rows, place);
        }
    }
    if (yyjson_mut_arr_size(rows)) {
        yyjson_mut_obj_add_val(doc, root, "also_defined_at", rows);
    }
}

static char *answer_one(const cbm_code_request_t *request, const cbm_name_index_t *ix, const candidates_t *all,
                        const cbm_ref_symbol_t *s) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    char *full = cbm_symbol_full_name(s);
    int32_t file = ni_find_file(ix, s->path);
    const char *state = file >= 0 ? freshness_of(ix, (uint32_t)file) : "missing";
    if (request->notice) {
        yyjson_mut_obj_add_strcpy(doc, root, "outdated", request->notice);
    }
    yyjson_mut_obj_add_strcpy(doc, root, "name", s->name);
    yyjson_mut_obj_add_strcpy(doc, root, "qualified_name", full ? full : "");
    yyjson_mut_obj_add_str(doc, root, "label", cbm_sym_kind_name((cbm_sym_kind_t)s->kind));
    yyjson_mut_obj_add_strcpy(doc, root, "file_path", s->path);
    add_others(all, s, doc, root);
    free(full);
    char *mode = cbm_mcp_get_string_arg(request->args, "source_mode");
    bool whole = mode && strcmp(mode, "full") == 0;
    bool container = s->kind == CBM_SYM_CLASS || s->kind == CBM_SYM_STRUCT || s->kind == CBM_SYM_UNION ||
                     s->kind == CBM_SYM_INTERFACE || s->kind == CBM_SYM_NAMESPACE;
    bool outline =
        mode && strcmp(mode, "outline") == 0 ? true : !whole && container && s->end_line - s->line >= OUTLINED_FROM;
    free(mode);
    if (strcmp(state, "current") != 0) {
        /* The lines of the index would show another piece of code. */
        yyjson_mut_obj_add_bool(doc, root, "source_drift", true);
        yyjson_mut_obj_add_str(doc, root, "freshness", state);
        yyjson_mut_obj_add_str(doc, root, "recommended_action", "ask again; if it stays, index_repository");
    } else if (outline) {
        yyjson_mut_obj_add_uint(doc, root, "start_line", s->line);
        yyjson_mut_obj_add_uint(doc, root, "end_line", s->end_line);
        add_members(ix, s, request->args, doc, root);
    } else {
        add_source(ix, (uint32_t)file, s, request->args, whole, doc, root);
    }
    if (is_function(s) && !(s->flags & CBM_SYMF_DEFINITION)) {
        yyjson_mut_obj_add_str(doc, root, "note", "only a declaration: the index has no body of this function");
    }
    if (cbm_mcp_get_bool_arg(request->args, "include_neighbors")) {
        yyjson_mut_obj_add_str(doc, root, "neighbors", "find_references with relation=callers or callees");
    }
    return write_answer(doc, request->args);
}

/* Symbols whose scope is written otherwise than people call it: the members of FString stand in "class
 * UE_STRING_CLASS", and a name may come from a base class. */
static void look_up_meaning(const cbm_code_request_t *request, const cbm_name_index_t *ix, const char *name,
                            cbm_symbol_list_t *out) {
    const char *why;
    *out = (cbm_symbol_list_t){0};
    cbm_refs_t *refs = strstr(name, "::") ? cbm_name_cache_refs(request->cache, request->project, &why) : NULL;
    cbm_ref_query_t query = {.name = name};
    cbm_ref_result_t found;
    if (!refs || !cbm_refs_targets(refs, &query, &found)) {
        return;
    }
    for (int i = 0; i < found.target_count && !out->total; i++) {
        char *full = cbm_symbol_full_name(&found.targets[i].symbol);
        size_t len = full ? strlen(full) : 0, tail = strlen(name);
        if (full && (len < tail || strcmp(full + len - tail, name) != 0) &&
            !cbm_symbol_lookup(ix, full, 0, MAX_OVERLOADS, out)) {
            *out = (cbm_symbol_list_t){0};
        }
        free(full);
    }
    cbm_ref_result_free(&found);
}

char *cbm_code_snippet(const cbm_code_request_t *request, bool *unknown, char **error) {
    *unknown = false;
    *error = NULL;
    char *name = cbm_mcp_get_string_arg(request->args, "qualified_name");
    const cbm_name_index_t *ix = cbm_name_cache_index(request->cache, request->project);
    cbm_symbol_list_t list = {0}, meant = {0};
    char *clean = name ? cbm_symbol_clean_name(name) : NULL;
    const char *wanted = clean && strncmp(clean, "::", 2) == 0 ? clean + 2 : clean;
    char *answer = NULL;
    if (!ix || !clean) {
        *unknown = true;
    } else if (cbm_symbol_lookup(ix, name, 0, MAX_OVERLOADS, &list)) {
        bool place = cbm_symbol_is_place(name);
        candidates_t c = {.total = 0};
        add_candidates(&c, &list, place ? NULL : wanted);
        if (!place && wanted == clean) {
            look_up_meaning(request, ix, clean, &meant);
            add_candidates(&c, &meant, NULL);
        }
        int one = c.count == 1 ? 0 : choose(&c);
        *unknown = !c.count;
        if (c.count) {
            answer = one >= 0 ? answer_one(request, ix, &c, c.items[one]) : answer_several(&c, name, request->args);
        }
        cbm_symbol_list_free(&meant);
        cbm_symbol_list_free(&list);
    }
    free(clean);
    free(name);
    if (!answer) {
        *error = _strdup(*unknown ? "symbol not found" : "out of memory");
    }
    return answer;
}

/* ---- check_index_coverage ---- */

/* "path: reason" -> the reason, if the entry is about this path. */
static const char *failure_of(const char *entry, const char *path, bool folder) {
    size_t len = strlen(path);
    if (_strnicmp(entry, path, len) != 0) {
        return NULL;
    }
    if (folder) {
        return !len || entry[len] == '/' ? entry : NULL;
    }
    return entry[len] == ':' ? entry + len + 1 + (entry[len + 1] == ' ') : NULL;
}

static void cover_folder(const cbm_name_index_t *ix, const cbm_name_project_t *project, const char *path,
                         yyjson_mut_doc *doc, yyjson_mut_val *item) {
    uint32_t first = 0, end = 0, count = 0, partial = 0;
    char prefix[4096];
    snprintf(prefix, sizeof(prefix), "%s%s", path, *path ? "/" : "");
    if (ni_files_below(ix, prefix, &first, &end)) {
        for (uint32_t f = first; f < end; f++) {
            count++;
            partial += (ix->files[f].marks & NI_FILE_TRUNCATED) != 0;
        }
    }
    yyjson_mut_obj_add_uint(doc, item, "c_cpp_files", count);
    if (partial) {
        yyjson_mut_obj_add_uint(doc, item, "c_cpp_files_with_too_many_names", partial);
    }
    yyjson_mut_val *failed = yyjson_mut_arr(doc);
    for (size_t i = 0; i < project->failed_file_count; i++) {
        if (failure_of(project->failed_files[i], path, true)) {
            yyjson_mut_arr_add_strcpy(doc, failed, project->failed_files[i]);
        }
    }
    if (yyjson_mut_arr_size(failed)) {
        yyjson_mut_obj_add_val(doc, item, "c_cpp_failed", failed);
    }
}

bool cbm_code_coverage(const cbm_code_request_t *request, const char *path, bool folder, yyjson_mut_doc *doc,
                       yyjson_mut_val *item) {
    const cbm_name_index_t *ix = cbm_name_cache_index(request->cache, request->project);
    const cbm_name_project_t *project = cbm_name_cache_project(request->cache);
    if (!ix || !project) {
        return false;
    }
    if (folder) {
        cover_folder(ix, project, path, doc, item);
        return true;
    }
    int32_t file = ni_find_file(ix, path);
    const char *reason = NULL;
    for (size_t i = 0; i < project->failed_file_count && !reason; i++) {
        reason = failure_of(project->failed_files[i], path, false);
    }
    if (file >= 0) {
        bool partial = (ix->files[file].marks & NI_FILE_TRUNCATED) != 0;
        yyjson_mut_obj_add_str(doc, item, "status", partial ? "partial" : "indexed");
        yyjson_mut_obj_add_uint(doc, item, "symbols", ix->files[file].count);
        yyjson_mut_obj_add_str(doc, item, "freshness", freshness_of(ix, (uint32_t)file));
        if (partial) {
            yyjson_mut_obj_add_str(doc, item, "reason", "too many names: uses in its last part are not found");
        }
        return true;
    }
    if (!reason && !cbm_lang_for_path(path)) {
        return false;
    }
    yyjson_mut_obj_add_str(doc, item, "status", reason ? "failed" : "not_indexed");
    yyjson_mut_obj_add_strcpy(doc, item, "reason",
                              reason ? reason
                                     : "missing, generated, ignored, or part of a plugin or third-party code that the "
                                       "project does not use");
    return true;
}
