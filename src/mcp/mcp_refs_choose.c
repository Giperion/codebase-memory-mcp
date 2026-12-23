/* find_references: which symbol is meant by the name or the place that was given. */
#include "mcp/mcp_internal.h"
#include "mcp/mcp_refs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    MAX_CANDIDATES = 10,      /* the largest; the others are only counted */
    FEW_CANDIDATES = 5,       /* that many in any case */
    ENOUGH_PERCENT = 95,      /* of the places: then the rest is not listed */
    CLEAR_PERCENT = 90,       /* of the certain places: then this candidate is meant */
    CLEAR_PERCENT_EXACT = 50, /* the same, if it stands at file level: C++ writes others with their scope */
    MANY_TWINS = 100,         /* so many symbols with the same full name: every file has its own */
    FEW_TWINS = 3             /* examples for them */
};

bool cbm_refs_is_called(const cbm_ref_symbol_t *s, const char *full_name) {
    char *name = s ? cbm_symbol_full_name(s) : NULL;
    bool same = name && strcmp(name, full_name) == 0;
    free(name);
    return same;
}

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
    return (a->full_name && a->bare_name && a->declared_in) || cbm_ask_fail(a, "out of memory");
}

/* Behind the last "::". */
static const char *last_part(const char *name) {
    const char *op = strstr(name, "operator");
    if (op && (op == name || op[-1] == ':')) {
        return op;
    }
    for (const char *p = name; (p = strstr(p, "::")) != NULL; p += 2) {
        name = p + 2;
    }
    return name;
}

static bool is_same_place(const cbm_ref_symbol_t *a, const cbm_ref_symbol_t *b) {
    return a->line == b->line && strcmp(a->path, b->path) == 0;
}

/* The number of the target with this full name; -1 if there is none or, with `only`, more than one. */
static int find_called(const cbm_ref_result_t *found, const char *full_name, bool only) {
    int at = -1;
    for (int i = 0; i < found->target_count; i++) {
        if (cbm_refs_is_called(&found->targets[i].symbol, full_name)) {
            if (at >= 0 && only) {
                return -1;
            }
            at = at < 0 ? i : at;
        }
    }
    return at;
}

