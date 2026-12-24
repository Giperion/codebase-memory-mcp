#include "mcp/editor.h"

#include "foundation/win_utf8.h"
#include "mcp/editor_files.h"
#include "mcp/editor_text.h"
#include "mcp/mcp_code.h"
#include "mcp/mcp_internal.h"
#include "mcp/mcp_refs.h"
#include "names/name_source.h"
#include "names/name_text.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { TIME_LIMIT_MS = 60000 };

struct cbm_editor {
    char *project;
    cbm_editor_files_t *files;
};

/* One request. */
typedef struct {
    cbm_editor_t *editor;
    const cbm_editor_host_t *host;
    cbm_editor_error_t *error;
    yyjson_doc *in;
    yyjson_val *params;
    yyjson_mut_doc *doc;
    yyjson_mut_val *root;
    char *project;
    const cbm_name_index_t *ix;
    char *path; /* the parameter, relative to the root of the project if it is below it */
} call_t;

static bool fail(call_t *a, int code, const char *message) {
    if (!a->error->code) {
        a->error->code = code;
        a->error->message = _strdup(message ? message : "out of memory");
    }
    return false;
}

/* ---- parameters ---- */

static const char *text_of(const call_t *a, const char *key) {
    return yyjson_get_str(yyjson_obj_get(a->params, key));
}

static int number_of(const call_t *a, const char *key, int least, int most, int otherwise) {
    yyjson_val *value = yyjson_obj_get(a->params, key);
    if (!yyjson_is_int(value)) {
        return otherwise;
    }
    int64_t n = yyjson_get_sint(value);
    return n < least ? least : n > most ? most : (int)n;
}

static bool flag_of(const call_t *a, const char *key, bool otherwise) {
    yyjson_val *value = yyjson_obj_get(a->params, key);
    return yyjson_is_bool(value) ? yyjson_get_bool(value) : otherwise;
}

/* "D:\UE\Engine\A.h" as "Engine/A.h", if D:/UE is the root; free() it. */
static char *relative_path(const char *path, const char *root) {
    char *copy = _strdup(path);
    for (char *c = copy; c && *c; c++) {
        *c = *c == '\\' ? '/' : *c;
    }
    size_t len = root ? strlen(root) : 0;
    if (copy && len && _strnicmp(copy, root, len) == 0 && copy[len] == '/') {
        memmove(copy, copy + len + 1, strlen(copy + len + 1) + 1);
    }
    return copy;
}

static bool take_path(call_t *a) {
    const char *path = text_of(a, "path");
    if (!path || !*path) {
        return fail(a, CBM_EDITOR_BAD_PARAMS, "path is missing");
    }
    const cbm_name_project_t *project = cbm_name_cache_project(a->host->names);
    a->path = relative_path(path, project ? project->root : NULL);
    return a->path || fail(a, CBM_EDITOR_NO_ANSWER, NULL);
}

/* ---- the project ---- */

static cbm_editor_job_t job_of(const call_t *a, uint64_t *since_ms, const char **error) {
    *since_ms = 0;
    *error = NULL;
    return a->host->job && a->project ? a->host->job(a->host->server, a->project, since_ms, error)
                                      : CBM_EDITOR_JOB_NONE;
}

static bool take_project(call_t *a) {
    const char *named = text_of(a, "project");
    const char *project = named && *named ? named : a->editor->project;
    a->project = project ? _strdup(project) : NULL;
    return a->project != NULL;
}

/* Opens the index. `needed`: without one the request fails. */
static bool open_index(call_t *a, bool needed) {
    if (!take_project(a)) {
        return !needed || fail(a, CBM_EDITOR_NO_INDEX, "no project is open: editor/open");
    }
    const char *notice = NULL, *ignored;
    uint64_t since_ms;
    bool stale = false;
    if (job_of(a, &since_ms, &ignored) == CBM_EDITOR_JOB_RUNNING) {
        stale = true; /* it reads everything anyway */
    } else if (flag_of(a, "wait", true)) {
        notice = cbm_index_update(a->host->updates, a->project, a->host->cancelled, a->host->names);
    } else {
        stale = cbm_index_update_later(a->host->updates, a->project, &notice, &since_ms);
    }
    if (stale) {
        yyjson_mut_obj_add_bool(a->doc, a->root, "stale", true);
    }
    if (notice) {
        yyjson_mut_obj_add_strcpy(a->doc, a->root, "outdated", notice);
    }
    cbm_name_cache_renew(a->host->names);
    a->ix = cbm_name_cache_index(a->host->names, a->project);
    return a->ix || !needed || fail(a, CBM_EDITOR_NO_INDEX, "the project has no index: editor/index");
}

static bool describe_state(call_t *a) {
    cbm_name_project_t p;
    const char *notice = NULL, *error;
    uint64_t job_ms, update_ms = 0;
    bool indexed = a->project && cbm_name_project_exists(a->project) && cbm_name_project_load(a->project, &p);
    cbm_editor_job_t job = job_of(a, &job_ms, &error);
    bool indexing = job == CBM_EDITOR_JOB_RUNNING;
    bool updating = indexed && !indexing && cbm_index_update_later(a->host->updates, a->project, &notice, &update_ms);
    if (a->project) {
        yyjson_mut_obj_add_strcpy(a->doc, a->root, "project", a->project);
    }
    yyjson_mut_obj_add_str(a->doc, a->root, "state",
                           indexing   ? "indexing"
                           : updating ? "updating"
                           : indexed  ? "ready"
                                      : "missing");
    if (indexing || updating) {
        yyjson_mut_obj_add_uint(a->doc, a->root, "elapsed_ms", indexing ? job_ms : update_ms);
    }
    if (job == CBM_EDITOR_JOB_FAILED || notice) {
        yyjson_mut_obj_add_strcpy(a->doc, a->root, "problem", notice ? notice : error ? error : "indexing failed");
    }
    if (indexed) {
        yyjson_mut_obj_add_strcpy(a->doc, a->root, "root", p.root);
        yyjson_mut_obj_add_sint(a->doc, a->root, "files", p.files);
        yyjson_mut_obj_add_sint(a->doc, a->root, "symbols", p.symbols);
        if (p.uproject_used) {
            yyjson_mut_obj_add_strcpy(a->doc, a->root, "uproject", p.uproject_used);
        }
        if (p.indexed_at) {
            yyjson_mut_obj_add_strcpy(a->doc, a->root, "indexed_at", p.indexed_at);
        }
        cbm_name_project_free(&p);
    }
    return true;
}

