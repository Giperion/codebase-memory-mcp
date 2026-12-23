/* What the parts of find_references share: mcp_refs.c asks, mcp_refs_choose.c finds out which symbol is meant,
 * mcp_refs_head.c writes the numbers and what they leave out, mcp_refs_list.c the places. */
#ifndef CBM_MCP_REFS_H
#define CBM_MCP_REFS_H

#include "mcp/compact_out.h"
#include "mcp/mcp_code.h"

typedef enum { R_USES = 0, R_CALLERS, R_CALLEES, R_OVERRIDES, R_OVERRIDDEN, R_COUNT } relation_t;

typedef struct {
    const cbm_code_request_t *request;
    const cbm_name_index_t *index;
    cbm_refs_t *refs;
    relation_t relation;
    int depth, limit, offset;
    bool code, unresolved, json;
    bool writes;               /* R_USES, but only those that write the value */
    relation_t asked_relation; /* `relation` may change with the kind of the symbol */
    uint64_t deadline;         /* GetTickCount64(), for all questions together */
    cbm_ref_query_t query;
    char *name, *path, *kind;                  /* the arguments */
    char *clean;                               /* the name without template arguments and parameters */
    char *full_name, *bare_name, *declared_in; /* of the symbol that was taken; the query points to them */
    bool by_file;          /* others have the same full name: the answer is about the one that is declared there */
    uint32_t line;         /* where it was asked for; 0 = by name */
    bool chosen;           /* among several: remember it for the next pages */
    bool by_place;         /* the candidates are the symbols of one line */
    char *place;           /* path:line to show for it, if that is known */
    const char *made_name; /* what was asked for, if that is only made of the name of the symbol: Text_Lambda */
    char *same_name, *same_line; /* what else has the name, or stands on the line; NULL if nothing */
    yyjson_mut_doc *doc;
    yyjson_mut_val *root;
    cbm_sb_t list; /* what follows the head in a text */
    char *error;
} ask_t;

/* ---- mcp_refs.c ---- */
bool cbm_ask_fail(ask_t *a, const char *format, ...); /* returns false; the first error counts */
bool cbm_ask(ask_t *a, relation_t relation, int depth, const cbm_ref_query_t *query, cbm_ref_result_t *out);
bool cbm_ask_targets(ask_t *a, cbm_ref_result_t *out);
int cbm_ask_time_left(const ask_t *a); /* one deadline for all that a call of the tool asks: 0 = it is over */
bool cbm_ask_cancelled(const ask_t *a);
void cbm_put(cbm_sb_t *sb, const char *format, ...); /* at most 511 characters */

/* ---- mcp_refs_choose.c ---- */
/* True if the query points to exactly one symbol. Else there is an error, or something else is the answer. */
bool cbm_refs_find_target(ask_t *a, bool *unknown);
void cbm_refs_remember_choice(const ask_t *a);
bool cbm_refs_is_called(const cbm_ref_symbol_t *symbol, const char *full_name);
/* Of all declarations of a symbol the one to show, as find_symbol ranks them: AActor stands in Actor.h, not in the copy
 * of some test. False if none is known. Free the list, `best` is in it. */
bool cbm_refs_best_place(ask_t *a, const cbm_ref_symbol_t *symbol, cbm_symbol_list_t *list,
                         const cbm_ref_symbol_t **best);
static inline bool cbm_is_function_kind(uint8_t kind) {
    return kind == CBM_SYM_FUNCTION || kind == CBM_SYM_METHOD;
}

/* ---- mcp_refs_head.c ---- */
void cbm_refs_add_number(ask_t *a, const char *key, uint64_t n);
void cbm_refs_add_text(ask_t *a, const char *key, const char *text); /* nothing if it is empty */
void cbm_refs_add_built(ask_t *a, const char *key, cbm_sb_t *text);  /* frees it */
void cbm_refs_add_target(ask_t *a, const cbm_ref_result_t *answer);
void cbm_refs_add_totals(ask_t *a, const cbm_ref_result_t *answer);
void cbm_refs_add_blind_spots(ask_t *a, const cbm_ref_result_t *answer);
/* "12: the class has no such member; 3: ...", the most frequent ones. Starts the text. */
void cbm_refs_put_reasons(cbm_sb_t *text, const cbm_ref_reason_t *reasons, int count);
/* Goes on with "3 places: local names; ...": those that mean no symbol of the name. */
void cbm_refs_put_no_symbol(cbm_sb_t *text, const cbm_ref_result_t *found);
/* `listed`: hits that can be listed, on all pages together. */
void cbm_refs_add_page(ask_t *a, int count, uint64_t listed);
/* The answer for a name that nothing declares, but that is written somewhere. False if it is not. */
bool cbm_refs_add_undeclared(ask_t *a, const char *name);

/* ---- mcp_refs_list.c ---- */
void cbm_put_symbol(cbm_sb_t *sb, const cbm_ref_symbol_t *symbol, const char *otherwise);
/* Certain places first, then those that are only likely, unresolved ones last; else the order stays. */
void cbm_refs_sort_page(cbm_ref_hit_t *hits, int count);
void cbm_refs_list_places(ask_t *a, const cbm_name_places_t *places);

void cbm_refs_list_uses(ask_t *a, const cbm_ref_result_t *answer); /* overrides, too */
void cbm_refs_list_callees(ask_t *a, const cbm_ref_result_t *answer);
/* `all`: the answer without paging. */
void cbm_refs_list_chain(ask_t *a, const cbm_ref_result_t *answer, const cbm_ref_result_t *all);
void cbm_refs_json(ask_t *a, const char *key, const cbm_ref_result_t *answer);

#endif
