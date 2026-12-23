/* find_references: the question and the order of its parts, see mcp_refs.h. */
#include "mcp/mcp_refs.h"

#include "foundation/compat.h"
#include "mcp/mcp_internal.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

/* The words agents try, the proper one first. */
static const char *const RELATIONS[R_COUNT][5] = {
    {"uses", "references", "usages"},
    {"callers", "called_by", "inbound", "calls_to"},
    {"callees", "calls", "outbound", "calls_from"},
    {"overrides", "overriders", "implementations", "derived"},
    {"overridden", "overrides_of", "base"},
};

enum {
    DEFAULT_LIMIT = 100,
    MAX_LIMIT = 1000,
    MAX_DEPTH = 3,
    TIME_LIMIT_MS = 60000, /* without a deadline of the caller */
    WHOLE = 500,           /* an answer of so many places is asked for at once */
};

bool cbm_ask_fail(ask_t *a, const char *format, ...) {
    char text[2048];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    if (!a->error) {
        a->error = _strdup(text);
    }
    return false;
}

void cbm_put(cbm_sb_t *sb, const char *format, ...) {
    char text[512];
    va_list args;
    va_start(args, format);
    int len = vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    cbm_sb_append_n(sb, text, len < 0 ? 0 : len < (int)sizeof(text) ? (size_t)len : sizeof(text) - 1);
}

/* ---- asking ---- */

int cbm_ask_time_left(const ask_t *a) {
    ULONGLONG now = GetTickCount64();
    return now < a->deadline ? (int)(a->deadline - now) : 0;
}

bool cbm_ask_cancelled(const ask_t *a) {
    return a->request->cancelled && atomic_load(a->request->cancelled);
}

bool cbm_ask(ask_t *a, relation_t relation, int depth, const cbm_ref_query_t *query, cbm_ref_result_t *out) {
    static bool (*const functions[R_COUNT])(cbm_refs_t *, const cbm_ref_query_t *, cbm_ref_result_t *) = {
        cbm_refs_uses, cbm_refs_callers, cbm_refs_callees, cbm_refs_overriders, cbm_refs_overridden};
    cbm_ref_query_t now = *query;
    now.time_limit_ms = cbm_ask_time_left(a);
    if (cbm_ask_cancelled(a) || !now.time_limit_ms) {
        return cbm_ask_fail(a, cbm_ask_cancelled(a)
                                   ? "cancelled"
                                   : "the time for one call is over: the index had to be brought up to date first, or "
                                     "the question is too wide. Ask again, or with path=<folder> or a full name.");
    }
    bool done = a->refs && (depth > 1 ? cbm_refs_chain(a->refs, &now, depth, relation == R_CALLEES, out)
                                      : functions[relation](a->refs, &now, out));
    if (!done) {
        cbm_name_cache_close_refs(a->request->cache);
        a->refs = NULL;
        cbm_ask_fail(
            a, "the question could not be answered: out of memory, or some source broke the resolver. Asking again "
               "starts it anew.");
    }
    return done;
}

bool cbm_ask_targets(ask_t *a, cbm_ref_result_t *out) {
    return (a->refs && cbm_refs_targets(a->refs, &a->query, out)) || cbm_ask_fail(a, "out of memory");
}

/* ---- the answer ---- */

/* Does the question make sense for this kind of symbol? */
static bool check_relation(ask_t *a) {
    cbm_ref_result_t found;
    if (!cbm_ask_targets(a, &found)) {
        return false;
    }
    uint8_t kind = 0;
    for (int i = 0; i < found.target_count; i++) {
        if (found.target_count == 1 || i + 1 == a->query.only_target) {
            kind = found.targets[i].symbol.kind;
        }
    }
    bool one = kind != 0;
    cbm_ref_result_free(&found);
    if (!one) {
        return cbm_ask_fail(a, "the symbol got lost");
    }
    bool function = cbm_is_function_kind(kind) || kind == CBM_SYM_TEST;
    if (a->relation == R_CALLERS && !function && kind != CBM_SYM_MACRO && kind != CBM_SYM_CLASS &&
        kind != CBM_SYM_STRUCT) {
        a->relation = R_USES; /* nobody calls a field: its users are meant */
        a->depth = 1;
    }
    if (a->writes && kind != CBM_SYM_FIELD && kind != CBM_SYM_VARIABLE && kind != CBM_SYM_PROPERTY) {
        return cbm_ask_fail(a, "relation=writes asks about a field or variable, but %s is a %s", a->name,
                            cbm_sym_kind_name((cbm_sym_kind_t)kind));
    }
    return function || a->relation < R_CALLEES ||
           cbm_ask_fail(a, "relation=%s asks about a function, but %s is a %s. Its uses: relation=uses.",
                        RELATIONS[a->relation][0], a->name, cbm_sym_kind_name((cbm_sym_kind_t)kind));
}