static bool answer_state(call_t *a) {
    (void)take_project(a);
    return describe_state(a);
}

static bool remember_project(call_t *a) {
    free(a->editor->project);
    a->editor->project = a->project ? _strdup(a->project) : NULL;
    return a->editor->project != NULL;
}

static void list_projects(call_t *a) {
    size_t count = 0;
    char **names = cbm_name_project_list(&count);
    yyjson_mut_val *rows = yyjson_mut_obj_add_arr(a->doc, a->root, "projects");
    for (size_t i = 0; i < count; i++) {
        cbm_name_project_t p;
        if (cbm_name_project_load(names[i], &p)) {
            yyjson_mut_val *row = yyjson_mut_arr_add_obj(a->doc, rows);
            yyjson_mut_obj_add_strcpy(a->doc, row, "name", p.name);
            yyjson_mut_obj_add_strcpy(a->doc, row, "root", p.root);
            cbm_name_project_free(&p);
        }
        free(names[i]);
    }
    free(names);
}

/* The project with the innermost root that contains the path; free() it. */
static char *project_of(const char *path) {
    size_t count = 0, best_len = 0;
    char **names = cbm_name_project_list(&count), *best = NULL;
    char *clean = relative_path(path, NULL);
    for (size_t i = 0; i < count; i++) {
        cbm_name_project_t p;
        if (clean && cbm_name_project_load(names[i], &p)) {
            size_t len = strlen(p.root);
            if (len > best_len && _strnicmp(clean, p.root, len) == 0 && (!clean[len] || clean[len] == '/')) {
                best_len = len;
                free(best);
                best = _strdup(names[i]);
            }
            cbm_name_project_free(&p);
        }
        free(names[i]);
    }
    free(names);
    free(clean);
    return best;
}

static bool answer_open(call_t *a) {
    const char *name = text_of(a, "project"), *path = text_of(a, "path");
    if ((!name || !*name) && (!path || !*path)) {
        return fail(a, CBM_EDITOR_BAD_PARAMS, "path or project is missing");
    }
    a->project = name && *name ? _strdup(name) : project_of(path);
    if (!a->project || !cbm_name_project_exists(a->project)) {
        yyjson_mut_obj_add_str(a->doc, a->root, "state", "missing");
        list_projects(a);
        return true;
    }
    return (remember_project(a) || fail(a, CBM_EDITOR_NO_ANSWER, NULL)) && describe_state(a);
}

static bool answer_index(call_t *a) {
    static const char *const passed[] = {"uproject", "third_party"};
    const char *root = text_of(a, "root");
    cbm_name_project_t p = {0};
    if (root && *root) {
        a->project = text_of(a, "project") ? _strdup(text_of(a, "project")) : project_of(root);
        /* A project further up contains this folder, but it is not the one that is asked for. */
        char *clean = relative_path(root, NULL);
        if (a->project && !text_of(a, "project") && cbm_name_project_load(a->project, &p) && clean &&
            _stricmp(p.root, clean) != 0) {
            free(a->project);
            a->project = NULL;
            cbm_name_project_free(&p);
        }
        free(clean);
    } else if (!take_project(a) || !cbm_name_project_load(a->project, &p)) {
        return fail(a, CBM_EDITOR_BAD_PARAMS, "root is missing, and no project is open");
    }
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *args = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, args);
    yyjson_mut_obj_add_strcpy(doc, args, "repo_path", root && *root ? root : p.root);
    if (a->project) {
        yyjson_mut_obj_add_strcpy(doc, args, "name", a->project);
    }
    /* Only C and C++; but the description keeps the mode, so that the graph of an agent goes on
     * being updated. */
    yyjson_mut_obj_add_strcpy(doc, args, "mode", p.mode && *p.mode ? p.mode : "symbols");
    yyjson_mut_obj_add_str(doc, args, "_cbm_stage", "names");
    yyjson_mut_obj_add_bool(doc, args, "async", true);
    yyjson_mut_obj_add_bool(doc, args, "rescan", flag_of(a, "rescan", false));
    for (size_t i = 0; i < sizeof(passed) / sizeof(passed[0]); i++) {
        if (text_of(a, passed[i]) && *text_of(a, passed[i])) {
            yyjson_mut_obj_add_strcpy(doc, args, passed[i], text_of(a, passed[i]));
        }
    }
    cbm_name_project_free(&p);
    char *text = yyjson_mut_write(doc, 0, NULL);
    yyjson_mut_doc_free(doc);
    char *result = text && a->host->index ? a->host->index(a->host->server, text) : NULL;
    free(text);
    char *said = result ? cbm_mcp_result_text(result) : NULL;
    bool failed = !result || cbm_mcp_result_is_error(result);
    if (!failed) { /* the name may have been made there */
        yyjson_doc *answer = yyjson_read(said ? said : "", said ? strlen(said) : 0, 0);
        const char *name = yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(answer), "project"));
        free(a->project);
        a->project = name ? _strdup(name) : NULL;
        yyjson_doc_free(answer);
        (void)remember_project(a);
        (void)describe_state(a);
    } else {
        fail(a, CBM_EDITOR_NO_ANSWER, said);
    }
    free(said);
    free(result);
    return !failed;
}

/* ---- symbols ---- */

static void add_flags(call_t *a, yyjson_mut_val *row, uint16_t flags) {
    static const struct {
        uint16_t flag;
        const char *name;
    } names[] = {
        {CBM_SYMF_DEFINITION, "definition"}, {CBM_SYMF_FORWARD, "forward"},       {CBM_SYMF_VIA_MACRO, "macro"},
        {CBM_SYMF_REFLECTED, "reflected"},   {CBM_SYMF_DEPRECATED, "deprecated"}, {CBM_SYMF_STATIC, "static"},
        {CBM_SYMF_VIRTUAL, "virtual"},       {CBM_SYMF_TEMPLATE, "template"},     {CBM_SYMF_NON_PUBLIC, "non-public"}};
    yyjson_mut_val *list = yyjson_mut_obj_add_arr(a->doc, row, "flags");
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (flags & names[i].flag) {
            yyjson_mut_arr_add_str(a->doc, list, names[i].name);
        }
    }
}

