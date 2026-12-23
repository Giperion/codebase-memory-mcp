/* find_references: which symbol is meant, the question, and the head of the answer. The places: mcp_refs_list.c. */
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
    MAX_CANDIDATES = 30,
    COUNTED_CANDIDATES = 12,   /* with the number of their places */
    COUNT_MS = 500,            /* for all of them */
    COUNT_OPERATORS_MS = 4000, /* they are looked for in all files */
    CLEAR_PERCENT = 95,        /* of the places: then this candidate is meant */
    CLEAR_PERCENT_EXACT = 50,  /* the same, if it stands at file level: C++ writes others with their scope */
    TIME_LIMIT_MS = 60000,
    WHOLE = 500,
    MOST_REASONS = 20000 /* unresolved places looked at for the reasons */
};

static bool fail(ask_t *a, const char *format, ...) {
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

static bool is_called(const cbm_ref_symbol_t *s, const char *full_name) {
    char *name = s ? cbm_symbol_full_name(s) : NULL;
    bool same = name && strcmp(name, full_name) == 0;
    free(name);
    return same;
}

/* Keeps what belongs to the picked symbol. The query must ask for all hits; `page` is what is wanted of them. */
static void pick(const ask_t *a, relation_t relation, const cbm_ref_query_t *page, cbm_ref_result_t *r) {
    cbm_ref_target_t *targets = (cbm_ref_target_t *)r->targets;
    cbm_ref_hit_t *hits = (cbm_ref_hit_t *)r->hits;
    int wanted = 0, kept = 0, seen = 0;
    while (wanted + 1 < r->target_count && !is_called(&targets[wanted].symbol, a->full_name)) {
        wanted++;
    }
    memset(r->by_certainty, 0, sizeof(r->by_certainty));
    r->total = 0;
    for (int i = 0; i < r->count; i++) {
        cbm_ref_hit_t hit = hits[i];
        bool unresolved = hit.certainty == CBM_REF_UNRESOLVED;
        if (relation == R_CALLEES ? !is_called(hit.around, a->full_name) : !unresolved && hit.target != wanted) {
            continue;
        }
        r->by_certainty[hit.certainty]++;
        r->total++;
        if ((unresolved && page->no_unresolved) || seen++ < page->offset || kept >= page->limit) {
            continue;
        }
        hit.target = unresolved ? -1 : 0;
        hits[kept++] = hit;
    }
    r->count = kept;
    targets[0] = targets[wanted];
    r->target_count = 1;
}

static bool call(ask_t *a, relation_t relation, int depth, const cbm_ref_query_t *query, cbm_ref_result_t *out) {
    static bool (*const functions[R_COUNT])(cbm_refs_t *, const cbm_ref_query_t *, cbm_ref_result_t *) = {
        cbm_refs_uses, cbm_refs_callers, cbm_refs_callees, cbm_refs_overriders, cbm_refs_overridden};
    if (a->picked && depth > 1) {
        return fail(a,
                    "%s cannot be told apart from a symbol of this name in the same file here: ask level by level, "
                    "with depth=1",
                    a->full_name);
    }
    cbm_ref_query_t all = *query;
    if (a->picked) {
        all.offset = 0;
        all.limit = INT32_MAX;
        all.no_unresolved = false;
        const cbm_ref_query_t *page = query;
        if (a->refs && functions[relation](a->refs, &all, out)) {
            pick(a, relation, page, out);
            return true;
        }
    }
    bool done = a->refs && (depth > 1 ? cbm_refs_chain(a->refs, query, depth, relation == R_CALLEES, out)
                                      : functions[relation](a->refs, query, out));
    if (!done) {
        cbm_name_cache_close_refs(a->request->cache);
        a->refs = NULL;
        fail(a, "the question could not be answered: out of memory, or some source broke the resolver. Asking again "
                "starts it anew.");
    }
    return done;
}

static bool targets_of(ask_t *a, cbm_ref_result_t *out) {
    return (a->refs && cbm_refs_targets(a->refs, &a->query, out)) || fail(a, "out of memory");
}

/* ---- which symbol is meant ---- */

/* From one file a scanner cannot tell every method from a function of a namespace; so for the others. */
static uint32_t group_of(uint8_t kind) {
    static const uint32_t groups[] = {1u << CBM_SYM_FUNCTION | 1u << CBM_SYM_METHOD,
                                      1u << CBM_SYM_CLASS | 1u << CBM_SYM_STRUCT,
                                      1u << CBM_SYM_FIELD | 1u << CBM_SYM_PROPERTY | 1u << CBM_SYM_VARIABLE};
    for (size_t i = 0; i < sizeof(groups) / sizeof(groups[0]); i++) {
        if (groups[i] >> kind & 1) {
            return groups[i];
        }
    }
    return 1u << kind;
}

/* Points the query at this symbol alone: by its full name if that is enough, else also by its file. */
static bool pin(ask_t *a, const cbm_ref_symbol_t *symbol) {
    free(a->full_name);
    free(a->bare_name);
    free(a->declared_in);
    a->full_name = cbm_symbol_full_name(symbol);
    a->bare_name = _strdup(symbol->name);
    a->declared_in = _strdup(symbol->path);
    if (!a->full_name || !a->bare_name || !a->declared_in) {
        return fail(a, "out of memory");
    }
    a->query.kinds = group_of(symbol->kind);
    a->picked = false;
    for (int attempt = 0; attempt < 3; attempt++) {
        /* The third: a member of a plain enum belongs to the scope around the enum, too, and is found there. */
        a->query.name = attempt < 2 ? a->full_name : a->bare_name;
        a->query.declared_in = attempt ? a->declared_in : NULL;
        cbm_ref_result_t found;
        if (!targets_of(a, &found)) {
            return false;
        }
        int count = found.target_count, same = 0;
        for (int i = 0; i < count; i++) {
            same += is_called(&found.targets[i].symbol, a->full_name);
        }
        cbm_ref_result_free(&found);
        if (count == 1) {
            return true;
        }
        if (same == 1 && attempt == 1) { /* Swap() and FThing::Swap() in one header */
            a->picked = true;
            return true;
        }
    }
    return fail(a, "%s in %s cannot be told apart from another symbol of this name there", symbol->name, symbol->path);
}

static void add_symbol(ask_t *a, yyjson_mut_val *row, const cbm_ref_symbol_t *s) {
    char *name = cbm_symbol_full_name(s);
    cbm_sb_t place;
    cbm_sb_init(&place);
    cbm_sb_append(&place, s->path);
    cbm_put(&place, ":%u", s->line);
    char *at = cbm_sb_finish(&place);
    yyjson_mut_obj_add_strcpy(a->doc, row, "name", name ? name : "");
    yyjson_mut_obj_add_str(a->doc, row, "kind", cbm_sym_kind_name((cbm_sym_kind_t)s->kind));
    yyjson_mut_obj_add_strcpy(a->doc, row, "at", at ? at : "");
    free(at);
    free(name);
}

static bool is_function_kind(uint8_t kind) {
    return kind == CBM_SYM_FUNCTION || kind == CBM_SYM_METHOD;
}

/* Of all declarations of a symbol the one to show, as find_symbol ranks them: AActor stands in Actor.h, not in the copy
 * of some test. */
static void find_best_place(ask_t *a, const cbm_ref_symbol_t *symbol, cbm_symbol_list_t *best) {
    char *name = cbm_symbol_full_name(symbol);
    *best = (cbm_symbol_list_t){0};
    if (!name || !cbm_symbol_lookup(a->index, name, group_of(symbol->kind), 1, best) ||
        (best->count && strcmp(best->items[0].scope, symbol->scope) != 0)) {
        cbm_symbol_list_free(best);
    }
    free(name);
}

/* "264", "264+" if there was no time to count all, "?" if none at all. */
static void count_places(ask_t *a, const cbm_ref_symbol_t *symbol, ULONGLONG end, char *number, size_t cap) {
    snprintf(number, cap, "?");
    ULONGLONG now = GetTickCount64();
    cbm_ref_result_t found;
    if (now < end && a->refs && pin(a, symbol)) {
        cbm_ref_query_t query = a->query;
        query.time_limit_ms = (int)(end - now);
        if (call(a, a->relation, 1, &query, &found)) {
            snprintf(number, cap, "%llu%s", found.total - found.by_certainty[CBM_REF_UNRESOLVED],
                     GetTickCount64() >= end ? "+" : "");
            cbm_ref_result_free(&found);
        }
    }
    free(a->error); /* the list is of use without the number */
    a->error = NULL;
}

/* Counts the places of all targets at once. Nobody calls a constant: if nothing is called, the uses count. False if
 * there was no time for all. */
static bool count_targets(ask_t *a, cbm_ref_result_t *targets) {
    bool (*const functions[])(cbm_refs_t *, const cbm_ref_query_t *, cbm_ref_result_t *) = {cbm_refs_callers,
                                                                                            cbm_refs_uses};
    cbm_ref_query_t query = a->query;
    query.limit = 0;
    query.no_unresolved = true;
    query.time_limit_ms = strstr(a->name, "operator") ? COUNT_OPERATORS_MS : COUNT_MS;
    ULONGLONG end = GetTickCount64() + (ULONGLONG)query.time_limit_ms;
    uint64_t all = 0;
    for (int i = a->relation == R_CALLERS ? 0 : 1; i < 2 && !all; i++) {
        cbm_ref_result_t found;
        if (!functions[i](a->refs, &query, &found)) {
            return false;
        }
        bool same = found.target_count == targets->target_count && GetTickCount64() < end;
        for (int k = 0; same && k < found.target_count; k++) {
            ((cbm_ref_target_t *)targets->targets)[k].places = found.targets[k].places;
            all += found.targets[k].places;
        }
        cbm_ref_result_free(&found);
        if (!same) {
            return false;
        }
    }
    return true;
}

/* The candidates instead of an answer. With their numbers of places: the right one is often clear from these. */
static void list_candidates(ask_t *a, const cbm_ref_symbol_t *const *symbols, const uint64_t *places, int count,
                            int total) {
    yyjson_mut_obj_add_int(a->doc, a->root, "ambiguous", total);
    yyjson_mut_obj_add_str(a->doc, a->root, "hint",
                           "Several symbols have this name, so nothing was answered. Ask again with a full name from "
                           "the list, with kind, or with file:line as the name; ::Name is the one at file level.");
    bool counted = !places && count <= COUNTED_CANDIDATES && (a->relation == R_USES || a->relation == R_CALLERS);
    ULONGLONG end = GetTickCount64() + COUNT_MS;
    yyjson_mut_val *rows = yyjson_mut_arr(a->doc);
    for (int i = 0; i < count; i++) {
        yyjson_mut_val *row = yyjson_mut_arr_add_obj(a->doc, rows);
        cbm_symbol_list_t best;
        find_best_place(a, symbols[i], &best);
        add_symbol(a, row, best.count ? &best.items[0] : symbols[i]);
        cbm_symbol_list_free(&best);
        if (places) {
            yyjson_mut_obj_add_uint(a->doc, row, "places", places[i]);
        } else if (counted) {
            char number[32];
            count_places(a, symbols[i], end, number, sizeof(number));
            char *end_of_number;
            uint64_t places = strtoull(number, &end_of_number, 10);
            if (*end_of_number) {
                yyjson_mut_obj_add_strcpy(a->doc, row, "places", number);
            } else {
                yyjson_mut_obj_add_uint(a->doc, row, "places", places);
            }
        }
    }
    if (count < total) {
        yyjson_mut_obj_add_int(a->doc, a->root, "shown", count);
    }
    yyjson_mut_obj_add_val(a->doc, a->root, "candidates", rows);
}

/* For a name that nothing has: names that are written alike. */
static void fail_unknown(ask_t *a) {
    enum { SHOWN = 5 };
    cbm_name_query_t query = {.text = a->name, .third_party_last = true, .limit = SHOWN};
    cbm_name_result_t found = {0};
    cbm_sb_t text;
    cbm_sb_init(&text);
    bool searched = cbm_name_index_search(a->index, &query, &found);
    for (int i = 0; searched && i < found.count; i++) {
        const cbm_name_hit_t *hit = &found.hits[i];
        cbm_put(&text, "%s%s%s%s (%s:%u)", i ? ", " : " Similar: ", hit->scope, *hit->scope ? "::" : "", hit->name,
                hit->path, hit->line);
    }
    char *similar = cbm_sb_finish(&text);
    fail(a, "'%s'%s is not in the index of C and C++.%s%s", a->name, a->query.kinds ? " of this kind" : "",
         strstr(a->name, "operator") ? " An operator that a macro writes is never in it." : "", similar ? similar : "");
    free(similar);
    if (searched) {
        cbm_name_result_free(&found);
    }
}

static bool find_by_place(ask_t *a) {
    cbm_symbol_list_t list;
    if (!cbm_symbol_lookup(a->index, a->name, a->query.kinds, MAX_CANDIDATES, &list)) {
        return fail(a, "out of memory");
    }
    bool pinned = false;
    if (!list.total) {
        fail(a,
             "No symbol stands at %s, or this file is not in the index of C and C++, or several files end like this. "
             "get_file_outline lists the symbols of a file.",
             a->name);
    } else if (list.total == 1) {
        pinned = pin(a, &list.items[0]);
    } else {
        const cbm_ref_symbol_t *symbols[MAX_CANDIDATES];
        for (int i = 0; i < list.count; i++) {
            symbols[i] = &list.items[i];
        }
        list_candidates(a, symbols, NULL, list.count, list.total);
    }
    cbm_symbol_list_free(&list);
    return pinned;
}

/* The scope that people see is not always the one of the language: EColor::Red of a plain enum. */
static bool find_by_shown_scope(ask_t *a, bool *unknown) {
    cbm_symbol_list_t list;
    if (!cbm_symbol_lookup(a->index, a->name, a->query.kinds, 1, &list)) {
        return fail(a, "out of memory");
    }
    bool pinned = list.total && pin(a, &list.items[0]);
    if (!list.total) {
        *unknown = true;
        fail_unknown(a);
    }
    cbm_symbol_list_free(&list);
    return pinned;
}

/* Is it only a longer name, X::A::f for "A::f"? A scope that differs otherwise is another name of the one that was
 * written: the members of FString stand in "class UE_STRING_CLASS". */
static bool is_nested(const char *full, const char *wanted) {
    size_t len = strlen(full), tail = strlen(wanted);
    return len > tail + 1 && strcmp(full + len - tail, wanted) == 0 && memcmp(full + len - tail - 2, "::", 2) == 0;
}

/* The constructors of a class do not count: a question about the class is one about them, too. */
static bool is_constructor_of(const cbm_ref_symbol_t *s, const cbm_ref_symbol_t *cls) {
    char *name = cbm_symbol_full_name(cls);
    bool same = name && strcmp(s->scope, name) == 0;
    free(name);
    return same;
}

typedef struct {
    const cbm_ref_symbol_t *symbols[MAX_CANDIDATES];
    uint64_t places[MAX_CANDIDATES];
    int shown, exact, total; /* exact: those with just the name that was asked for; they go first */
    uint64_t all;            /* places */
} candidates_t;

/* MoveTemp before TStringOverload::MoveTemp, and the most used first. */
static void choose_candidates(const cbm_ref_result_t *found, const char *wanted, bool file_level, candidates_t *c) {
    *c = (candidates_t){0};
    for (int pass = 0; pass < (file_level ? 1 : 2); pass++) {
        int first = c->shown;
        for (int i = 0; i < found->target_count; i++) {
            const cbm_ref_target_t *t = &found->targets[i];
            char *full = cbm_symbol_full_name(&t->symbol);
            bool same = full && (file_level ? strcmp(full, wanted) == 0 : !is_nested(full, wanted));
            free(full);
            if (same != (pass == 0)) {
                continue;
            }
            c->exact += same;
            c->all += t->places;
            int at = c->shown;
            while (at > first && c->places[at - 1] < t->places) {
                at--;
            }
            if (at == MAX_CANDIDATES) {
                continue;
            }
            c->shown += c->shown < MAX_CANDIDATES;
            for (int k = c->shown - 1; k > at; k--) {
                c->places[k] = c->places[k - 1];
                c->symbols[k] = c->symbols[k - 1];
            }
            c->places[at] = t->places;
            c->symbols[at] = &t->symbol;
        }
    }
    c->total = file_level ? c->exact : found->target_count;
}

/* The name alone tells which one is meant: the only one, or the type, or the one in the scope that was given. */
static bool is_plain(const candidates_t *c, bool scoped) {
    static const uint32_t types = 1u << CBM_SYM_CLASS | 1u << CBM_SYM_STRUCT | 1u << CBM_SYM_UNION |
                                  1u << CBM_SYM_ENUM | 1u << CBM_SYM_INTERFACE | 1u << CBM_SYM_ALIAS |
                                  1u << CBM_SYM_DELEGATE | 1u << CBM_SYM_NAMESPACE;
    return c->total == 1 || (c->exact == 1 && (scoped || types >> c->symbols[0]->kind & 1));
}

/* The candidate that is meant, or -1. `counted`: their places are known. */
static int clear_candidate(const ask_t *a, const candidates_t *c, bool counted) {
    if (counted && c->all) { /* a helper of the same name in some test must not hide UWorld::SpawnActor */
        int best = c->exact && c->exact < c->shown && c->places[c->exact] > c->places[0] ? c->exact : 0;
        return c->places[best] * 100 >= c->all * (best < c->exact ? CLEAR_PERCENT_EXACT : CLEAR_PERCENT) ? best : -1;
    }
    return c->exact == 1 && a->relation != R_OVERRIDES && a->relation != R_OVERRIDDEN ? 0 : -1;
}

/* "2 more are not part of this answer: MoveTemp macro Foundation.h:6 (4 places), ..." */
static void add_same_name(ask_t *a, const candidates_t *c, int taken, bool counted) {
    enum { NAMED = 3 };
    cbm_sb_t text;
    cbm_sb_init(&text);
    int named = 0, left = c->total - 1;
    for (int i = 0; i < c->shown; i++) {
        if (i == taken) {
            continue;
        }
        if (is_constructor_of(c->symbols[i], c->symbols[taken])) {
            left--;
        } else if (named < NAMED) {
            cbm_sb_append(&text, named++ ? ", " : "");
            cbm_put_symbol(&text, c->symbols[i], "");
            cbm_put(&text, " %s ", cbm_sym_kind_name((cbm_sym_kind_t)c->symbols[i]->kind));
            cbm_sb_append(&text, c->symbols[i]->path);
            cbm_put(&text, ":%u", c->symbols[i]->line);
            if (counted) {
                cbm_put(&text, " (%llu places)", c->places[i]);
            }
        }
    }
    char *list = cbm_sb_finish(&text);
    cbm_sb_init(&text);
    if (list && left > 0) {
        cbm_put(&text, "%d more symbols have this name and are not part of this answer: ", left);
        cbm_sb_append(&text, list);
        cbm_sb_append(&text, left > named ? ", ..." : "");
    }
    char *note = cbm_sb_finish(&text);
    if (note && *note) {
        yyjson_mut_obj_add_strcpy(a->doc, a->root, "same_name", note);
    }
    free(note);
    free(list);
}

/* True if the query points to exactly one symbol. Else there is an error, or the candidates are in the answer. */
static bool find_target(ask_t *a, bool *unknown) {
    if (cbm_symbol_is_place(a->name)) {
        return find_by_place(a);
    }
    char *clean = cbm_symbol_clean_name(a->name);
    cbm_ref_result_t found;
    bool only_functions = !a->query.kinds && a->relation >= R_CALLEES;
    a->query.kinds = only_functions ? group_of(CBM_SYM_FUNCTION) : a->query.kinds;
    bool done = clean && targets_of(a, &found);
    if (done && only_functions && !found.target_count) { /* check_relation() says what is wrong with it */
        cbm_ref_result_free(&found);
        a->query.kinds = 0;
        done = targets_of(a, &found);
    }
    if (!done) {
        free(clean);
        return fail(a, "out of memory");
    }
    bool file_level = strncmp(clean, "::", 2) == 0;
    const char *wanted = clean + (file_level ? 2 : 0);
    candidates_t c;
    choose_candidates(&found, wanted, file_level, &c);
    bool plain = is_plain(&c, strstr(wanted, "::") != NULL), pinned = false;
    bool counted = !plain && c.total && (a->relation == R_USES || a->relation == R_CALLERS) && count_targets(a, &found);
    if (counted) {
        choose_candidates(&found, wanted, file_level, &c);
    }
    int clear = plain ? 0 : c.total ? clear_candidate(a, &c, counted) : -1;
    if (found.target_count == 1 && clear == 0) {
        pinned = true;
    } else if (clear >= 0) {
        if (strstr(clean, "operator")) { /* its overloads are chosen by the class: the name alone means others, too */
            free(a->full_name);
            a->full_name = cbm_symbol_full_name(c.symbols[clear]);
            pinned = a->picked = a->full_name != NULL;
        } else {
            pinned = pin(a, c.symbols[clear]);
        }
        if (pinned && c.total > 1) {
            add_same_name(a, &c, clear, counted);
        }
    } else if (c.total) {
        list_candidates(a, c.symbols, counted ? c.places : NULL, c.shown, c.total);
    } else {
        pinned = find_by_shown_scope(a, unknown);
    }
    cbm_ref_result_free(&found);
    free(clean);
    return pinned;
}

/* ---- the head of the answer ---- */

static void add_number(ask_t *a, const char *key, uint64_t n) {
    yyjson_mut_obj_add_uint(a->doc, a->root, key, n);
}

static void add_text(ask_t *a, const char *key, const char *text) {
    if (text && *text) {
        yyjson_mut_obj_add_strcpy(a->doc, a->root, key, text);
    }
}

static void add_built(ask_t *a, const char *key, cbm_sb_t *text) {
    char *line = cbm_sb_finish(text);
    add_text(a, key, line);
    free(line);
}

/* "UWorld::Tick virtual method World.cpp:120 (2 declarations)" */
static void add_target(ask_t *a, const cbm_ref_target_t *t) {
    char words[128];
    cbm_symbol_list_t best = {0};
    if (!t->renamed) {
        find_best_place(a, &t->symbol, &best);
    }
    const cbm_ref_symbol_t *s = best.count ? &best.items[0] : &t->symbol;
    cbm_names_describe_flags(s->kind, s->flags & ~CBM_SYMF_VIRTUAL, words, sizeof(words));
    cbm_sb_t text;
    cbm_sb_init(&text);
    cbm_put_symbol(&text, &t->symbol, "");
    cbm_put(&text, " %s%s%s%s ", words, *words ? " " : "", t->is_virtual ? "virtual " : "",
            cbm_sym_kind_name((cbm_sym_kind_t)t->symbol.kind));
    cbm_sb_append(&text, s->path);
    cbm_put(&text, ":%u", s->line);
    if (t->declarations > 1 && (is_function_kind(s->kind) || s->kind == CBM_SYM_MACRO)) {
        cbm_put(&text, " (%d declarations)", t->declarations);
    }
    add_built(a, "target", &text);
    cbm_symbol_list_free(&best);
}

/* "12 the class has no such member; 3 ...". `answer` has all hits, or they are asked for once more. */
static void add_reasons(ask_t *a, const cbm_ref_result_t *answer) {
    enum { MOST = 16 };
    const char *reasons[MOST];
    int counts[MOST], used = 0, seen = 0;
    uint64_t unresolved = answer->by_certainty[CBM_REF_UNRESOLVED];
    cbm_ref_query_t query = a->query;
    query.source = false;
    query.offset = (int)(answer->total - unresolved);
    query.limit = MOST_REASONS;
    cbm_ref_result_t found;
    if (!unresolved || a->relation == R_CALLEES) {
        return;
    }
    bool here = answer->total == (uint64_t)answer->count;
    if (here) {
        found = *answer;
    } else if (!call(a, a->relation, 1, &query, &found)) {
        return;
    }
    for (int i = 0; i < found.count; i++) {
        const char *reason = found.hits[i].reason;
        int at = 0;
        while (reason && at < used && strcmp(reasons[at], reason) != 0) {
            at++;
        }
        if (!reason || at == MOST) {
            continue;
        }
        if (at == used) {
            reasons[used] = reason;
            counts[used++] = 0;
        }
        counts[at]++;
        seen++;
    }
    cbm_sb_t text;
    cbm_sb_init(&text);
    for (int left = used; left > 0; left--) { /* the most frequent first */
        int best = 0;
        for (int i = 1; i < used; i++) {
            best = counts[i] > counts[best] ? i : best;
        }
        cbm_put(&text, "%s%d: %s", left < used ? "; " : "", counts[best], reasons[best]);
        counts[best] = -1;
    }
    if ((uint64_t)seen < unresolved) {
        cbm_put(&text, " (of the first %d)", seen);
    }
    add_built(a, "why_unresolved", &text);
    if (!here) {
        cbm_ref_result_free(&found);
    }
}

static void add_totals(ask_t *a, const cbm_ref_result_t *answer) {
    const uint64_t *n = answer->by_certainty;
    if (a->depth > 1) {
        add_number(a, "functions", answer->total);
        if (n[CBM_REF_UNRESOLVED]) {
            add_number(a, "unresolved_calls", n[CBM_REF_UNRESOLVED]);
        }
        return;
    }
    add_number(a, "total", answer->total);
    if (a->relation == R_OVERRIDES || a->relation == R_OVERRIDDEN) {
        return;
    }
    add_number(a, "exact", n[CBM_REF_EXACT]);
    if (n[CBM_REF_THROUGH_BASE] || (answer->targets[0].is_virtual && a->relation != R_CALLEES)) {
        add_number(a, "through_base", n[CBM_REF_THROUGH_BASE]);
    }
    add_number(a, "unresolved", n[CBM_REF_UNRESOLVED]);
    add_reasons(a, answer);
    char text[160];
    if (answer->other) {
        snprintf(text, sizeof(text), "%llu places with this name mean something else", answer->other);
        add_text(a, "not_it", text);
    }
    if (answer->unlikely) {
        snprintf(text, sizeof(text), "%llu unresolved calls whose number of arguments does not fit", answer->unlikely);
        add_text(a, "not_counted", text);
    }
    if (answer->left_out && a->relation != R_CALLEES) { /* those are operators, and `incomplete` tells it */
        uint8_t kind = answer->targets[0].symbol.kind;
        bool type = kind == CBM_SYM_CLASS || kind == CBM_SYM_STRUCT; /* also the places that make an object */
        snprintf(text, sizeof(text), "%llu%s, relation=uses lists them", answer->left_out,
                 type ? " places that name the class" : "");
        add_text(a, a->writes ? "reads" : type ? "all_uses" : "uses_without_call", text);
    }
}

/* What nobody can see in the sources, and what the index does not have. */
static void add_blind_spots(ask_t *a, const cbm_ref_result_t *answer) {
    const cbm_name_project_t *project = cbm_name_cache_project(a->request->cache);
    const cbm_ref_target_t *t = &answer->targets[0];
    bool asks_who = a->relation == R_USES || a->relation == R_CALLERS;
    cbm_sb_t text;
    cbm_sb_init(&text);
    if (asks_who && !answer->total) {
        cbm_put(&text, "none in %lld C and C++ files", (long long)project->files);
        if (a->query.path_prefix) {
            cbm_put(&text, ", asked only below %s", a->query.path_prefix);
        }
        cbm_sb_append(&text, ". Not visible here: Blueprints and other assets, calls by name through reflection "
                             "(UFUNCTION, delegates bound by name), code that the build generates, C# and scripts");
        if (project->unused_plugin_files || project->unused_third_party_files) {
            cbm_sb_append(&text, ", and plugins and third-party code that the project does not use (index_status)");
        }
        add_built(a, "searched", &text);
    } else if (asks_who && (t->symbol.flags & CBM_SYMF_REFLECTED)) {
        add_text(a, "not_visible", "reflected: Blueprints, assets and calls by name may use it, too");
    }
    if (t->is_virtual && a->relation == R_CALLERS && a->depth == 1) {
        add_text(a, "virtual",
                 "a call through a derived class counts for the override there; relation=overrides lists them");
    }
    if (answer->incomplete) {
        cbm_sb_append(&text, answer->incomplete_reason);
    }
    if (project->failed_file_count) {
        cbm_put(&text, "%s%zu files could not be read or broke the scanner, see index_status", text.len ? "; " : "",
                project->failed_file_count);
    }
    add_built(a, "incomplete", &text);
}

static void add_page(ask_t *a, const cbm_ref_result_t *answer, uint64_t listed) {
    uint64_t end = (uint64_t)a->offset + (uint64_t)answer->count;
    char text[96];
    if (listed > (uint64_t)answer->count) {
        snprintf(text, sizeof(text), "%d-%llu of %llu", a->offset + (answer->count > 0), end, listed);
        add_text(a, "shown", text);
        if (end < listed) {
            add_number(a, "next_offset", end);
        }
    }
    bool likely = false;
    for (int i = 0; i < answer->count; i++) {
        likely |= answer->hits[i].likely;
    }
    if (likely && !a->json) {
        add_text(a, "legend", "~ several candidates, the nearest was taken");
    }
}

/* ---- the answer ---- */

/* Does the question make sense for this kind of symbol? */
static bool check_relation(ask_t *a) {
    cbm_ref_result_t found;
    if (!targets_of(a, &found)) {
        return false;
    }
    uint8_t kind = 0;
    for (int i = 0; i < found.target_count; i++) {
        if (found.target_count == 1 || is_called(&found.targets[i].symbol, a->full_name)) {
            kind = found.targets[i].symbol.kind;
        }
    }
    bool one = kind != 0;
    cbm_ref_result_free(&found);
    if (!one) {
        return fail(a, "the symbol got lost");
    }
    bool function = is_function_kind(kind);
    if (a->relation == R_CALLERS && !function && kind != CBM_SYM_MACRO && kind != CBM_SYM_CLASS &&
        kind != CBM_SYM_STRUCT) {
        a->relation = R_USES; /* nobody calls a field: its users are meant */
        a->depth = 1;
    }
    if (a->writes && kind != CBM_SYM_FIELD && kind != CBM_SYM_VARIABLE && kind != CBM_SYM_PROPERTY) {
        return fail(a, "relation=writes asks about a field or variable, but %s is a %s", a->name,
                    cbm_sym_kind_name((cbm_sym_kind_t)kind));
    }
    return function || a->relation < R_CALLEES ||
           fail(a, "relation=%s asks about a function, but %s is a %s. Its uses: relation=uses.",
                RELATIONS[a->relation][0], a->name, cbm_sym_kind_name((cbm_sym_kind_t)kind));
}

static bool list_places(ask_t *a, const cbm_ref_result_t *answer) {
    if (a->json) {
        cbm_refs_json(a, answer);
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
    if (!call(a, a->relation, a->depth, &query, &all)) {
        return false;
    }
    cbm_refs_list_chain(a, answer, &all);
    cbm_ref_result_free(&all);
    return true;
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
        if (!call(a, a->relation, 1, &a->query, &found)) {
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
    bool whole = query.no_unresolved && !a->offset && !a->code;
    if (whole) {
        query.no_unresolved = false;
        query.limit = a->limit > WHOLE ? a->limit : WHOLE;
    }
    if (!call(a, a->relation, a->depth, &query, &found)) {
        return false;
    }
    add_target(a, &found.targets[0]);
    yyjson_mut_obj_add_str(a->doc, a->root, "relation", a->writes ? "writes" : RELATIONS[a->relation][0]);
    add_text(a, "below", a->query.path_prefix);
    add_totals(a, &found);
    add_blind_spots(a, &found);
    uint64_t listed = found.total - skipped;
    if (splits && !a->unresolved) {
        listed -= found.by_certainty[CBM_REF_UNRESOLVED];
    }
    if (whole) {
        uint64_t shown = listed < (uint64_t)a->limit ? listed : (uint64_t)a->limit;
        found.count = shown < (uint64_t)found.count ? (int)shown : found.count;
    }
    add_page(a, &found, listed);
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
           fail(a, "relation must be uses, writes, callers, callees, overrides or overridden, not '%s'", text);
}

static bool ask_begin(ask_t *a, const cbm_code_request_t *request) {
    const char *why = NULL;
    const char *args = request->args;
    *a = (ask_t){.request = request};
    cbm_sb_init(&a->list);
    a->name = cbm_mcp_get_string_arg(args, "name");
    if (!a->name || !a->name[strspn(a->name, " \t")]) {
        return fail(a, "name is required: UWorld::Tick, Tick or World.cpp:120");
    }
    a->index = cbm_name_cache_index(request->cache, request->project);
    a->refs = cbm_name_cache_refs(request->cache, request->project, &why);
    if (!a->index || !a->refs) {
        return fail(a,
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
                                 .time_limit_ms = TIME_LIMIT_MS,
                                 .cancelled = (const volatile long *)(const void *)request->cancelled};
    a->doc = yyjson_mut_doc_new(NULL);
    a->root = yyjson_mut_obj(a->doc);
    yyjson_mut_doc_set_root(a->doc, a->root);
    add_text(a, "outdated", request->notice);
    char *relation = cbm_mcp_get_string_arg(args, "relation");
    bool parsed = parse_relation(a, relation) && cbm_names_parse_kinds(a->kind, &a->query.kinds, &a->error);
    free(relation);
    bool chain = a->relation == R_CALLERS || a->relation == R_CALLEES;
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
        if (find_target(&a, unknown)) {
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
