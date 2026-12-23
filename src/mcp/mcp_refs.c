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
    MAX_CANDIDATES = 10,      /* the largest; the others are only counted */
    FEW_CANDIDATES = 5,       /* that many in any case */
    ENOUGH_PERCENT = 95,      /* of the places: then the rest is not listed */
    CLEAR_PERCENT = 90,       /* of the places: then this candidate is meant */
    CLEAR_PERCENT_EXACT = 50, /* the same, if it stands at file level: C++ writes others with their scope */
    TIME_LIMIT_MS = 60000,    /* without a deadline of the caller */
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

/* One deadline for all that a call of the tool asks: 0 = it is over. */
static int time_left(const ask_t *a) {
    ULONGLONG now = GetTickCount64();
    return now < a->deadline ? (int)(a->deadline - now) : 0;
}

static bool is_cancelled(const ask_t *a) {
    return a->request->cancelled && atomic_load(a->request->cancelled);
}

static bool call(ask_t *a, relation_t relation, int depth, const cbm_ref_query_t *query, cbm_ref_result_t *out) {
    static bool (*const functions[R_COUNT])(cbm_refs_t *, const cbm_ref_query_t *, cbm_ref_result_t *) = {
        cbm_refs_uses, cbm_refs_callers, cbm_refs_callees, cbm_refs_overriders, cbm_refs_overridden};
    cbm_ref_query_t now = *query;
    now.time_limit_ms = time_left(a);
    if (is_cancelled(a) || !now.time_limit_ms) {
        return fail(a, is_cancelled(a)
                           ? "cancelled"
                           : "the time for one call is over: the index had to be brought up to date first, or "
                             "the question is too wide. Ask again, or with path=<folder> or a full name.");
    }
    bool done = a->refs && (depth > 1 ? cbm_refs_chain(a->refs, &now, depth, relation == R_CALLEES, out)
                                      : functions[relation](a->refs, &now, out));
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

static bool set_names(ask_t *a, const cbm_ref_symbol_t *symbol) {
    free(a->full_name);
    free(a->bare_name);
    free(a->declared_in);
    a->full_name = cbm_symbol_full_name(symbol);
    a->bare_name = _strdup(symbol->name);
    a->declared_in = _strdup(symbol->path);
    return (a->full_name && a->bare_name && a->declared_in) || fail(a, "out of memory");
}

/* The number of the target with this full name; -1 if there is none or, with `only`, more than one. */
static int find_called(const cbm_ref_result_t *found, const char *full_name, bool only) {
    int at = -1;
    for (int i = 0; i < found->target_count; i++) {
        if (is_called(&found->targets[i].symbol, full_name)) {
            if (at >= 0 && only) {
                return -1;
            }
            at = at < 0 ? i : at;
        }
    }
    return at;
}

/* Points the query at one symbol that stands at some place: by its full name if that is enough, else also by its
 * file. */
static bool pin(ask_t *a, const cbm_ref_symbol_t *symbol) {
    if (!set_names(a, symbol)) {
        return false;
    }
    a->query.kinds = group_of(symbol->kind);
    for (int attempt = 0; attempt < 3; attempt++) {
        /* The third: a member of a plain enum belongs to the scope around the enum, too, and is found there. */
        a->query.name = attempt < 2 ? a->full_name : a->bare_name;
        a->query.declared_in = attempt ? a->declared_in : NULL;
        a->query.only_target = 0;
        cbm_ref_result_t found;
        if (!targets_of(a, &found)) {
            return false;
        }
        /* Swap() and FThing::Swap() in one header */
        int at = attempt == 1 && found.target_count > 1 ? find_called(&found, a->full_name, true) : -1;
        bool one = found.target_count == 1 || at >= 0;
        a->query.only_target = at + 1;
        cbm_ref_result_free(&found);
        if (one) {
            a->by_file = attempt > 0;
            return true;
        }
    }
    return fail(a, "%s in %s cannot be told apart from another symbol of this name there: ask with the name alone",
                symbol->name, symbol->path);
}

/* Points the query at one of the targets that it has now. */
static bool take(ask_t *a, const cbm_ref_result_t *found, int target) {
    const cbm_ref_symbol_t *symbol = &found->targets[target].symbol;
    if (!set_names(a, symbol)) {
        return false;
    }
    a->by_file = find_called(found, a->full_name, true) < 0; /* others have the same full name: the place tells */
    a->query.only_target = found->target_count > 1 ? target + 1 : 0;
    return true;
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

/* Counts the places of all targets at once. Nobody calls a constant: if nothing is called, the uses count; but operators
 * are looked for in all files, and hardly used without a call. False if there was no time for all: no decision may come
 * from such numbers. `*lack`: why nothing was found, perhaps; free() it. */
static bool count_targets(ask_t *a, cbm_ref_result_t *targets, char **lack) {
    cbm_ref_query_t query = a->query;
    query.limit = 0;
    query.no_unresolved = true;
    query.writes = false;
    uint64_t all = 0;
    for (relation_t relation = a->relation == R_USES ? R_USES : R_CALLERS;; relation = R_USES) {
        cbm_ref_result_t found;
        if (!call(a, relation, 1, &query, &found)) {
            return false;
        }
        bool same = found.target_count == targets->target_count && time_left(a) && !is_cancelled(a);
        for (int k = 0; same && k < found.target_count; k++) {
            ((cbm_ref_target_t *)targets->targets)[k].places = found.targets[k].places;
            all += found.targets[k].places;
        }
        free(*lack);
        *lack = !all && found.incomplete ? _strdup(found.incomplete_reason) : NULL;
        cbm_ref_result_free(&found);
        if (!same || all || relation == R_USES || strstr(query.name, "operator")) {
            return same || fail(a,
                                "counting what '%s' means took too long: ask with a full name, with kind, or with "
                                "path=<folder>",
                                a->name);
        }
    }
}

typedef struct {
    const cbm_ref_symbol_t *symbol;
    uint64_t places;
    int target; /* its number */
    bool exact; /* just the name that was asked for, not one with a longer scope */
} candidate_t;

typedef struct {
    candidate_t items[MAX_CANDIDATES];
    int shown, exact, total;
    uint64_t all; /* places */
} candidates_t;

/* The candidates instead of an answer. The largest with their numbers of places, the rest as one line: the right one is
 * often clear from these. */
static void list_candidates(ask_t *a, const candidates_t *c, bool counted) {
    yyjson_mut_obj_add_int(a->doc, a->root, "ambiguous", c->total);
    if (counted) {
        yyjson_mut_obj_add_uint(a->doc, a->root, "places", c->all);
    }
    yyjson_mut_obj_add_str(a->doc, a->root, "hint",
                           "Several symbols have this name, so nothing was answered. Ask again with a full name from "
                           "the list, with kind, or with file:line as the name; ::Name is the one at file level.");
    yyjson_mut_val *rows = yyjson_mut_arr(a->doc);
    uint64_t listed = 0;
    int rest = c->total;
    for (int i = 0; i < c->shown; i++) {
        if (counted && i >= FEW_CANDIDATES && listed * 100 >= c->all * ENOUGH_PERCENT) {
            break;
        }
        yyjson_mut_val *row = yyjson_mut_arr_add_obj(a->doc, rows);
        cbm_symbol_list_t best = {0};
        bool twin = false; /* another candidate with the same full name: only the place tells them apart */
        for (int k = 0; k < c->shown && !twin; k++) {
            twin = k != i && strcmp(c->items[k].symbol->scope, c->items[i].symbol->scope) == 0;
        }
        if (!twin) {
            find_best_place(a, c->items[i].symbol, &best);
        }
        add_symbol(a, row, best.count ? &best.items[0] : c->items[i].symbol);
        cbm_symbol_list_free(&best);
        if (counted) {
            yyjson_mut_obj_add_uint(a->doc, row, "places", c->items[i].places);
        }
        listed += c->items[i].places;
        rest--;
    }
    yyjson_mut_obj_add_val(a->doc, a->root, "candidates", rows);
    if (rest) {
        cbm_sb_t text;
        cbm_sb_init(&text);
        cbm_put(&text, "%d more symbols", rest);
        if (counted) {
            cbm_put(&text, " with together %llu places", c->all - listed);
        }
        char *line = cbm_sb_finish(&text);
        yyjson_mut_obj_add_strcpy(a->doc, a->root, "others", line ? line : "");
        free(line);
    }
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
        a->line = pinned && a->by_file ? list.items[0].line : 0;
        if (a->line) { /* the symbol may have a better known declaration elsewhere, but this place was asked for */
            cbm_sb_t place;
            cbm_sb_init(&place);
            cbm_sb_append(&place, list.items[0].path);
            cbm_put(&place, ":%u", a->line);
            a->place = cbm_sb_finish(&place);
        }
    } else {
        candidates_t c = {.shown = list.count, .total = list.total};
        for (int i = 0; i < list.count; i++) {
            c.items[i].symbol = &list.items[i];
        }
        list_candidates(a, &c, false);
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

enum { FOLDED = 0 }; /* cbm_ref_target_t.declarations: counted with its class, and no candidate */

/* Constructors are no candidates beside their class. */
static void fold_constructors(cbm_ref_result_t *found, bool add_places) {
    static const uint32_t classes = /* one name can be a class here and an alias there */
        1u << CBM_SYM_CLASS | 1u << CBM_SYM_STRUCT | 1u << CBM_SYM_UNION | 1u << CBM_SYM_ALIAS;
    cbm_ref_target_t *targets = (cbm_ref_target_t *)found->targets;
    for (int cls = 0; cls < found->target_count; cls++) {
        for (int i = 0; classes >> targets[cls].symbol.kind & 1 && i < found->target_count; i++) {
            if (is_function_kind(targets[i].symbol.kind) &&
                is_constructor_of(&targets[i].symbol, &targets[cls].symbol)) {
                targets[i].declarations = FOLDED;
                targets[cls].places += add_places ? targets[i].places : 0;
            }
        }
    }
}

/* The most used first; without numbers MoveTemp before TStringOverload::MoveTemp. */
static void choose_candidates(const cbm_ref_result_t *found, const char *wanted, bool file_level, candidates_t *c) {
    *c = (candidates_t){0};
    for (int i = 0; i < found->target_count; i++) {
        const cbm_ref_target_t *t = &found->targets[i];
        char *full = t->declarations == FOLDED ? NULL : cbm_symbol_full_name(&t->symbol);
        bool exact = full && (file_level ? strcmp(full, wanted) == 0 : !is_nested(full, wanted));
        bool counts = full && (exact || !file_level);
        free(full);
        if (!counts) {
            continue;
        }
        c->total++;
        c->exact += exact;
        c->all += t->places;
        int at = c->shown;
        while (at > 0 && (c->items[at - 1].places < t->places ||
                          (c->items[at - 1].places == t->places && exact && !c->items[at - 1].exact))) {
            at--;
        }
        if (at == MAX_CANDIDATES) {
            continue;
        }
        c->shown += c->shown < MAX_CANDIDATES;
        memmove(&c->items[at + 1], &c->items[at], (size_t)(c->shown - 1 - at) * sizeof(c->items[0]));
        c->items[at] = (candidate_t){&t->symbol, t->places, i, exact};
    }
}

/* Is the first one meant? A helper of the same name in some test must not hide UWorld::SpawnActor, and a
 * forward declaration in a library not the class that everybody uses: so the places decide. */
static bool is_clear(const candidates_t *c) {
    if (!c->all) {
        return c->exact == 1; /* nobody uses any of them; the exact one is the first */
    }
    int percent = c->items[0].exact ? CLEAR_PERCENT_EXACT : CLEAR_PERCENT;
    return c->items[0].places * 100 >= c->all * (uint64_t)percent;
}

/* The first one is taken: "2 more are not part of this answer: MoveTemp macro Foundation.h:6 (4 places), ..." */
static void add_same_name(ask_t *a, const candidates_t *c, bool counted) {
    enum { NAMED = 3 };
    cbm_sb_t text;
    cbm_sb_init(&text);
    int named = 0, left = c->total - 1;
    for (int i = 1; i < c->shown && named < NAMED; i++) {
        const cbm_ref_symbol_t *s = c->items[i].symbol;
        cbm_sb_append(&text, named++ ? ", " : "");
        cbm_put_symbol(&text, s, "");
        cbm_put(&text, " %s ", cbm_sym_kind_name((cbm_sym_kind_t)s->kind));
        cbm_sb_append(&text, s->path);
        cbm_put(&text, ":%u", s->line);
        if (counted) {
            cbm_put(&text, " (%llu places)", c->items[i].places);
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

/* ---- the same symbol on every page ---- */

static void free_choice(cbm_refs_choice_t *c) {
    free(c->question);
    free(c->full_name);
    free(c->path);
    free(c->place);
    *c = (cbm_refs_choice_t){0};
}

void cbm_refs_choices_free(cbm_refs_choices_t *choices) {
    for (int i = 0; i < CBM_REFS_CHOICES; i++) {
        free_choice(&choices->items[i]);
    }
}

/* What the choice depends on. */
static char *question_key(const ask_t *a) {
    cbm_sb_t key;
    cbm_sb_init(&key);
    const char *parts[] = {a->request->project, a->name, a->kind, a->path};
    cbm_put(&key, "%d", (int)a->asked_relation);
    for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) {
        cbm_sb_append(&key, "\n");
        cbm_sb_append(&key, parts[i] ? parts[i] : "");
    }
    return cbm_sb_finish(&key);
}

static cbm_refs_choice_t *find_choice(const ask_t *a, const char *key) {
    cbm_refs_choices_t *all = a->request->choices;
    for (int i = 0; all && key && i < CBM_REFS_CHOICES; i++) {
        if (all->items[i].question && strcmp(all->items[i].question, key) == 0) {
            return &all->items[i];
        }
    }
    return NULL;
}

static void remember_choice(const ask_t *a) {
    cbm_refs_choices_t *all = a->request->choices;
    char *key = all ? question_key(a) : NULL;
    if (!key) {
        return;
    }
    cbm_refs_choice_t *c = find_choice(a, key);
    if (!c) {
        c = &all->items[all->next];
        all->next = (all->next + 1) % CBM_REFS_CHOICES;
    }
    free_choice(c);
    *c = (cbm_refs_choice_t){.question = key,
                             .full_name = _strdup(a->full_name),
                             .path = _strdup(a->declared_in),
                             .place = a->place ? _strdup(a->place) : NULL};
}

/* The target that the first page was about; -1 if this server has not seen that page, or the symbol is gone. */
static int chosen_before(ask_t *a, const cbm_ref_result_t *found) {
    char *key = a->offset ? question_key(a) : NULL;
    const cbm_refs_choice_t *c = find_choice(a, key);
    int at = -1;
    for (int i = 0; c && c->full_name && c->path && i < found->target_count; i++) {
        const cbm_ref_symbol_t *s = &found->targets[i].symbol;
        if (is_called(s, c->full_name) && (at < 0 || strcmp(s->path, c->path) == 0)) {
            at = i;
        }
    }
    a->place = at >= 0 && c->place ? _strdup(c->place) : NULL;
    free(key);
    return at;
}

/* "operator==", without a class. A sign is looked for in all files, so these are not counted. */
static bool is_bare_operator(const char *name) {
    return strstr(name, "operator") && !strstr(name, "::");
}

/* Which of the targets is meant? True if one was taken; else the candidates are in the answer. */
static bool choose(ask_t *a, cbm_ref_result_t *found, const char *wanted, bool file_level) {
    candidates_t c;
    fold_constructors(found, false);
    choose_candidates(found, wanted, file_level, &c);
    int before = chosen_before(a, found);
    if (before >= 0) {
        return take(a, found, before);
    }
    /* The only one, or the one in the scope that was given. */
    bool plain = c.total == 1 || (c.exact == 1 && strstr(wanted, "::"));
    if (!plain && is_bare_operator(wanted)) {
        if (c.total > MAX_CANDIDATES) {
            return fail(a,
                        "%d functions are called %s: ask with the class, FGuid::operator==, or with a type of its "
                        "parameters, operator==(FGuid)",
                        c.total, wanted);
        }
        list_candidates(a, &c, false);
        return false;
    }
    if (!plain) {
        char *lack = NULL;
        bool counted = count_targets(a, found, &lack);
        fold_constructors(found, true);
        choose_candidates(found, wanted, file_level, &c);
        bool clear = counted && is_clear(&c);
        if (counted && !clear) {
            list_candidates(a, &c, true);
            if (lack) {
                yyjson_mut_obj_add_strcpy(a->doc, a->root, "incomplete", lack);
            }
        }
        free(lack);
        if (!clear) {
            return false;
        }
    }
    if (!take(a, found, c.items[0].target)) {
        return false;
    }
    if (c.total > 1) {
        add_same_name(a, &c, !plain);
        a->chosen = true;
    }
    return true;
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
    bool any = false;
    for (int i = 0; i < found.target_count && !any; i++) {
        any = !file_level || is_called(&found.targets[i].symbol, wanted);
    }
    bool pinned = any ? choose(a, &found, wanted, file_level) : find_by_shown_scope(a, unknown);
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

/* At file level one name can have unrelated declarations in a hundred files: then the one that most of these places
 * mean is shown. NULL if that is not the question. */
static const cbm_ref_symbol_t *most_meant(const ask_t *a, const cbm_ref_result_t *answer) {
    enum { DIFFERENT = 64 };
    const cbm_ref_symbol_t *symbols[DIFFERENT], *best = NULL;
    int counts[DIFFERENT], used = 0, most = 0;
    const cbm_ref_target_t *t = &answer->targets[0];
    if (*t->symbol.scope || t->declarations < 2 || t->renamed || a->line || a->relation > R_CALLERS || a->depth > 1) {
        return NULL;
    }
    for (int i = 0; i < answer->count; i++) {
        const cbm_ref_symbol_t *to = answer->hits[i].to;
        int at = 0;
        while (at < used && symbols[at] != to) {
            at++;
        }
        if (!to || at == DIFFERENT || strcmp(to->name, t->symbol.name) != 0 || *to->scope) {
            continue;
        }
        symbols[at] = to;
        counts[at] = at == used ? 1 : counts[at] + 1;
        used += at == used;
        best = counts[at] > most ? to : best;
        most = counts[at] > most ? counts[at] : most;
    }
    /* One function and its body: the body is of more use. */
    bool pair = best && is_function_kind(best->kind) && t->declarations == 2 && !(best->flags & CBM_SYMF_DEFINITION);
    return pair ? NULL : best;
}

/* "UWorld::Tick virtual method World.cpp:120 (2 declarations)" */
static void add_target(ask_t *a, const cbm_ref_result_t *answer) {
    char words[128];
    cbm_symbol_list_t best = {0};
    const cbm_ref_target_t *t = &answer->targets[0];
    const cbm_ref_symbol_t *s = most_meant(a, answer);
    if (!s && !t->renamed && !a->by_file) { /* else others have this name, and this very place is meant */
        find_best_place(a, &t->symbol, &best);
        s = best.count ? &best.items[0] : NULL;
    }
    s = s ? s : &t->symbol;
    cbm_names_describe_flags(s->kind, s->flags & ~CBM_SYMF_VIRTUAL, words, sizeof(words));
    cbm_sb_t text;
    cbm_sb_init(&text);
    cbm_put_symbol(&text, &t->symbol, "");
    cbm_put(&text, " %s%s%s%s ", words, *words ? " " : "", t->is_virtual ? "virtual " : "",
            cbm_sym_kind_name((cbm_sym_kind_t)t->symbol.kind));
    if (!a->place) {
        cbm_sb_t place;
        cbm_sb_init(&place);
        cbm_sb_append(&place, s->path);
        cbm_put(&place, ":%u", s->line);
        a->place = cbm_sb_finish(&place);
    }
    cbm_sb_append(&text, a->place);
    if (t->declarations > 1 && (is_function_kind(s->kind) || s->kind == CBM_SYM_MACRO)) {
        cbm_put(&text, " (%d declarations)", t->declarations);
    }
    add_built(a, "target", &text);
    cbm_symbol_list_free(&best);
}

/* "12 the class has no such member; 3 ...". `answer` has all hits, or they are asked for once more. */
static void add_reasons(ask_t *a, const cbm_ref_result_t *answer) {
    enum { MOST = 16 };
    if (answer->reasons) {
        cbm_sb_t text;
        cbm_sb_init(&text);
        for (int i = 0; i < answer->reason_count; i++) {
            cbm_put(&text, "%s%llu: %s", i ? "; " : "", answer->reasons[i].places, answer->reasons[i].text);
        }
        add_built(a, "why_unresolved", &text);
        return;
    }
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
    } else if (!time_left(a) || is_cancelled(a) || !call(a, a->relation, 1, &query, &found)) {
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
    if (answer->likely) {
        add_number(a, "of_these_only_likely", answer->likely); /* marked with ~ */
    }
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
        if (found.target_count == 1 || i + 1 == a->query.only_target) {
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
    if (!found.total && (!time_left(a) || is_cancelled(a))) { /* "none" would be taken for an answer */
        cbm_ref_result_free(&found);
        return fail(a, "the time for one call was over before anything was found: ask with path=<folder>");
    }
    add_target(a, &found);
    if (!a->offset && (a->chosen || found.targets[0].declarations > 1)) {
        remember_choice(a);
    }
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
    a->deadline = request->deadline ? request->deadline : GetTickCount64() + TIME_LIMIT_MS;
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
                                 .cancelled = (const volatile long *)(const void *)request->cancelled};
    a->doc = yyjson_mut_doc_new(NULL);
    a->root = yyjson_mut_obj(a->doc);
    yyjson_mut_doc_set_root(a->doc, a->root);
    add_text(a, "outdated", request->notice);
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
    free(a.place);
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