/* `spot`: what was read from the source, or NULL. */
static void add_symbol(call_t *a, yyjson_mut_val *row, const cbm_ref_symbol_t *s, const cbm_editor_spot_t *spot) {
    yyjson_mut_obj_add_strcpy(a->doc, row, "name", s->name);
    yyjson_mut_obj_add_strcpy(a->doc, row, "scope", s->scope);
    yyjson_mut_obj_add_str(a->doc, row, "kind", cbm_sym_kind_name((cbm_sym_kind_t)s->kind));
    yyjson_mut_obj_add_strcpy(a->doc, row, "path", s->path);
    yyjson_mut_obj_add_uint(a->doc, row, "line", s->line);
    yyjson_mut_obj_add_uint(a->doc, row, "end_line", s->end_line > s->line ? s->end_line : s->line);
    add_flags(a, row, s->flags);
    if (spot) {
        yyjson_mut_obj_add_uint(a->doc, row, "column", spot->column);
        yyjson_mut_obj_add_uint(a->doc, row, "length", spot->length);
        if (spot->params) {
            yyjson_mut_obj_add_strcpy(a->doc, row, "params", spot->params);
        }
        if (spot->code) {
            yyjson_mut_obj_add_strcpy(a->doc, row, "code", spot->code);
            yyjson_mut_obj_add_uint(a->doc, row, "code_column", spot->indent + 1);
        }
    }
}

static bool may_have_parameters(uint8_t kind) {
    return kind == CBM_SYM_FUNCTION || kind == CBM_SYM_METHOD || kind == CBM_SYM_MACRO;
}

static cbm_editor_spot_t spot_for(const cbm_ref_symbol_t *s) {
    return (cbm_editor_spot_t){
        .path = s->path, .name = s->name, .line = s->line, .function = may_have_parameters(s->kind)};
}

static cbm_ref_symbol_t symbol_of(const cbm_name_hit_t *hit) {
    return (cbm_ref_symbol_t){.name = hit->name,
                              .scope = hit->scope,
                              .path = hit->path,
                              .line = hit->line,
                              .end_line = hit->end_line,
                              .flags = hit->flags,
                              .kind = hit->kind};
}

static bool list_found(call_t *a, const cbm_name_result_t *found, bool code) {
    cbm_editor_spot_t *spots = code ? calloc((size_t)found->count + 1, sizeof(*spots)) : NULL;
    for (int i = 0; spots && i < found->count; i++) {
        cbm_ref_symbol_t s = symbol_of(&found->hits[i]);
        spots[i] = spot_for(&s);
    }
    if (spots) {
        cbm_editor_read_spots(cbm_name_index_root(a->ix), spots, found->count, NULL, NULL, 0);
    }
    yyjson_mut_obj_add_uint(a->doc, a->root, "total", found->total);
    yyjson_mut_val *rows = yyjson_mut_obj_add_arr(a->doc, a->root, "symbols");
    for (int i = 0; i < found->count; i++) {
        cbm_ref_symbol_t s = symbol_of(&found->hits[i]);
        add_symbol(a, yyjson_mut_arr_add_obj(a->doc, rows), &s, spots ? &spots[i] : NULL);
    }
    cbm_editor_free_spots(spots, found->count);
    return true;
}

static const struct {
    const char *name;
    cbm_origin_t origin;
} ORIGINS[] = {{"project", CBM_ORIGIN_PROJECT},
               {"engine", CBM_ORIGIN_ENGINE},
               {"plugin", CBM_ORIGIN_PLUGIN},
               {"third_party", CBM_ORIGIN_THIRD_PARTY}};
enum { ORIGIN_COUNT = sizeof(ORIGINS) / sizeof(ORIGINS[0]) };

/* "project,plugin" as a mask; 0 = all. */
static bool take_origins(call_t *a, uint32_t *mask) {
    const char *at = text_of(a, "origins");
    *mask = 0;
    while (at && *(at += strspn(at, ", "))) {
        size_t len = strcspn(at, ", ");
        int i = 0;
        while (i < ORIGIN_COUNT && (strlen(ORIGINS[i].name) != len || strncmp(at, ORIGINS[i].name, len) != 0)) {
            i++;
        }
        if (i == ORIGIN_COUNT) {
            return fail(a, CBM_EDITOR_BAD_PARAMS, "unknown origin; use project, engine, plugin or third_party");
        }
        *mask |= ORIGINS[i].origin;
        at += len;
    }
    return true;
}

static bool answer_symbols(call_t *a) {
    enum { DEFAULT_LIMIT = 100, MOST = 1000 };
    const char *text = text_of(a, "query"), *kinds = text_of(a, "kinds"), *path = text_of(a, "path");
    char *problem = NULL;
    cbm_name_query_t query = {.text = text,
                              .path_prefix = path && *path ? path : NULL,
                              .third_party_last = true,
                              .limit = number_of(a, "limit", 1, MOST, DEFAULT_LIMIT),
                              .filters = true,
                              .no_abbreviations = !flag_of(a, "abbreviations", true)};
    if (!text) {
        return fail(a, CBM_EDITOR_BAD_PARAMS, "query is missing");
    }
    if (!take_origins(a, &query.origins)) {
        return false;
    }
    if (!cbm_names_parse_kinds(kinds, &query.kinds, &problem)) {
        fail(a, CBM_EDITOR_BAD_PARAMS, problem);
        free(problem);
        return false;
    }
    if (!open_index(a, true)) {
        return false;
    }
    cbm_name_result_t found = {0};
    if (!text[strspn(text, " \t")]) {
        return list_found(a, &found, false);
    }
    bool done = cbm_name_index_search(a->ix, &query, &found);
    if (done && !found.total) {
        cbm_name_result_free(&found); /* a type whose definition a macro hides may still be declared somewhere */
        query.include_forward = true;
        done = cbm_name_index_search(a->ix, &query, &found);
    }
    done = done ? list_found(a, &found, flag_of(a, "code", false)) : fail(a, CBM_EDITOR_NO_ANSWER, NULL);
    cbm_name_result_free(&found);
    return done;
}

/* ---- the outline of a file ---- */