/* Points the query at the symbol that is declared at some place. */
static bool pin(ask_t *a, const cbm_ref_symbol_t *symbol) {
    if (!set_names(a, symbol)) {
        return false;
    }
    a->query.kinds = group_of(symbol->kind);
    a->query.only_target = 0;
    cbm_ref_result_t all, found;
    a->query.name = a->full_name;
    a->query.declared_in = NULL;
    a->query.declared_at = 0;
    if (!cbm_ask_targets(a, &all)) {
        return false;
    }
    a->query.name = a->bare_name;
    a->query.declared_in = a->declared_in;
    a->query.declared_at = symbol->line;
    if (!cbm_ask_targets(a, &found)) {
        cbm_ref_result_free(&all);
        return false;
    }
    int at = found.target_count == 1 ? 0 : find_called(&found, a->full_name, true);
    if (at >= 0) {
        a->query.only_target = at + 1;
        a->by_file = all.target_count != 1 || !is_same_place(&all.targets[0].symbol, &found.targets[at].symbol);
    } else if (!found.target_count && all.target_count == 1) { /* a copy for the header tool: the real one is meant */
        at = 0;
        a->query.name = a->full_name;
        a->query.declared_in = NULL;
        a->query.declared_at = 0;
    }
    cbm_ref_result_free(&all);
    cbm_ref_result_free(&found);
    return at >= 0 ||
           cbm_ask_fail(a,
                        "%s in %s cannot be told apart from another symbol of this name there: ask with the name alone",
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
    const char *asked = last_part(a->clean);
    bool made = !found->targets[target].renamed && strcmp(asked, symbol->name) != 0 && strstr(asked, symbol->name);
    a->made_name = made ? asked : NULL;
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

/* Is it one of the declarations of the symbol that stands at `own`? */
static bool declares_it(ask_t *a, const cbm_ref_symbol_t *place, const cbm_ref_symbol_t *own) {
    cbm_ref_query_t query = {
        .name = place->name, .kinds = group_of(own->kind), .declared_in = place->path, .declared_at = place->line};
    cbm_ref_result_t found;
    bool same = is_same_place(place, own);
    if (!same && a->refs && cbm_refs_targets(a->refs, &query, &found)) {
        for (int i = 0; i < found.target_count; i++) {
            same |= is_same_place(&found.targets[i].symbol, own);
        }
        cbm_ref_result_free(&found);
    }
    return same;
}

bool cbm_refs_best_place(ask_t *a, const cbm_ref_symbol_t *symbol, cbm_symbol_list_t *list,
                         const cbm_ref_symbol_t **best) {
    enum { LOOK_AT = 8 };
    char *name = cbm_symbol_full_name(symbol);
    *list = (cbm_symbol_list_t){0};
    *best = NULL;
    if (name && cbm_symbol_lookup(a->index, name, group_of(symbol->kind), LOOK_AT, list)) {
        for (int i = 0; i < list->count && !*best; i++) {
            const cbm_ref_symbol_t *s = &list->items[i];
            *best = strcmp(s->scope, symbol->scope) == 0 && declares_it(a, s, symbol) ? s : NULL;
        }
    }
    free(name);
    return *best != NULL;
}

/* What all symbols of a name have together. */
typedef struct {
    uint64_t resolved, unresolved;
    cbm_sb_t why;       /* the places are unresolved */
    cbm_sb_t no_symbol; /* places that mean none of them */
    char *lack;         /* why nothing was found, perhaps */
} tally_t;

static void free_tally(tally_t *t) {
    cbm_sb_free(&t->why);
    cbm_sb_free(&t->no_symbol);
    free(t->lack);
}

/* Counts the places of all targets at once. Nobody calls a constant: if nothing is called, the uses count; but
 * operators are looked for in all files, and hardly used without a call. False if there was no time for all: no
 * decision may come from such numbers. */
static bool count_targets(ask_t *a, cbm_ref_result_t *targets, tally_t *t) {
    cbm_ref_query_t query = a->query;
    query.limit = 0;
    query.no_unresolved = true;
    query.writes = false;
    uint64_t all = 0;
    for (relation_t relation = a->relation == R_USES ? R_USES : R_CALLERS;; relation = R_USES) {
        cbm_ref_result_t found;
        if (!cbm_ask(a, relation, 1, &query, &found)) {
            return false;
        }
        bool same = found.target_count == targets->target_count && cbm_ask_time_left(a) && !cbm_ask_cancelled(a);
        for (int k = 0; same && k < found.target_count; k++) {
            cbm_ref_target_t *target = &((cbm_ref_target_t *)targets->targets)[k];
            target->places = found.targets[k].places;
            target->likely = found.targets[k].likely;
            all += found.targets[k].places;
        }
        free(t->lack);
        t->lack = !all && found.incomplete ? _strdup(found.incomplete_reason) : NULL;
        t->unresolved = found.by_certainty[CBM_REF_UNRESOLVED];
        t->resolved = found.total - t->unresolved;
        cbm_sb_free(&t->why);
        cbm_refs_put_reasons(&t->why, found.reasons, found.reason_count);
        cbm_sb_free(&t->no_symbol);
        cbm_sb_init(&t->no_symbol);
        cbm_refs_put_no_symbol(&t->no_symbol, &found);
        cbm_ref_result_free(&found);
        if (!same || all || relation == R_USES || strstr(query.name, "operator")) {
            if (!same) {
                return cbm_ask_fail(a,
                                    "counting what '%s' means took too long: ask with a full name, with kind, or with "
                                    "path=<folder>",
                                    a->name);
            }
            return true;
        }
    }
}

typedef struct {
    const cbm_ref_symbol_t *symbol;
    uint64_t places, likely; /* `places` without those that are only likely */
    int target;              /* its number */
    bool exact;              /* just the name that was asked for, not one with a longer scope */
} candidate_t;

typedef struct {
    candidate_t items[MAX_CANDIDATES];
    int shown, exact, total;
    int twins;            /* have the same full name as the first one, itself included */
    uint64_t all, likely; /* places */
} candidates_t;

static const char *hint_for(const ask_t *a, const candidates_t *c) {
    if (a->by_place) {
        return "Several symbols stand on this line, so nothing was answered. Ask again with a full name from the list.";
    }
    if (c->twins >= MANY_TWINS) {
        return "So many separate symbols have this very name, each in a file of its own, that no answer holds for "
               "all. Ask with file:line of one as the name, or with path=<file>.";
    }
    return c->twins > 1 ? "Several symbols have this name, so nothing was answered, and some have the same full name, "
                          "too. Ask again with file:line of one, or with path=<folder>: then only places there count."
                        : "Several symbols have this name, so nothing was answered. Ask again with a full name from "
                          "the list, with kind, or with its file:line; ::Name is the one at file level.";
}

/* The numbers over the list of candidates. */
static void add_tally(ask_t *a, const candidates_t *c, tally_t *t) {
    cbm_refs_add_number(a, "places", c->all);
    if (c->likely) {
        cbm_refs_add_number(a, "likely", c->likely);
    }
    if (t->unresolved) {
        cbm_refs_add_number(a, "unresolved", t->unresolved);
        cbm_refs_add_built(a, "why_unresolved", &t->why);
    }
    cbm_refs_add_built(a, "not_counted", &t->no_symbol);
}

/* The candidates instead of an answer. The largest with their numbers of places, the rest as one line: the right one is
 * often clear from these. `t`: NULL if nothing was counted. */
static void list_candidates(ask_t *a, const candidates_t *c, tally_t *t) {
    yyjson_mut_obj_add_int(a->doc, a->root, "ambiguous", c->total);
    if (t) {
        add_tally(a, c, t);
    }
    yyjson_mut_obj_add_str(a->doc, a->root, "hint", hint_for(a, c));
    yyjson_mut_val *rows = yyjson_mut_arr(a->doc);
    uint64_t listed = 0, all = c->all + c->likely;
    int rest = c->total;
    for (int i = 0; i < c->shown; i++) {
        bool few =
            c->twins >= MANY_TWINS ? i >= FEW_TWINS : i >= FEW_CANDIDATES && listed * 100 >= all * ENOUGH_PERCENT;
        if (t && few) {
            break;
        }
        yyjson_mut_val *row = yyjson_mut_arr_add_obj(a->doc, rows);
        cbm_symbol_list_t list = {0};
        const cbm_ref_symbol_t *best = NULL;
        /* another candidate with the same full name, or a place was asked for: only the place tells them apart */
        bool twin = a->by_place;
        for (int k = 0; k < c->shown && !twin; k++) {
            twin = k != i && strcmp(c->items[k].symbol->scope, c->items[i].symbol->scope) == 0;
        }
        if (!twin) {
            (void)cbm_refs_best_place(a, c->items[i].symbol, &list, &best);
        }
        add_symbol(a, row, best ? best : c->items[i].symbol);
        cbm_symbol_list_free(&list);
        if (t || a->by_place) {
            yyjson_mut_obj_add_uint(a->doc, row, "places", c->items[i].places);
        }
        if (c->likely) {
            yyjson_mut_obj_add_uint(a->doc, row, "likely", c->items[i].likely);
        }
        listed += c->items[i].places + c->items[i].likely;
        rest--;
    }
    yyjson_mut_obj_add_val(a->doc, a->root, "candidates", rows);
    if (rest) {
        cbm_sb_t text;
        cbm_sb_init(&text);
        cbm_put(&text, "%d more symbols", rest);
        if (t) {
            cbm_put(&text, " with together %llu places", all - listed);
        }
        cbm_refs_add_built(a, "others", &text);
    }
}

/* The unresolved places belong to no candidate, so they can be shown all the same. */
static bool list_unresolved(ask_t *a, const tally_t *t) {
    cbm_ref_query_t query = a->query;
    query.offset = (int)t->resolved + a->offset;
    query.limit = a->limit;
    query.source = a->code;
    cbm_ref_result_t found;
    if (!cbm_ask(a, a->relation == R_USES ? R_USES : R_CALLERS, 1, &query, &found)) {
        return false;
    }
    cbm_refs_add_page(a, found.count, found.by_certainty[CBM_REF_UNRESOLVED]);
    /* `places` is already the number of the certain ones. */
    a->json ? cbm_refs_json(a, "unresolved_places", &found) : cbm_refs_list_uses(a, &found);
    cbm_ref_result_free(&found);
    return true;
}

/* ---- names that nothing declares ---- */

/* The name exists, but not in this scope or not of this kind: that is the answer, with the ones there are. */
static bool fail_elsewhere(ask_t *a, const char *name, bool *unknown) {
    enum { SHOWN = 5 };
    cbm_symbol_list_t list;
    bool scoped = name != a->clean && *name;
    if ((!scoped && !a->query.kinds) || !cbm_symbol_lookup(a->index, name, a->query.kinds, SHOWN, &list)) {
        return false;
    }
    bool other_kind = !list.total && a->query.kinds;
    if (other_kind) {
        cbm_symbol_list_free(&list);
        if (!cbm_symbol_lookup(a->index, a->clean, 0, SHOWN, &list)) {
            return false;
        }
    }
    if (list.total) {
        cbm_sb_t text;
        cbm_sb_init(&text);
        for (int i = 0; i < list.count; i++) {
            cbm_sb_append(&text, i ? ", " : "");
            cbm_put_symbol(&text, &list.items[i], "");
            cbm_put(&text, " %s ", cbm_sym_kind_name((cbm_sym_kind_t)list.items[i].kind));
            cbm_sb_append(&text, list.items[i].path);
            cbm_put(&text, ":%u", list.items[i].line);
        }
        char *found = cbm_sb_finish(&text);
        cbm_ask_fail(a, "'%s' is not declared %s; there are %d declarations of %s: %s%s", a->name,
                     other_kind ? "as this kind" : "in this scope", list.total, other_kind ? a->clean : name,
                     found ? found : "", list.total > list.count ? ", ..." : "");
        free(found);
    }
    bool any = list.total > 0;
    *unknown &= !(any && other_kind);
    cbm_symbol_list_free(&list);
    return any;
}

/* For a name that nothing has: where it is written all the same, else names that are written alike. */
static void answer_unknown(ask_t *a, bool *unknown) {
    enum { SHOWN = 5 };
    const char *name = last_part(a->clean);
    if (fail_elsewhere(a, name, unknown) || cbm_refs_add_undeclared(a, name)) {
        return;
    }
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
    bool is_operator = strstr(a->name, "operator") != NULL;
    cbm_ask_fail(a, "'%s' is not in the index of C and C++%s.%s%s", a->name,
                 is_operator            ? ""
                 : a->query.path_prefix ? ": nothing declares it, and below this path nothing names it"
                                        : ": nothing declares it or names it",
                 is_operator ? " An operator that a macro writes is never in it." : "", similar ? similar : "");
    free(similar);
    if (searched) {
        cbm_name_result_free(&found);
    }
}

/* ---- by place ---- */

/* Does `inner` stand in `outer`? */
static bool is_inside(const cbm_ref_symbol_t *inner, const char *outer) {
    size_t len = strlen(outer);
    return strncmp(inner->scope, outer, len) == 0 && (!inner->scope[len] || strncmp(inner->scope + len, "::", 2) == 0);
}

/* On a line with several symbols the one that has the others in it: "enum EMode { Walk, Swim };". A namespace is only
 * meant if nothing else stands there, and then the innermost: "namespace UE::Net { class FBlob; }". -1 if there is no
 * such symbol. */
static int find_outer(const cbm_symbol_list_t *list) {
    bool only_namespaces = true;
    for (int i = 0; i < list->count; i++) {
        only_namespaces &= list->items[i].kind == CBM_SYM_NAMESPACE;
    }
    for (int i = 0; list->total == list->count && i < list->count; i++) {
        char *name = cbm_symbol_full_name(&list->items[i]);
        bool meant = name && (only_namespaces || list->items[i].kind != CBM_SYM_NAMESPACE);
        for (int k = 0; k < list->count && meant; k++) {
            char *other = only_namespaces ? cbm_symbol_full_name(&list->items[k]) : NULL;
            meant = k == i ||
                    (only_namespaces ? other && is_inside(&list->items[i], other)
                                     : list->items[k].kind == CBM_SYM_NAMESPACE || is_inside(&list->items[k], name));
            free(other);
        }
        free(name);
        if (meant) {
            return i;
        }
    }
    return -1;
}

static bool pin_place(ask_t *a, const cbm_ref_symbol_t *symbol) {
    bool pinned = pin(a, symbol);
    a->line = pinned && a->by_file ? symbol->line : 0;
    if (a->line) { /* the symbol may have a better known declaration elsewhere, but this place was asked for */
        cbm_sb_t place;
        cbm_sb_init(&place);
        cbm_sb_append(&place, symbol->path);
        cbm_put(&place, ":%u", a->line);
        a->place = cbm_sb_finish(&place);
    }
    return pinned;
}

/* The symbols of one line, each with its number of places. */
static bool list_line(ask_t *a, const cbm_symbol_list_t *list) {
    candidates_t c = {.shown = list->count, .total = list->total};
    const cbm_ref_query_t asked = a->query;
    a->by_place = true;
    for (int i = 0; i < list->count; i++) {
        cbm_ref_result_t found;
        a->query = asked;
        c.items[i].symbol = &list->items[i];
        if (!pin(a, &list->items[i])) {
            free(a->error); /* a name that others share: it stays without a number */
            a->error = NULL;
            continue;
        }
        cbm_ref_query_t query = a->query;
        query.limit = 0;
        query.no_unresolved = true;
        if (!cbm_ask(a, R_USES, 1, &query, &found)) {
            return false;
        }
        c.items[i].places = found.total - found.by_certainty[CBM_REF_UNRESOLVED] - found.likely;
        c.items[i].likely = found.likely;
        c.all += c.items[i].places;
        c.likely += found.likely;
        cbm_ref_result_free(&found);
    }
    a->query = asked;
    list_candidates(a, &c, NULL);
    return false;
}

/* "3 more symbols stand on this line: EMode::Walk, ..." */
static void add_same_line(ask_t *a, const cbm_symbol_list_t *list, int taken) {
    cbm_sb_t text;
    cbm_sb_init(&text);
    int named = 0;
    for (int i = 0; i < list->count; i++) {
        if (i != taken) {
            cbm_sb_append(&text, named++ ? ", " : "");
            cbm_put_symbol(&text, &list->items[i], "");
        }
    }
    a->same_line = cbm_sb_finish(&text);
}

static bool find_by_place(ask_t *a) {
    cbm_symbol_list_t list;
    if (!cbm_symbol_lookup(a->index, a->name, a->query.kinds, MAX_CANDIDATES, &list)) {
        return cbm_ask_fail(a, "out of memory");
    }
    bool pinned = false;
    int outer = list.total > 1 ? find_outer(&list) : 0;
    if (!list.total) {
        cbm_ask_fail(a,
                     "No symbol stands at %s, or this file is not in the index of C and C++, or several files end like "
                     "this. get_file_outline lists the symbols of a file.",
                     a->name);
    } else if (outer >= 0) {
        pinned = pin_place(a, &list.items[outer]);
        if (pinned && list.total > 1) {
            add_same_line(a, &list, outer);
        }
    } else {
        pinned = list_line(a, &list);
    }
    cbm_symbol_list_free(&list);
    return pinned;
}

/* The scope that people see is not always the one of the language: EColor::Red of a plain enum. */
static bool find_by_shown_scope(ask_t *a, bool *unknown) {
    cbm_symbol_list_t list;
    if (!cbm_symbol_lookup(a->index, a->name, a->query.kinds, 1, &list)) {
        return cbm_ask_fail(a, "out of memory");
    }
    bool pinned = list.total && pin(a, &list.items[0]);
    if (!list.total) {
        *unknown = true;
        answer_unknown(a, unknown);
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
static void fold_constructors(cbm_ref_result_t *found) {
    static const uint32_t classes = /* one name can be a class here and an alias there */
        1u << CBM_SYM_CLASS | 1u << CBM_SYM_STRUCT | 1u << CBM_SYM_UNION | 1u << CBM_SYM_ALIAS;
    cbm_ref_target_t *targets = (cbm_ref_target_t *)found->targets;
    for (int cls = 0; cls < found->target_count; cls++) {
        for (int i = 0; classes >> targets[cls].symbol.kind & 1 && i < found->target_count; i++) {
            if (cbm_is_function_kind(targets[i].symbol.kind) &&
                is_constructor_of(&targets[i].symbol, &targets[cls].symbol)) {
                targets[i].declarations = FOLDED;
                targets[cls].places += targets[i].places;
                targets[cls].likely += targets[i].likely;
                targets[i].places = targets[i].likely = 0;
            }
        }
    }
}

/* Has `a` to stand before `b`? */
static bool is_better(const candidate_t *a, const candidate_t *b) {
    if (a->places != b->places) {
        return a->places > b->places;
    }
    return a->likely != b->likely ? a->likely > b->likely : a->exact && !b->exact;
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
        candidate_t own = {
            .symbol = &t->symbol, .places = t->places - t->likely, .likely = t->likely, .target = i, .exact = exact};
        c->total++;
        c->exact += exact;
        c->all += own.places;
        c->likely += own.likely;
        int at = c->shown;
        while (at > 0 && is_better(&own, &c->items[at - 1])) {
            at--;
        }
        if (at == MAX_CANDIDATES) {
            continue;
        }
        c->shown += c->shown < MAX_CANDIDATES;
        memmove(&c->items[at + 1], &c->items[at], (size_t)(c->shown - 1 - at) * sizeof(c->items[0]));
        c->items[at] = own;
    }
    for (int i = 0; c->shown && i < found->target_count; i++) {
        const cbm_ref_target_t *t = &found->targets[i];
        const cbm_ref_symbol_t *first = c->items[0].symbol;
        c->twins += t->declarations != FOLDED && strcmp(t->symbol.scope, first->scope) == 0 &&
                    strcmp(t->symbol.name, first->name) == 0;
    }
}

/* Is the first one meant? A helper of the same name in some test must not hide UWorld::SpawnActor, and a
 * forward declaration in a library not the class that everybody uses: so the places decide, but only those that are
 * certain. If the others have more likely ones than it has certain ones, nothing is clear. Of LOCTEXT_NAMESPACE every
 * file has its own: then nearly all must agree. */
static bool is_clear(const candidates_t *c) {
    const candidate_t *first = &c->items[0];
    if (!c->all) {
        return c->exact == 1 && !c->likely; /* nobody uses any of them; the exact one is the first */
    }
    int percent = first->exact && c->twins < MANY_TWINS ? CLEAR_PERCENT_EXACT : CLEAR_PERCENT;
    return first->places * 100 >= c->all * (uint64_t)percent && first->places > c->likely - first->likely;
}

/* The first one is taken: "2 others, not counted here: MoveTemp macro Foundation.h:6 (4 places), ..." */
static void add_same_name(ask_t *a, const candidates_t *c, bool counted) {
    enum { NAMED = 2 };
    cbm_sb_t text;
    cbm_sb_init(&text);
    int left = c->total - 1, named = 0;
    cbm_put(&text, "%d %s, not counted here: ", left, left == 1 ? "other" : "others");
    for (int i = 1; i < c->shown && named < NAMED; i++) {
        const cbm_ref_symbol_t *s = c->items[i].symbol;
        cbm_sb_append(&text, named++ ? ", " : "");
        cbm_put_symbol(&text, s, "");
        cbm_put(&text, " %s ", cbm_sym_kind_name((cbm_sym_kind_t)s->kind));
        cbm_sb_append(&text, s->path);
        cbm_put(&text, ":%u", s->line);
        if (counted) {
            cbm_put(&text, c->items[i].likely ? " (%llu places, %llu more likely)" : " (%llu places)",
                    c->items[i].places, c->items[i].likely);
        }
    }
    cbm_sb_append(&text, left > named ? ", ..." : "");
    a->same_name = cbm_sb_finish(&text);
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

void cbm_refs_remember_choice(const ask_t *a) {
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
        if (cbm_refs_is_called(s, c->full_name) && (at < 0 || strcmp(s->path, c->path) == 0)) {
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

/* Every file has its own symbol of this name, and the question asks about one file: then that one is meant. */
static bool take_own_of_path(ask_t *a) {
    cbm_ref_query_t asked = a->query;
    cbm_ref_result_t own;
    a->query.declared_in = a->query.path_prefix;
    bool taken = asked.path_prefix && cbm_ask_targets(a, &own);
    if (taken) {
        taken = own.target_count == 1 && pin(a, &own.targets[0].symbol);
        cbm_ref_result_free(&own);
    }
    if (!taken) {
        a->query = asked;
    }
    return taken;
}

/* Which of the targets is meant? True if one was taken; else the candidates are in the answer. */
static bool choose(ask_t *a, cbm_ref_result_t *found, const char *wanted, bool file_level) {
    candidates_t c;
    fold_constructors(found);
    choose_candidates(found, wanted, file_level, &c);
    int before = chosen_before(a, found);
    if (before >= 0) {
        return take(a, found, before);
    }
    /* The only one, or the one in the scope that was given. */
    bool plain = c.total == 1 || (c.exact == 1 && strstr(wanted, "::"));
    if (!plain && is_bare_operator(wanted)) {
        if (c.total > MAX_CANDIDATES) {
            return cbm_ask_fail(
                a,
                "%d functions are called %s: ask with the class, FGuid::operator==, or with a type of its "
                "parameters, operator==(FGuid)",
                c.total, wanted);
        }
        list_candidates(a, &c, NULL);
        return false;
    }
    if (!plain) {
        tally_t tally = {0};
        bool counted = count_targets(a, found, &tally);
        fold_constructors(found);
        choose_candidates(found, wanted, file_level, &c);
        bool clear = counted && is_clear(&c);
        if (counted && !clear && c.twins >= MANY_TWINS && take_own_of_path(a)) {
            free_tally(&tally);
            return true;
        }
        if (counted && !clear) {
            uint64_t unresolved = tally.unresolved;
            list_candidates(a, &c, &tally);
            if (unresolved && a->unresolved) {
                (void)list_unresolved(a, &tally);
            }
            cbm_refs_add_text(a, "incomplete", tally.lack);
        }
        free_tally(&tally);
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

bool cbm_refs_find_target(ask_t *a, bool *unknown) {
    if (cbm_symbol_is_place(a->name)) {
        return find_by_place(a);
    }
    const char *clean = a->clean = cbm_symbol_clean_name(a->name);
    cbm_ref_result_t found;
    bool only_functions = !a->query.kinds && a->relation >= R_CALLEES;
    a->query.kinds = only_functions ? group_of(CBM_SYM_FUNCTION) : a->query.kinds;
    bool done = clean && cbm_ask_targets(a, &found);
    if (done && only_functions && !found.target_count) { /* check_relation() says what is wrong with it */
        cbm_ref_result_free(&found);
        a->query.kinds = 0;
        done = cbm_ask_targets(a, &found);
    }
    if (!done) {
        return cbm_ask_fail(a, "out of memory");
    }
    bool file_level = strncmp(clean, "::", 2) == 0;
    const char *wanted = clean + (file_level ? 2 : 0);
    bool any = false;
    for (int i = 0; i < found.target_count && !any; i++) {
        any = !file_level || cbm_refs_is_called(&found.targets[i].symbol, wanted);
    }
    bool pinned = any ? choose(a, &found, wanted, file_level) : find_by_shown_scope(a, unknown);
    cbm_ref_result_free(&found);
    return pinned;
}
