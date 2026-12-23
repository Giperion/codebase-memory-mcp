/* find_references: the numbers over the places, and what they leave out. */
#include "mcp/mcp_internal.h"
#include "mcp/mcp_refs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

void cbm_refs_add_number(ask_t *a, const char *key, uint64_t n) {
    yyjson_mut_obj_add_uint(a->doc, a->root, key, n);
}

void cbm_refs_add_text(ask_t *a, const char *key, const char *text) {
    if (text && *text) {
        yyjson_mut_obj_add_strcpy(a->doc, a->root, key, text);
    }
}

void cbm_refs_add_built(ask_t *a, const char *key, cbm_sb_t *text) {
    char *line = cbm_sb_finish(text);
    cbm_refs_add_text(a, key, line);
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
    bool pair =
        best && cbm_is_function_kind(best->kind) && t->declarations == 2 && !(best->flags & CBM_SYMF_DEFINITION);
    return pair ? NULL : best;
}

/* "UWorld::Tick virtual method World.cpp:120" */
void cbm_refs_add_target(ask_t *a, const cbm_ref_result_t *answer) {
    char words[128];
    cbm_symbol_list_t list = {0};
    const cbm_ref_symbol_t *best = NULL;
    const cbm_ref_target_t *t = &answer->targets[0];
    const cbm_ref_symbol_t *s = most_meant(a, answer);
    if (!s && !t->renamed && !a->by_file) { /* else others have this name, and this very place is meant */
        (void)cbm_refs_best_place(a, &t->symbol, &list, &best);
        s = best;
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
    cbm_refs_add_built(a, "target", &text);
    if (a->made_name) {
        cbm_sb_init(&text);
        cbm_sb_append(&text, a->made_name);
        cbm_sb_append(&text, " is what a macro or the header tool makes of this name; the places of both are counted");
        cbm_refs_add_built(a, "asked_for", &text);
    }
    cbm_refs_add_text(a, "same_line", a->same_line);
    cbm_refs_add_text(a, "same_name", a->same_name);
    cbm_symbol_list_free(&list);
}

void cbm_refs_put_reasons(cbm_sb_t *text, const cbm_ref_reason_t *reasons, int count) {
    enum { NAMED = 3 };
    uint64_t rest = 0;
    cbm_sb_init(text);
    for (int i = 0; i < count; i++) {
        bool named = i < NAMED || count == NAMED + 1;
        rest += named ? 0 : reasons[i].places;
        if (named) {
            cbm_put(text, "%s%llu: %s", i ? "; " : "", reasons[i].places, reasons[i].text);
        }
    }
    if (rest) {
        cbm_put(text, "; %llu: other reasons", rest);
    }
}

/* ---- what the name means elsewhere ---- */

void cbm_refs_put_no_symbol(cbm_sb_t *text, const cbm_ref_result_t *found) {
    if (found->annotation) {
        cbm_put(text, "%s%llu places: words in UPROPERTY() and other annotations", text->len ? "; " : "",
                found->annotation);
    }
    if (found->local) {
        cbm_put(text, "%s%llu places: local names", text->len ? "; " : "", found->local);
    }
    if (found->made) {
        cbm_put(text, "%s%llu places: members that macros or the header tool make", text->len ? "; " : "", found->made);
    }
}

/* The places with this name that are no part of the answer. The declarations of the symbol itself are nothing else, so
 * they are a number of their own. */
static void add_others(ask_t *a, const cbm_ref_result_t *answer) {
    if (answer->own) {
        cbm_refs_add_number(a, "declarations", answer->own);
    }
    if (answer->in_text) {
        cbm_refs_add_number(a, "only_as_text", answer->in_text); /* a macro makes a string of it */
    }
    uint64_t symbols =
        answer->other - answer->own - answer->in_text - answer->annotation - answer->local - answer->made;
    cbm_sb_t text;
    cbm_sb_init(&text);
    if (symbols) {
        cbm_put(&text, "%llu places: other symbols", symbols);
    }
    cbm_refs_put_no_symbol(&text, answer);
    cbm_refs_add_built(a, "not_it", &text);
}

void cbm_refs_add_totals(ask_t *a, const cbm_ref_result_t *answer) {
    const uint64_t *n = answer->by_certainty;
    if (a->depth > 1) {
        cbm_refs_add_number(a, a->relation == R_CALLEES ? "callees" : "callers", answer->total);
        if (answer->again) {
            char text[128];
            snprintf(text, sizeof(text), "%llu calls lead to one of these again, or to the target itself",
                     answer->again);
            cbm_refs_add_text(a, "again", text);
        }
        if (n[CBM_REF_UNRESOLVED]) {
            cbm_refs_add_number(a, "unresolved_calls", n[CBM_REF_UNRESOLVED]);
        }
        return;
    }
    cbm_refs_add_number(a, "total", answer->total);
    if (a->relation == R_OVERRIDES || a->relation == R_OVERRIDDEN) {
        return;
    }
    /* A likely place through a base class counts as likely. */
    cbm_refs_add_number(a, "exact", n[CBM_REF_EXACT] - (answer->likely - answer->likely_through_base));
    if (n[CBM_REF_THROUGH_BASE] || (answer->targets[0].is_virtual && a->relation != R_CALLEES)) {
        cbm_refs_add_number(a, "through_base", n[CBM_REF_THROUGH_BASE] - answer->likely_through_base);
    }
    if (answer->likely) {
        cbm_refs_add_number(a, "likely", answer->likely);
    }
    cbm_refs_add_number(a, "unresolved", n[CBM_REF_UNRESOLVED]);
    if (answer->reasons) {
        cbm_sb_t why;
        cbm_refs_put_reasons(&why, answer->reasons, answer->reason_count);
        cbm_refs_add_built(a, "why_unresolved", &why);
    }
    char text[160];
    if (a->relation != R_CALLEES) {
        add_others(a, answer);
    }
    if (answer->unlikely) {
        snprintf(text, sizeof(text),
                 a->writes
                     ? "%llu unresolved places that write nothing: calls, comparisons and other reads"
                     : "%llu unresolved places that cannot mean it: the number of arguments does not fit, or no call "
                       "follows",
                 answer->unlikely);
        cbm_refs_add_text(a, "not_counted", text);
    }
    if (answer->left_out && a->relation != R_CALLEES) { /* those are operators, and `incomplete` tells it */
        uint8_t kind = answer->targets[0].symbol.kind;
        bool type = kind == CBM_SYM_CLASS || kind == CBM_SYM_STRUCT; /* also the places that make an object */
        snprintf(text, sizeof(text), "%llu%s, relation=uses lists them", answer->left_out,
                 type ? " places that name the class" : "");
        cbm_refs_add_text(a, a->writes ? "reads" : type ? "all_uses" : "uses_without_call", text);
    }
}

/* Who changes the signature has to know that the calls through a derived class are not among these places. */
static void add_virtual(ask_t *a) {
    cbm_ref_query_t query = a->query;
    cbm_ref_result_t overrides;
    query.path_prefix = NULL;
    query.limit = 0;
    query.uses = 0;
    if (!cbm_ask(a, R_OVERRIDES, 1, &query, &overrides)) {
        return;
    }
    if (overrides.total) {
        char text[192];
        snprintf(text, sizeof(text),
                 "%llu overrides%s; a call through a derived class counts for the override there; relation=overrides "
                 "lists them",
                 overrides.total, overrides.incomplete ? " or more" : "");
        cbm_refs_add_text(a, "virtual", text);
    }
    cbm_ref_result_free(&overrides);
}

/* What nobody can see in the sources, and what the index does not have. */
void cbm_refs_add_blind_spots(ask_t *a, const cbm_ref_result_t *answer) {
    const cbm_name_project_t *project = cbm_name_cache_project(a->request->cache);
    const cbm_ref_target_t *t = &answer->targets[0];
    bool asks_who = a->relation == R_USES || a->relation == R_CALLERS;
    cbm_sb_t text;
    cbm_sb_init(&text);
    if (asks_who && !answer->total && !answer->again) {
        cbm_put(&text, "none in %lld C and C++ files", (long long)project->files);
        if (a->query.path_prefix) {
            cbm_put(&text, ", asked only below %s", a->query.path_prefix);
        }
        cbm_sb_append(&text, ". Not visible here: Blueprints and other assets, calls by name (reflection, delegates "
                             "bound by name), generated code, C#, scripts");
        if (project->unused_plugin_files || project->unused_third_party_files) {
            cbm_sb_append(&text, ", unused plugins and third-party code (index_status)");
        }
        cbm_refs_add_built(a, "searched", &text);
    } else if (asks_who && (t->symbol.flags & CBM_SYMF_REFLECTED)) {
        cbm_refs_add_text(a, "not_visible", "reflected: Blueprints, assets and calls by name may use it, too");
    }
    if (t->is_virtual && asks_who && a->depth == 1) {
        add_virtual(a);
    }
    if (answer->incomplete) {
        cbm_sb_append(&text, answer->incomplete_reason);
    }
    if (project->failed_file_count) {
        cbm_put(&text, "%s%zu files could not be read or broke the scanner, see index_status", text.len ? "; " : "",
                project->failed_file_count);
    }
    cbm_refs_add_built(a, "incomplete", &text);
}

void cbm_refs_add_page(ask_t *a, int count, uint64_t listed) {
    uint64_t end = (uint64_t)a->offset + (uint64_t)count;
    char text[96];
    if (listed > (uint64_t)count) {
        snprintf(text, sizeof(text), "%d-%llu of %llu", a->offset + (count > 0), end, listed);
        cbm_refs_add_text(a, "shown", text);
        if (end < listed) {
            cbm_refs_add_number(a, "next_offset", end);
        }
    }
}

/* ---- names that nothing declares ---- */

bool cbm_refs_add_undeclared(ask_t *a, const char *name) {
    enum { FEW = 10 };
    cbm_name_places_t places;
    if (!cbm_name_index_places(a->index, name, a->query.path_prefix, a->offset, a->limit, &places)) {
        return cbm_ask_fail(a, "out of memory");
    }
    bool written = places.places > 0;
    if (written) {
        cbm_sb_t text;
        cbm_sb_init(&text);
        cbm_sb_append(&text, "no declaration of ");
        cbm_sb_append(&text, name);
        cbm_put(&text, " found, but the name is written %llu times in %llu files", places.places, places.files);
        cbm_sb_append(&text, ". The build may define it, a macro may put it together from pieces, or its header is not "
                             "indexed.");
        cbm_refs_add_built(a, "undeclared", &text);
        cbm_refs_add_text(a, "below", a->query.path_prefix);
        if (a->unresolved || places.places <= FEW) {
            cbm_refs_add_page(a, places.count, places.places);
            cbm_refs_list_places(a, &places);
        } else {
            cbm_refs_add_text(a, "hint", "unresolved=true lists the places; whether they mean the same is not known");
        }
    }
    cbm_name_places_free(&places);
    return written;
}