static bool read_text(call_t *a, const char *root, cbm_source_t *source, char **given) {
    enum { PADDING = 32 };
    yyjson_val *text = yyjson_obj_get(a->params, "text");
    if (yyjson_is_str(text)) {
        source->len = yyjson_get_len(text);
        source->text = *given = calloc(1, source->len + PADDING);
        if (*given) {
            memcpy(*given, yyjson_get_str(text), source->len);
        }
        return *given || fail(a, CBM_EDITOR_NO_ANSWER, NULL);
    }
    bool absolute = a->path[0] == '/' || (a->path[0] && a->path[1] == ':');
    size_t size = strlen(a->path) + (root ? strlen(root) : 0) + 2;
    char *full = malloc(size);
    if (full) {
        snprintf(full, size, "%s%s%s", absolute || !root ? "" : root, absolute || !root ? "" : "/", a->path);
    }
    wchar_t *wide = full ? cbm_path_to_wide(full) : NULL;
    cbm_source_status_t status = wide ? cbm_source_read(source, wide, 0) : CBM_SOURCE_NO_MEMORY;
    free(wide);
    free(full);
    return status == CBM_SOURCE_OK || fail(a, CBM_EDITOR_NO_ANSWER, cbm_source_status_text(status));
}

static void list_outline(call_t *a, const cbm_source_t *source, const cbm_sym_sink_t *sink) {
    yyjson_mut_val *rows = yyjson_mut_obj_add_arr(a->doc, a->root, "symbols");
    size_t line_start = 0, seen = 0; /* the names stand in ascending order, mostly */
    for (uint32_t i = 0; i < sink->count; i++) {
        const cbm_symbol_t *s = &sink->items[i];
        yyjson_mut_val *row = yyjson_mut_arr_add_obj(a->doc, rows);
        size_t at = s->name_offset < source->len ? s->name_offset : source->len;
        size_t from = at >= seen ? line_start : 0;
        for (const char *end; (end = memchr(source->text + from, '\n', at - from)) != NULL;) {
            from = (size_t)(end - source->text) + 1;
        }
        line_start = from;
        seen = at;
        char scope[4096];
        (void)cbm_sym_scope(sink, (int32_t)i, "::", scope, sizeof(scope));
        yyjson_mut_obj_add_strncpy(a->doc, row, "name", s->name, s->name_len);
        yyjson_mut_obj_add_strcpy(a->doc, row, "scope", scope);
        yyjson_mut_obj_add_str(a->doc, row, "kind", cbm_sym_kind_name((cbm_sym_kind_t)s->kind));
        yyjson_mut_obj_add_uint(a->doc, row, "line", s->line);
        yyjson_mut_obj_add_uint(a->doc, row, "end_line", s->end_line > s->line ? s->end_line : s->line);
        yyjson_mut_obj_add_uint(a->doc, row, "column", cbm_text_units(source->text + from, at - from) + 1);
        yyjson_mut_obj_add_uint(a->doc, row, "length", cbm_text_units(s->name, s->name_len));
        add_flags(a, row, s->flags);
        yyjson_mut_obj_add_int(a->doc, row, "parent", s->parent);
        char *params = may_have_parameters(s->kind) && !(s->flags & CBM_SYMF_VIA_MACRO)
                           ? cbm_text_parameters(source->text, source->len, at)
                           : NULL;
        if (params) {
            yyjson_mut_obj_add_strcpy(a->doc, row, "params", params);
        }
        free(params);
    }
}

static bool answer_outline(call_t *a) {
    cbm_name_project_t p = {0};
    if (take_project(a)) {
        (void)cbm_name_project_load(a->project, &p);
    }
    const char *path = text_of(a, "path");
    a->path = path && *path ? relative_path(path, p.root) : NULL;
    cbm_source_t source = {0};
    char *given = NULL;
    bool done = a->path ? read_text(a, p.root, &source, &given) : fail(a, CBM_EDITOR_BAD_PARAMS, "path is missing");
    const cbm_lang_module_t *lang = done ? cbm_source_lang(a->path, &source) : NULL;
    cbm_sym_sink_t sink;
    cbm_sym_sink_init(&sink);
    if (done) {
        yyjson_mut_obj_add_strcpy(a->doc, a->root, "path", a->path);
        if (lang && !cbm_source_scan(lang, a->path, &source, &sink)) {
            done = fail(a, CBM_EDITOR_NO_ANSWER, "the scanner broke down on this file");
        } else {
            list_outline(a, &source, &sink);
        }
    }
    cbm_sym_sink_free(&sink);
    free(given);
    free(source.memory);
    cbm_name_project_free(&p);
    return done;
}

/* ---- files ---- */

static bool use_files(call_t *a) {
    if (!open_index(a, true)) {
        return false;
    }
    const cbm_name_project_t *p = cbm_name_cache_project(a->host->names);
    a->editor->files = a->editor->files ? a->editor->files : cbm_editor_files_new();
    return cbm_editor_files_use(a->editor->files, a->ix, cbm_name_cache_version(a->host->names), p->uproject_used,
                                p->third_party, cbm_index_files_changed(a->host->updates, a->project)) ||
           fail(a, CBM_EDITOR_NO_ANSWER, NULL);
}

static void list_files(call_t *a, cbm_editor_file_list_t *found) {
    yyjson_mut_val *rows = yyjson_mut_obj_add_arr(a->doc, a->root, "files");
    for (int i = 0; i < found->count; i++) {
        uint32_t flags = found->items[i].flags;
        yyjson_mut_val *row = yyjson_mut_arr_add_obj(a->doc, rows);
        yyjson_mut_obj_add_strcpy(a->doc, row, "path", found->items[i].path);
        for (int k = 0; k < ORIGIN_COUNT; k++) {
            if (ORIGINS[k].origin == cbm_origin_of(flags)) {
                yyjson_mut_obj_add_str(a->doc, row, "origin", ORIGINS[k].name);
            }
        }
    }
    free(found->items);
}