static bool list_places(ask_t *a, const cbm_ref_result_t *answer) {
    if (a->json) {
        cbm_refs_json(a, "places", answer);
        return true;
    }
    if (a->depth == 1) {
        a->relation == R_CALLEES ? cbm_refs_list_callees(a, answer) : cbm_refs_list_uses(a, answer);
        return true;
    }
    if (answer->total == (uint64_t)answer->count) {
        cbm_refs_list_chain(a, answer, answer);
        return true;
    }
    cbm_ref_query_t query = a->query; /* again, for the names of the functions on the other pages */
    query.offset = 0;
    query.limit = INT32_MAX;
    query.source = false;
    cbm_ref_result_t all;
    if (!cbm_ask(a, a->relation, a->depth, &query, &all)) {
        return false;
    }
    cbm_refs_list_chain(a, answer, &all);
    cbm_ref_result_free(&all);
    return true;
}

/* The part of `found` that the page shows. In an answer that is here as a whole the certain places come first; of a
 * longer one that only holds for each page. */
static void cut_page(const ask_t *a, cbm_ref_result_t *found, bool whole, uint64_t listed) {
    cbm_ref_hit_t *hits = (cbm_ref_hit_t *)found->hits;
    uint64_t here = (uint64_t)found->count < listed ? (uint64_t)found->count : listed;
    uint64_t from = !whole ? 0 : (uint64_t)a->offset < here ? (uint64_t)a->offset : here;
    int count = (int)(here - from < (uint64_t)a->limit ? here - from : (uint64_t)a->limit);
    if (listed <= (uint64_t)found->count) {
        cbm_refs_sort_page(hits, (int)here);
    }
    if (a->depth == 1) {
        cbm_refs_sort_page(hits + from, count);
    }
    found->hits = hits + from;
    found->count = count;
}

static bool answer_target(ask_t *a) {
    cbm_ref_result_t found;
    if (!check_relation(a)) {
        return false;
    }
    /* Unresolved places are the last ones. They are only listed on request, and then they alone. */
    bool splits = a->depth == 1 && (a->relation == R_USES || a->relation == R_CALLERS);
    uint64_t skipped = 0;
    if (splits && a->unresolved) {
        if (!cbm_ask(a, a->relation, 1, &a->query, &found)) {
            return false;
        }
        skipped = found.total - found.by_certainty[CBM_REF_UNRESOLVED];
        cbm_ref_result_free(&found);
    }
    cbm_ref_query_t query = a->query;
    query.offset = (int)skipped + a->offset;
    query.limit = a->limit;
    query.source = a->code;
    query.no_unresolved = splits && !a->unresolved;
    /* Most answers are short: with all hits at once the reasons need no second question. */
    bool whole = query.no_unresolved && a->offset < WHOLE && !a->code;
    if (whole) {
        query.no_unresolved = false;
        query.offset = 0;
        query.limit = a->offset + a->limit > WHOLE ? a->offset + a->limit : WHOLE;
    }
    if (!cbm_ask(a, a->relation, a->depth, &query, &found)) {
        return false;
    }
    if (!found.total && (!cbm_ask_time_left(a) || cbm_ask_cancelled(a))) { /* "none" would be taken for an answer */
        cbm_ref_result_free(&found);
        return cbm_ask_fail(a, "the time for one call was over before anything was found: ask with path=<folder>");
    }
    cbm_refs_add_target(a, &found);
    if (!a->offset && (a->chosen || found.targets[0].declarations > 1)) {
        cbm_refs_remember_choice(a);
    }
    yyjson_mut_obj_add_str(a->doc, a->root, "relation", a->writes ? "writes" : RELATIONS[a->relation][0]);
    cbm_refs_add_text(a, "below", a->query.path_prefix);
    cbm_refs_add_totals(a, &found);
    cbm_refs_add_blind_spots(a, &found);
    uint64_t listed = found.total - skipped;
    if (splits && !a->unresolved) {
        listed -= found.by_certainty[CBM_REF_UNRESOLVED];
    }
    if (splits) {
        cut_page(a, &found, whole, listed);
    }
    cbm_refs_add_page(a, found.count, listed);
    bool done = list_places(a, &found);
    cbm_ref_result_free(&found);
    return done;
}

