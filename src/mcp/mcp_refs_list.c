/* The places of find_references. As text a path stands once for all places of a file and a function once for all lines
 * in it: about a third of the tokens of a table. */
#include "mcp/mcp_refs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { CODE_WIDTH = 200 };

void cbm_put_symbol(cbm_sb_t *sb, const cbm_ref_symbol_t *s, const char *otherwise) {
    if (!s) {
        cbm_sb_append(sb, otherwise);
        return;
    }
    if (*s->scope) {
        cbm_sb_append(sb, s->scope);
        cbm_sb_append(sb, "::");
    }
    cbm_sb_append(sb, s->name);
}

static bool about_overrides(const ask_t *a) {
    return a->relation == R_OVERRIDES || a->relation == R_OVERRIDDEN;
}

/* Only what is not plain from the question. */
static const char *mark_of(const ask_t *a, const cbm_ref_hit_t *hit) {
    switch (hit->use) {
    case CBM_REF_NAMED:
        return "named";
    case CBM_REF_CONSTRUCT:
        return "construct";
    case CBM_REF_MACRO:
        return a->relation == R_CALLEES ? "macro" : NULL;
    case CBM_REF_VALUE:
        return hit->written && !a->writes ? "write" : NULL;
    default:
        return NULL;
    }
}

/* `times`: that many on this line. */
static void put_place(ask_t *a, const cbm_ref_hit_t *hit, int times) {
    const char *mark = mark_of(a, hit);
    cbm_put(&a->list, hit->likely ? "~%u" : "%u", hit->line);
    if (mark) {
        cbm_put(&a->list, "(%s)", mark);
    }
    if (times > 1) {
        cbm_put(&a->list, "x%d", times);
    }
}

static void put_code(ask_t *a, const cbm_ref_hit_t *hit) {
    if (!a->code) {
        return;
    }
    size_t len = hit->text ? strlen(hit->text) : 0, cut = len > CODE_WIDTH ? CODE_WIDTH : len;
    while (cut < len && cut && (hit->text[cut] & 0xC0) == 0x80) { /* not within a character */
        cut--;
    }
    cbm_sb_append(&a->list, " | ");
    cbm_sb_append_n(&a->list, hit->text, cut);
    cbm_sb_append(&a->list, len > cut ? "..." : hit->text ? "" : "(the file has changed)");
}

/* The path, if it is another one than before. */
static void put_path(ask_t *a, const char **last, const char *path) {
    if (strcmp(*last, path) != 0) {
        *last = path;
        cbm_sb_append(&a->list, path);
        cbm_sb_append(&a->list, "\n");
    }
}

/* Can the next place stand on the same line? */
static bool goes_on(const ask_t *a, const cbm_ref_hit_t *hit, const cbm_ref_hit_t *next) {
    return !a->code && !hit->reason && !about_overrides(a) && next->around == hit->around &&
           next->certainty == hit->certainty && strcmp(next->path, hit->path) == 0;
}

/* Puts the places from `i` on that stand on one line, and returns where the next one starts. */
static int put_line(ask_t *a, const cbm_ref_result_t *answer, int i) {
    const cbm_ref_hit_t *hit = &answer->hits[i];
    int next = i + 1;
    while (next < answer->count && !about_overrides(a) && !hit->reason && !answer->hits[next].reason &&
           answer->hits[next].line == hit->line && answer->hits[next].around == hit->around &&
           answer->hits[next].certainty == hit->certainty && answer->hits[next].likely == hit->likely &&
           mark_of(a, &answer->hits[next]) == mark_of(a, hit) && strcmp(answer->hits[next].path, hit->path) == 0) {
        next++;
    }
    put_place(a, hit, next - i);
    return next;
}

void cbm_refs_list_uses(ask_t *a, const cbm_ref_result_t *answer) {
    static const char *const sections[] = {"exact", "through a base class: virtual calls that may arrive here",
                                           "unresolved: may or may not mean it"};
    int section = -1;
    const char *path = "";
    for (int i = 0; i < answer->count;) {
        const cbm_ref_hit_t *hit = &answer->hits[i];
        if (hit->certainty != section && !about_overrides(a)) {
            section = hit->certainty;
            cbm_put(&a->list, "[%s]\n", sections[section]);
            path = "";
        }
        put_path(a, &path, hit->path);
        cbm_sb_append(&a->list, "  ");
        int next = put_line(a, answer, i);
        while (next < answer->count && goes_on(a, hit, &answer->hits[next])) {
            cbm_sb_append(&a->list, ",");
            next = put_line(a, answer, next);
        }
        cbm_sb_append(&a->list, " ");
        cbm_put_symbol(&a->list, about_overrides(a) ? hit->to : hit->around, "(file level)");
        if (hit->reason) {
            cbm_put(&a->list, " (%s)", hit->reason);
        }
        put_code(a, hit);
        cbm_sb_append(&a->list, "\n");
        i = next;
    }
}