static bool answer_files(call_t *a) {
    enum { DEFAULT_LIMIT = 100, MOST = 1000, MOST_OPEN = 500 };
    cbm_editor_file_list_t found;
    char *open[MOST_OPEN];
    cbm_editor_files_query_t query = {.text = text_of(a, "query"),
                                      .limit = number_of(a, "limit", 1, MOST, DEFAULT_LIMIT),
                                      .no_abbreviations = !flag_of(a, "abbreviations", true),
                                      .open = (const char *const *)open};
    if (!take_origins(a, &query.origins) || !use_files(a)) {
        return false;
    }
    size_t i, max;
    yyjson_val *path;
    yyjson_arr_foreach(yyjson_obj_get(a->params, "open"), i, max, path) {
        char *copy = yyjson_is_str(path) && query.open_count < MOST_OPEN
                         ? relative_path(yyjson_get_str(path), cbm_name_index_root(a->ix))
                         : NULL;
        if (copy) {
            open[query.open_count++] = copy;
        }
    }
    bool done = cbm_editor_files_find(a->editor->files, &query, &found);
    while (query.open_count) {
        free(open[--query.open_count]);
    }
    if (!done) {
        return fail(a, CBM_EDITOR_NO_ANSWER, NULL);
    }
    yyjson_mut_obj_add_uint(a->doc, a->root, "total", found.total);
    if (cbm_editor_files_partial(a->editor->files)) {
        yyjson_mut_obj_add_bool(a->doc, a->root, "partial", true);
    }
    list_files(a, &found);
    return true;
}

static bool answer_counterpart(call_t *a) {
    cbm_editor_file_list_t found;
    if (!use_files(a) || !take_path(a)) {
        return false;
    }
    if (!cbm_editor_files_counterpart(a->editor->files, a->path, &found)) {
        return fail(a, CBM_EDITOR_NO_ANSWER, NULL);
    }
    list_files(a, &found);
    return true;
}

/* ---- what a name means ---- */

static const char *certainty_of(bool likely) {
    return likely ? "likely" : "exact";
}

static void add_go(call_t *a, const char *path, uint32_t line, uint32_t column) {
    yyjson_mut_val *go = yyjson_mut_obj_add_obj(a->doc, a->root, "go");
    yyjson_mut_obj_add_strcpy(a->doc, go, "path", path);
    yyjson_mut_obj_add_uint(a->doc, go, "line", line);
    yyjson_mut_obj_add_uint(a->doc, go, "column", column);
}

/* The only one of the declarations [from, to) that is not where the question comes from, and better
 * than all others by its rank; -1 if there is none. */
static int only_one(const cbm_ref_meaning_t *m, int from, int to) {
    int best = -1;
    bool several = false;
    for (int i = from; i < to; i++) {
        if (m->declarations[i].here) {
            continue;
        }
        if (best < 0 || m->declarations[i].rank < m->declarations[best].rank) {
            best = i;
            several = false;
        } else {
            several |= m->declarations[i].rank == m->declarations[best].rank;
        }
    }
    return several ? -1 : best;
}

static void add_declarations(call_t *a, const cbm_ref_meaning_t *m, const cbm_editor_spot_t *spots) {
    int definitions = 0;
    bool at_definition = false;
    while (definitions < m->declaration_count && m->declarations[definitions].defines) {
        at_definition |= m->declarations[definitions++].here;
    }
    for (int part = 0; part < 2; part++) {
        int from = part ? definitions : 0, to = part ? m->declaration_count : definitions;
        yyjson_mut_val *rows = yyjson_mut_obj_add_arr(a->doc, a->root, part ? "declarations" : "definitions");
        for (int i = from; i < to; i++) {
            yyjson_mut_val *row = yyjson_mut_arr_add_obj(a->doc, rows);
            add_symbol(a, row, &m->declarations[i].symbol, spots ? &spots[i] : NULL);
            if (m->declarations[i].here) {
                yyjson_mut_obj_add_bool(a->doc, row, "here", true);
            }
        }
    }
    bool declarations = m->declaration_count > definitions;
    bool to_declaration = at_definition ? declarations : !definitions;
    int go = to_declaration ? only_one(m, definitions, m->declaration_count) : only_one(m, 0, definitions);
    if (go >= 0) {
        add_go(a, m->declarations[go].symbol.path, m->declarations[go].symbol.line, spots ? spots[go].column : 0);
    }
}

static void add_meant_symbol(call_t *a, const cbm_ref_meaning_t *m, const char *text, size_t len) {
    int count = m->declaration_count;
    cbm_editor_spot_t *spots = calloc((size_t)count + 1, sizeof(*spots));
    for (int i = 0; spots && i < count; i++) {
        spots[i] = spot_for(&m->declarations[i].symbol);
    }
    if (spots) {
        cbm_editor_read_spots(cbm_name_index_root(a->ix), spots, count, text ? a->path : NULL, text, len);
    }
    yyjson_mut_obj_add_str(a->doc, a->root, "certainty", certainty_of(m->likely));
    add_symbol(a, yyjson_mut_obj_add_obj(a->doc, a->root, "symbol"), m->symbol, NULL);
    if (m->constructor) {
        add_symbol(a, yyjson_mut_obj_add_obj(a->doc, a->root, "constructor"), m->constructor, NULL);
    }
    add_declarations(a, m, spots);
    cbm_editor_free_spots(spots, count);
}

/* `go`: also where to jump if they all are one symbol. */
static bool add_candidates(call_t *a, const char *word, bool go) {
    enum { MOST = 50 };
    cbm_symbol_list_t list;
    if (!cbm_symbol_lookup(a->ix, word, 0, MOST, &list)) {
        return fail(a, CBM_EDITOR_NO_ANSWER, NULL);
    }
    cbm_editor_spot_t *spots = calloc((size_t)list.count + 1, sizeof(*spots));
    int definitions = 0, definition = 0;
    bool same = true;
    for (int i = 0; spots && i < list.count; i++) {
        const cbm_ref_symbol_t *s = &list.items[i];
        spots[i] = spot_for(s);
        same &= strcmp(s->scope, list.items[0].scope) == 0 &&
                (s->kind == list.items[0].kind ||
                 (cbm_is_function_kind(s->kind) && cbm_is_function_kind(list.items[0].kind)));
        definition = s->flags & CBM_SYMF_DEFINITION ? i : definition;
        definitions += (s->flags & CBM_SYMF_DEFINITION) != 0;
    }
    if (spots) {
        cbm_editor_read_spots(cbm_name_index_root(a->ix), spots, list.count, NULL, NULL, 0);
    }
    yyjson_mut_val *rows = yyjson_mut_obj_add_arr(a->doc, a->root, "candidates");
    for (int i = 0; i < list.count; i++) {
        add_symbol(a, yyjson_mut_arr_add_obj(a->doc, rows), &list.items[i], spots ? &spots[i] : NULL);
    }
    if (go && spots && list.count == list.total && (list.count == 1 || (list.count && same && definitions == 1))) {
        add_go(a, list.items[definition].path, list.items[definition].line, spots[definition].column);
    }
    cbm_editor_free_spots(spots, list.count);
    cbm_symbol_list_free(&list);
    return true;
}