/* ---- the call ---- */

static bool parse_relation(ask_t *a, const char *text) {
    if (text && (_stricmp(text, "writes") == 0 || _stricmp(text, "assignments") == 0)) {
        a->writes = a->query.writes = true;
        return true;
    }
    for (int i = 0; text && *text && i < R_COUNT; i++) {
        for (int k = 0; k < 5 && RELATIONS[i][k]; k++) {
            if (_stricmp(text, RELATIONS[i][k]) == 0) {
                a->relation = (relation_t)i;
                return true;
            }
        }
    }
    return !text || !*text ||
           cbm_ask_fail(a, "relation must be uses, writes, callers, callees, overrides or overridden, not '%s'", text);
}

static bool ask_begin(ask_t *a, const cbm_code_request_t *request) {
    const char *why = NULL;
    const char *args = request->args;
    *a = (ask_t){.request = request};
    a->deadline = request->deadline ? request->deadline : GetTickCount64() + TIME_LIMIT_MS;
    cbm_sb_init(&a->list);
    a->name = cbm_mcp_get_string_arg(args, "name");
    if (!a->name || !a->name[strspn(a->name, " \t")]) {
        return cbm_ask_fail(a, "name is required: UWorld::Tick, Tick or World.cpp:120");
    }
    a->index = cbm_name_cache_index(request->cache, request->project);
    a->refs = cbm_name_cache_refs(request->cache, request->project, &why);
    if (!a->index || !a->refs) {
        return cbm_ask_fail(
            a,
            "The index of C and C++ of project '%s' cannot be used: %s. Run index_repository; mode=symbols "
            "takes seconds.",
            request->project, why ? why : "it is damaged");
    }
    a->path = cbm_mcp_get_string_arg(args, "path");
    a->kind = cbm_mcp_get_string_arg(args, "kind");
    a->code = cbm_mcp_get_bool_arg(args, "code");
    a->unresolved = cbm_mcp_get_bool_arg(args, "unresolved");
    a->depth = cbm_mcp_get_int_arg(args, "depth", 1);
    a->limit = cbm_mcp_get_int_arg(args, "limit", DEFAULT_LIMIT);
    a->limit = a->limit < 1 ? 1 : a->limit > MAX_LIMIT ? MAX_LIMIT : a->limit;
    a->offset = cbm_mcp_get_int_arg(args, "offset", 0);
    a->offset = a->offset < 0 ? 0 : a->offset > INT32_MAX / 2 ? INT32_MAX / 2 : a->offset;
    char *format = cbm_mcp_get_string_arg(args, "format");
    a->json = format && strcmp(format, "json") == 0;
    free(format);
    a->query = (cbm_ref_query_t){.name = a->name,
                                 .path_prefix = a->path && a->path[0] ? a->path : NULL,
                                 .cancelled = (const volatile long *)(const void *)request->cancelled};
    a->doc = yyjson_mut_doc_new(NULL);
    a->root = yyjson_mut_obj(a->doc);
    yyjson_mut_doc_set_root(a->doc, a->root);
    cbm_refs_add_text(a, "outdated", request->notice);
    char *relation = cbm_mcp_get_string_arg(args, "relation");
    bool parsed = parse_relation(a, relation) && cbm_names_parse_kinds(a->kind, &a->query.kinds, &a->error);
    free(relation);
    bool chain = a->relation == R_CALLERS || a->relation == R_CALLEES;
    a->asked_relation = a->relation;
    a->depth = !chain || a->depth < 1 ? 1 : a->depth > MAX_DEPTH ? MAX_DEPTH : a->depth;
    return parsed;
}