void cbm_refs_list_callees(ask_t *a, const cbm_ref_result_t *answer) {
    const cbm_ref_symbol_t *body = NULL;
    for (int i = 0; i < answer->count; i++) {
        const cbm_ref_hit_t *hit = &answer->hits[i];
        if (hit->around != body || !i) {
            body = hit->around;
            cbm_sb_append(&a->list, "[in ");
            cbm_put_symbol(&a->list, body, "");
            cbm_sb_append(&a->list, " ");
            cbm_sb_append(&a->list, hit->path);
            cbm_put(&a->list, ":%u]\n", body ? body->line : 0);
        }
        cbm_sb_append(&a->list, "  ");
        put_place(a, hit, 1);
        cbm_sb_append(&a->list, " ");
        if (hit->to) {
            cbm_put_symbol(&a->list, hit->to, "");
            cbm_sb_append(&a->list, " ");
            cbm_sb_append(&a->list, hit->to->path);
            cbm_put(&a->list, ":%u%s", hit->to->line, hit->to->flags & CBM_SYMF_VIRTUAL ? " virtual" : "");
        } else {
            cbm_put(&a->list, "unresolved: %s", hit->reason ? hit->reason : "");
        }
        put_code(a, hit);
        cbm_sb_append(&a->list, "\n");
    }
}

static int functions_of_level(const cbm_ref_result_t *all, int level) {
    int count = 0;
    for (int i = 0; i < all->count; i++) {
        count += all->hits[i].level == level;
    }
    return count;
}

/* Callers: the line of the first call and "-> what it calls". Callees: the line of the declaration and "<- who calls
 * it". */
void cbm_refs_list_chain(ask_t *a, const cbm_ref_result_t *answer, const cbm_ref_result_t *all) {
    bool down = a->relation == R_CALLEES;
    int level = 0;
    const char *path = "";
    for (int i = 0; i < answer->count; i++) {
        const cbm_ref_hit_t *hit = &answer->hits[i];
        bool declared = down && hit->to;
        if (hit->level != level) {
            level = hit->level;
            cbm_put(&a->list, "[level %d: %d functions]\n", level, functions_of_level(all, level));
            path = "";
        }
        put_path(a, &path, declared ? hit->to->path : hit->path);
        cbm_put(&a->list, "  %s%u ", hit->likely ? "~" : "", declared ? hit->to->line : hit->line);
        cbm_put_symbol(&a->list, down ? hit->to : hit->around, "");
        if (hit->places > 1) {
            cbm_put(&a->list, " x%d", hit->places);
        }
        if (hit->next >= 0 && hit->next < all->count) {
            const cbm_ref_hit_t *next = &all->hits[hit->next];
            cbm_sb_append(&a->list, down ? " <- " : " -> ");
            cbm_put_symbol(&a->list, down ? next->to : next->around, "");
        }
        put_code(a, hit);
        cbm_sb_append(&a->list, "\n");
    }
}

static void add_name(ask_t *a, yyjson_mut_val *row, const char *key, const cbm_ref_symbol_t *symbol) {
    char *name = symbol ? cbm_symbol_full_name(symbol) : NULL;
    yyjson_mut_obj_add_strcpy(a->doc, row, key, name ? name : "");
    free(name);
}

void cbm_refs_json(ask_t *a, const cbm_ref_result_t *answer) {
    static const char *const certainties[] = {"exact", "through_base", "unresolved"};
    yyjson_mut_val *rows = yyjson_mut_obj_add_arr(a->doc, a->root, "places");
    for (int i = 0; i < answer->count; i++) {
        const cbm_ref_hit_t *hit = &answer->hits[i];
        yyjson_mut_val *row = yyjson_mut_arr_add_obj(a->doc, rows);
        yyjson_mut_obj_add_strcpy(a->doc, row, "path", hit->path);
        yyjson_mut_obj_add_uint(a->doc, row, "line", hit->line);
        add_name(a, row, "in", hit->around);
        yyjson_mut_obj_add_str(a->doc, row, "use", cbm_ref_use_name((cbm_ref_use_t)hit->use));
        yyjson_mut_obj_add_str(a->doc, row, "certainty", certainties[hit->certainty]);
        if (hit->written) {
            yyjson_mut_obj_add_bool(a->doc, row, "written", true);
        }
        if (hit->likely) {
            yyjson_mut_obj_add_bool(a->doc, row, "likely", true);
        }
        if (hit->to) {
            add_name(a, row, "to", hit->to);
            yyjson_mut_obj_add_strcpy(a->doc, row, "to_path", hit->to->path);
            yyjson_mut_obj_add_uint(a->doc, row, "to_line", hit->to->line);
        }
        if (hit->reason) {
            yyjson_mut_obj_add_strcpy(a->doc, row, "reason", hit->reason);
        }
        if (hit->text) {
            yyjson_mut_obj_add_strcpy(a->doc, row, "code", hit->text);
        }
        if (a->depth > 1) {
            yyjson_mut_obj_add_int(a->doc, row, "level", hit->level);
            yyjson_mut_obj_add_int(a->doc, row, "next", hit->next);
            yyjson_mut_obj_add_int(a->doc, row, "calls", hit->places);
        }
    }
}