static void add_meaning(call_t *a, const cbm_ref_meaning_t *m) {
    static const char *const names[] = {"nothing", "symbol", "local", "file", "unknown"};
    if (*m->word) {
        yyjson_mut_obj_add_strcpy(a->doc, a->root, "word", m->word);
        yyjson_mut_obj_add_uint(a->doc, a->root, "line", m->spot.line);
        yyjson_mut_obj_add_uint(a->doc, a->root, "column", m->spot.column);
        yyjson_mut_obj_add_uint(a->doc, a->root, "length", m->spot.length);
    }
    yyjson_mut_obj_add_str(a->doc, a->root, "means", names[m->means]);
    if (m->why) {
        yyjson_mut_obj_add_strcpy(a->doc, a->root, "why", m->why);
    }
}

/* A file outside of the index: the word alone is known. */
static bool answer_by_word(call_t *a, const char *why) {
    cbm_source_t source = {0};
    char *given = NULL;
    const char *root = cbm_name_index_root(a->ix), *name = text_of(a, "name");
    uint32_t line = (uint32_t)number_of(a, "line", 0, INT32_MAX, 0),
             column = (uint32_t)number_of(a, "column", 0, INT32_MAX, 0);
    if (!read_text(a, root, &source, &given)) {
        return false;
    }
    size_t start = cbm_text_line(source.text, source.len, line);
    size_t len = cbm_text_line_length(source.text, source.len, start), at, end;
    const char *text = source.text + start;
    at = column ? cbm_text_bytes(text, len, column - 1) : name ? cbm_text_find(text, len, 0, name) : len;
    at -= (at >= len || !cbm_text_is_word(text[at])) && at && cbm_text_is_word(text[at - 1]);
    for (end = at; end < len && cbm_text_is_word(text[end]); end++) {}
    while (at && end > at && cbm_text_is_word(text[at - 1])) {
        at--;
    }
    char *word = calloc(1, end - at + 1);
    if (word) {
        memcpy(word, text + at, end - at);
    }
    bool named = word && *word && !(word[0] >= '0' && word[0] <= '9');
    cbm_ref_meaning_t m = {
        .means = named ? CBM_MEANS_UNKNOWN : CBM_MEANS_NOTHING,
        .word = word ? word : "",
        .why = named ? why : NULL,
        .spot = {.line = line, .column = cbm_text_units(text, at) + 1, .length = cbm_text_units(text + at, end - at)}};
    add_meaning(a, &m);
    bool done = !named || add_candidates(a, word, true);
    free(word);
    free(given);
    free(source.memory);
    return done;
}

/* Finds out what is meant. False: the answer is complete, or there is an error. */
static bool find_meaning(call_t *a, cbm_refs_t **refs, cbm_ref_meaning_t *m) {
    const char *why = NULL, *name = text_of(a, "name");
    yyjson_val *text = yyjson_obj_get(a->params, "text");
    if (!open_index(a, true) || !take_path(a)) {
        return false;
    }
    cbm_ref_place_t place = {.path = a->path,
                             .text = yyjson_get_str(text),
                             .len = yyjson_get_len(text),
                             .line = (uint32_t)number_of(a, "line", 0, INT32_MAX, 0),
                             .column = (uint32_t)number_of(a, "column", 0, INT32_MAX, 0),
                             .name = name,
                             .types = flag_of(a, "types", false)};
    if (!place.line || (!place.column && (!name || !*name))) {
        return fail(a, CBM_EDITOR_BAD_PARAMS, "line and column, or line and name, are needed");
    }
    *refs = cbm_name_cache_refs(a->host->names, a->project, &why);
    if (!*refs) {
        return fail(a, CBM_EDITOR_NO_INDEX, why ? why : "the index is damaged");
    }
    if (!cbm_refs_meaning(*refs, &place, m, &why)) {
        if (why) {
            (void)answer_by_word(a, why);
            return false;
        }
        cbm_name_cache_close_refs(a->host->names);
        return fail(a, CBM_EDITOR_NO_ANSWER, "some source broke the resolver; asking again starts it anew");
    }
    return true;
}

static void add_classes(call_t *a, const char *key, const cbm_ref_symbol_t *classes, int count) {
    yyjson_mut_val *rows = count ? yyjson_mut_obj_add_arr(a->doc, a->root, key) : NULL;
    cbm_editor_spot_t *spots = calloc((size_t)count + 1, sizeof(*spots));
    for (int i = 0; spots && i < count; i++) {
        spots[i] = spot_for(&classes[i]);
    }
    if (spots) {
        cbm_editor_read_spots(cbm_name_index_root(a->ix), spots, count, NULL, NULL, 0);
    }
    for (int i = 0; i < count; i++) {
        add_symbol(a, yyjson_mut_arr_add_obj(a->doc, rows), &classes[i], spots ? &spots[i] : NULL);
    }
    cbm_editor_free_spots(spots, count);
}

static void show_meaning(call_t *a, const cbm_ref_meaning_t *m) {
    yyjson_val *text = yyjson_obj_get(a->params, "text");
    add_meaning(a, m);
    add_classes(a, "types", m->types, m->type_count);
    add_classes(a, "bases", m->bases, m->base_count);
    if (m->means == CBM_MEANS_SYMBOL) {
        add_meant_symbol(a, m, yyjson_get_str(text), yyjson_get_len(text));
        if (m->likely) {
            (void)add_candidates(a, m->word, false);
        }
    } else if (m->means == CBM_MEANS_LOCAL) {
        add_go(a, a->path, m->spots[0].line, m->spots[0].column);
    } else if (m->means == CBM_MEANS_FILE && m->file) {
        yyjson_mut_obj_add_strcpy(a->doc, a->root, "file", m->file);
        add_go(a, m->file, 1, 1);
    } else if (m->means == CBM_MEANS_UNKNOWN) {
        (void)add_candidates(a, m->word, true);
    }
}