static char *finish(ask_t *a) {
    char *head = a->error ? NULL : cbm_mcp_doc_to_str(a->doc);
    if (a->json || !head) {
        return head;
    }
    cbm_sb_t whole;
    cbm_sb_init(&whole);
    char *text = cbm_json_to_tree(head), *raw = cbm_sb_finish(&a->list);
    char *list = cbm_mcp_utf8_lossy(raw); /* one bad byte in a line of code must not spoil the answer */
    cbm_sb_append(&whole, text);
    cbm_sb_append(&whole, list);
    whole.oom |= !text || !list;
    free(head);
    free(text);
    free(raw);
    free(list);
    return cbm_sb_finish(&whole);
}

char *cbm_code_references(const cbm_code_request_t *request, bool *unknown, char **error) {
    ask_t a;
    *unknown = false;
    *error = NULL;
    char *text = NULL;
    if (ask_begin(&a, request)) {
        if (cbm_refs_find_target(&a, unknown)) {
            answer_target(&a);
        }
        text = finish(&a);
    }
    if (!text) {
        *error = a.error ? a.error : _strdup("out of memory");
        a.error = NULL;
    }
    yyjson_mut_doc_free(a.doc);
    cbm_sb_free(&a.list);
    free(a.name);
    free(a.path);
    free(a.kind);
    free(a.full_name);
    free(a.bare_name);
    free(a.declared_in);
    free(a.place);
    free(a.clean);
    free(a.same_name);
    free(a.same_line);
    free(a.error);
    return text;
}

/* ---- the same for trace_path ---- */

static char *trace_args(const cbm_code_request_t *request, const char *name, bool down, bool json) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "name", name);
    yyjson_mut_obj_add_str(doc, root, "relation", down ? "callees" : "callers");
    yyjson_mut_obj_add_int(doc, root, "depth", cbm_mcp_get_int_arg(request->args, "depth", 1));
    yyjson_mut_obj_add_int(doc, root, "limit", cbm_mcp_get_int_arg(request->args, "limit", DEFAULT_LIMIT));
    yyjson_mut_obj_add_str(doc, root, "format", json ? "json" : "tree");
    char *args = yyjson_mut_write(doc, 0, NULL);
    yyjson_mut_doc_free(doc);
    return args;
}

/* "inbound" asks for callers, "outbound" for callees, else both one after the other. */
char *cbm_code_trace(const cbm_code_request_t *request, bool *unknown, char **error) {
    *unknown = false;
    *error = NULL;
    char *name = cbm_mcp_get_string_arg(request->args, "function_name");
    char *direction = cbm_mcp_get_string_arg(request->args, "direction");
    char *format = cbm_mcp_get_string_arg(request->args, "format");
    bool json = format && strcmp(format, "json") == 0;
    cbm_sb_t text;
    cbm_sb_init(&text);
    int parts = 0;
    for (int down = 0; name && down < 2 && !*error; down++) {
        if (direction && strcmp(direction, down ? "inbound" : "outbound") == 0) {
            continue;
        }
        char *args = trace_args(request, name, down, json);
        cbm_code_request_t part = *request;
        part.args = args ? args : "{}";
        char *answer = cbm_code_references(&part, unknown, error);
        cbm_sb_append(&text, json ? (parts ? "," : "{") : parts ? "\n" : "");
        cbm_sb_append(&text, json ? (down ? "\"callees\":" : "\"callers\":") : "");
        cbm_sb_append(&text, answer);
        parts++;
        free(answer);
        free(args);
        if (*unknown) { /* that is no question of the direction */
            break;
        }
    }
    cbm_sb_append(&text, json ? "}" : "");
    if (!parts && !*error) {
        *error = _strdup("function_name is required");
    }
    free(name);
    free(direction);
    free(format);
    char *whole = cbm_sb_finish(&text);
    if (*error) {
        free(whole);
        whole = NULL;
    }
    return whole;
}