static bool answer_goto(call_t *a) {
    cbm_refs_t *refs;
    cbm_ref_meaning_t m;
    if (find_meaning(a, &refs, &m)) {
        show_meaning(a, &m);
        cbm_ref_meaning_free(&m);
    }
    return !a->error->code;
}

/* ---- references ---- */

typedef bool (*question_t)(cbm_refs_t *, const cbm_ref_query_t *, cbm_ref_result_t *);

static void add_local_places(call_t *a, const cbm_ref_meaning_t *m) {
    yyjson_mut_obj_add_str(a->doc, a->root, "relation", "uses");
    yyjson_mut_obj_add_int(a->doc, a->root, "total", m->spot_count);
    yyjson_mut_obj_add_int(a->doc, a->root, "exact", m->spot_count);
    yyjson_mut_val *rows = yyjson_mut_obj_add_arr(a->doc, a->root, "places");
    for (int i = 0; i < m->spot_count; i++) {
        const cbm_ref_spot_t *s = &m->spots[i];
        yyjson_mut_val *row = yyjson_mut_arr_add_obj(a->doc, rows);
        yyjson_mut_obj_add_strcpy(a->doc, row, "path", a->path);
        yyjson_mut_obj_add_uint(a->doc, row, "line", s->line);
        yyjson_mut_obj_add_uint(a->doc, row, "column", s->column);
        yyjson_mut_obj_add_uint(a->doc, row, "length", s->length);
        yyjson_mut_obj_add_str(a->doc, row, "use", "value");
        yyjson_mut_obj_add_str(a->doc, row, "certainty", "exact");
        if (s->written) {
            yyjson_mut_obj_add_bool(a->doc, row, "write", true);
        }
        yyjson_mut_obj_add_strcpy(a->doc, row, "code", s->text);
        yyjson_mut_obj_add_uint(a->doc, row, "code_column", s->indent + 1);
    }
}

static void add_full_name(call_t *a, yyjson_mut_val *row, const char *key, const cbm_ref_symbol_t *symbol) {
    char *name = symbol ? cbm_symbol_full_name(symbol) : NULL;
    if (name) {
        yyjson_mut_obj_add_strcpy(a->doc, row, key, name);
    }
    free(name);
}

static void add_places(call_t *a, const cbm_ref_result_t *found, bool callees) {
    yyjson_mut_val *rows = yyjson_mut_obj_add_arr(a->doc, a->root, "places");
    for (int i = 0; i < found->count; i++) {
        const cbm_ref_hit_t *hit = &found->hits[i];
        yyjson_mut_val *row = yyjson_mut_arr_add_obj(a->doc, rows);
        yyjson_mut_obj_add_strcpy(a->doc, row, "path", hit->path);
        yyjson_mut_obj_add_uint(a->doc, row, "line", hit->line);
        if (hit->text) {
            yyjson_mut_obj_add_uint(a->doc, row, "column", hit->column_utf16);
            yyjson_mut_obj_add_uint(a->doc, row, "length", hit->length_utf16);
            yyjson_mut_obj_add_strcpy(a->doc, row, "code", hit->text);
            yyjson_mut_obj_add_uint(a->doc, row, "code_column", hit->indent + 1);
        }
        add_full_name(a, row, "in", hit->around);
        yyjson_mut_obj_add_str(a->doc, row, "use", cbm_ref_use_name((cbm_ref_use_t)hit->use));
        yyjson_mut_obj_add_str(a->doc, row, "certainty",
                               hit->certainty == CBM_REF_UNRESOLVED     ? "unresolved"
                               : hit->likely                            ? "likely"
                               : hit->certainty == CBM_REF_THROUGH_BASE ? "through_base"
                                                                        : "exact");
        if (hit->written) {
            yyjson_mut_obj_add_bool(a->doc, row, "write", true);
        }
        if (hit->reason) {
            yyjson_mut_obj_add_strcpy(a->doc, row, "reason", hit->reason);
        }
        if (hit->to && (callees || hit->use == CBM_REF_OVERRIDE)) {
            add_symbol(a, yyjson_mut_obj_add_obj(a->doc, row, "to"), hit->to, NULL);
        }
    }
}

static void add_overrides(call_t *a, cbm_refs_t *refs, const cbm_ref_query_t *asked) {
    cbm_ref_query_t query = {
        .symbol = asked->symbol, .cancelled = asked->cancelled, .time_limit_ms = TIME_LIMIT_MS / 4};
    cbm_ref_result_t found;
    if (cbm_refs_overriders(refs, &query, &found)) {
        yyjson_mut_obj_add_uint(a->doc, a->root, "overrides", found.total);
        cbm_ref_result_free(&found);
    }
}

static void add_number(call_t *a, yyjson_mut_val *to, const char *key, uint64_t n) {
    if (n) {
        yyjson_mut_obj_add_uint(a->doc, to, key, n);
    }
}

/* What the numbers leave out: see find_references in the README. */
static void add_left_out(call_t *a, const cbm_ref_result_t *found) {
    add_number(a, a->root, "only_as_text", found->in_text);
    add_number(a, a->root, "not_counted", found->unlikely);
    add_number(a, a->root, "other_uses", found->left_out);
    uint64_t parts = found->own + found->in_text + found->annotation + found->local + found->made;
    if (found->other > found->own + found->in_text) {
        yyjson_mut_val *others = yyjson_mut_obj_add_obj(a->doc, a->root, "not_it");
        add_number(a, others, "symbols", found->other - parts);
        add_number(a, others, "annotations", found->annotation);
        add_number(a, others, "locals", found->local);
        add_number(a, others, "made", found->made);
    }
    if (found->reasons) {
        yyjson_mut_val *rows = yyjson_mut_obj_add_arr(a->doc, a->root, "reasons");
        for (int i = 0; i < found->reason_count; i++) {
            yyjson_mut_val *row = yyjson_mut_arr_add_obj(a->doc, rows);
            yyjson_mut_obj_add_strcpy(a->doc, row, "reason", found->reasons[i].text);
            yyjson_mut_obj_add_uint(a->doc, row, "places", found->reasons[i].places);
        }
    }
}

static bool ask_places(call_t *a, cbm_refs_t *refs, const cbm_ref_meaning_t *m, const char *relation) {
    static const struct {
        const char *name;
        question_t ask;
    } questions[] = {
        {"uses", cbm_refs_uses},       {"writes", cbm_refs_uses},          {"callers", cbm_refs_callers},
        {"callees", cbm_refs_callees}, {"overrides", cbm_refs_overriders}, {"overridden", cbm_refs_overridden}};
    enum { WRITES = 1, CALLEES = 3, COUNT = 6, DEFAULT_LIMIT = 1000, MOST = 10000 };
    int which = 0;
    while (which < COUNT && strcmp(questions[which].name, relation) != 0) {
        which++;
    }
    if (which == COUNT) {
        return fail(a, CBM_EDITOR_BAD_PARAMS,
                    "relation must be uses, writes, callers, callees, overrides or overridden");
    }
    const char *below = text_of(a, "below");
    cbm_ref_query_t query = {.symbol = &m->id,
                             .path_prefix = below && *below ? below : NULL,
                             .source = flag_of(a, "code", true),
                             .offset = number_of(a, "offset", 0, INT32_MAX / 2, 0),
                             .limit = number_of(a, "limit", 1, MOST, DEFAULT_LIMIT),
                             .time_limit_ms = TIME_LIMIT_MS,
                             .cancelled = (const volatile long *)(const void *)a->host->cancelled,
                             .writes = which == WRITES,
                             .likely_last = true};
    cbm_ref_result_t found;
    if (!questions[which].ask(refs, &query, &found)) {
        cbm_name_cache_close_refs(a->host->names);
        return fail(a, CBM_EDITOR_NO_ANSWER,
                    "out of memory, or some source broke the resolver; asking again starts it anew");
    }
    const uint64_t *n = found.by_certainty;
    uint64_t resolved = found.total - n[CBM_REF_UNRESOLVED];
    add_symbol(a, yyjson_mut_obj_add_obj(a->doc, a->root, "symbol"), m->symbol, NULL);
    yyjson_mut_obj_add_str(a->doc, a->root, "relation", questions[which].name);
    yyjson_mut_obj_add_uint(a->doc, a->root, "total", found.total);
    yyjson_mut_obj_add_uint(a->doc, a->root, "exact", n[CBM_REF_EXACT] - (found.likely - found.likely_through_base));
    yyjson_mut_obj_add_uint(a->doc, a->root, "through_base", n[CBM_REF_THROUGH_BASE] - found.likely_through_base);
    yyjson_mut_obj_add_uint(a->doc, a->root, "likely", found.likely);
    yyjson_mut_obj_add_uint(a->doc, a->root, "unresolved", found.total - resolved);
    yyjson_mut_obj_add_uint(a->doc, a->root, "declarations", found.own);
    if (found.target_count && found.targets[0].is_virtual && which < CALLEES) {
        add_overrides(a, refs, &query);
    }
    if (which < CALLEES) {
        add_left_out(a, &found);
    }
    uint64_t end = (uint64_t)query.offset + (uint64_t)found.count;
    if (found.count && end < found.total) {
        yyjson_mut_obj_add_uint(a->doc, a->root, "next_offset", end);
    }
    char version[32];
    snprintf(version, sizeof(version), "%llx", (unsigned long long)cbm_name_cache_version(a->host->names));
    yyjson_mut_obj_add_strcpy(a->doc, a->root, "version", version);
    if (found.incomplete) {
        yyjson_mut_obj_add_strcpy(a->doc, a->root, "incomplete", found.incomplete_reason);
    }
    add_places(a, &found, which == CALLEES);
    cbm_ref_result_free(&found);
    return true;
}

static bool answer_references(call_t *a) {
    cbm_refs_t *refs;
    cbm_ref_meaning_t m;
    const char *relation = text_of(a, "relation");
    relation = relation && *relation ? relation : "uses";
    if (find_meaning(a, &refs, &m)) {
        bool indexed = m.id.symbol != UINT32_MAX || m.id.made != UINT32_MAX;
        if (m.means == CBM_MEANS_SYMBOL && indexed) {
            (void)ask_places(a, refs, &m, relation);
        } else if (m.means == CBM_MEANS_LOCAL && strcmp(relation, "uses") == 0) {
            add_meaning(a, &m);
            add_local_places(a, &m);
        } else {
            show_meaning(a, &m);
        }
        cbm_ref_meaning_free(&m);
        cbm_name_cache_trim(a->host->names);
    }
    return !a->error->code;
}

/* ---- public ---- */

cbm_editor_t *cbm_editor_new(void) {
    return calloc(1, sizeof(cbm_editor_t));
}

void cbm_editor_free(cbm_editor_t *editor) {
    if (editor) {
        cbm_editor_files_free(editor->files);
        free(editor->project);
        free(editor);
    }
}

char *cbm_editor_answer(cbm_editor_t *editor, const cbm_editor_host_t *host, const char *method, const char *params,
                        cbm_editor_error_t *error) {
    static const struct {
        const char *name;
        bool (*answer)(call_t *a);
    } methods[] = {{"editor/open", answer_open},
                   {"editor/state", answer_state},
                   {"editor/index", answer_index},
                   {"editor/files", answer_files},
                   {"editor/symbols", answer_symbols},
                   {"editor/outline", answer_outline},
                   {"editor/counterpart", answer_counterpart},
                   {"editor/goto", answer_goto},
                   {"editor/references", answer_references}};
    *error = (cbm_editor_error_t){0};
    for (size_t i = 0; editor && i < sizeof(methods) / sizeof(methods[0]); i++) {
        if (strcmp(method, methods[i].name) != 0) {
            continue;
        }
        call_t a = {.editor = editor, .host = host, .error = error};
        a.in = yyjson_read(params ? params : "{}", params ? strlen(params) : 2, 0);
        a.params = yyjson_doc_get_root(a.in);
        a.doc = yyjson_mut_doc_new(NULL);
        a.root = yyjson_mut_obj(a.doc);
        yyjson_mut_doc_set_root(a.doc, a.root);
        char *json = methods[i].answer(&a) ? cbm_mcp_doc_to_str(a.doc) : NULL;
        if (!json) {
            fail(&a, CBM_EDITOR_NO_ANSWER, NULL);
        }
        yyjson_mut_doc_free(a.doc);
        yyjson_doc_free(a.in);
        free(a.project);
        free(a.path);
        return json;
    }
    return NULL;
}
