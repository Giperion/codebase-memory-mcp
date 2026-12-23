/* What the two halves of find_references share: mcp_refs.c asks, mcp_refs_list.c writes the places. */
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
    char *full_name, *bare_name, *declared_in; /* of the symbol that was taken; the query points to them */
    bool by_file;  /* others have the same full name: the answer is about the one that is declared there */
    uint32_t line; /* where it was asked for; 0 = by name */
    bool chosen;   /* among several: remember it for the next pages */
    char *place;   /* path:line to show for it, if that is known */
    yyjson_mut_doc *doc;
    yyjson_mut_val *root;
    cbm_sb_t list; /* what follows the head in a text */
    char *error;
} ask_t;

void cbm_put(cbm_sb_t *sb, const char *format, ...); /* at most 511 characters */
void cbm_put_symbol(cbm_sb_t *sb, const cbm_ref_symbol_t *symbol, const char *otherwise);

void cbm_refs_list_uses(ask_t *a, const cbm_ref_result_t *answer); /* overrides, too */
void cbm_refs_list_callees(ask_t *a, const cbm_ref_result_t *answer);
/* `all`: the answer without paging. */
void cbm_refs_list_chain(ask_t *a, const cbm_ref_result_t *answer, const cbm_ref_result_t *all);
void cbm_refs_json(ask_t *a, const cbm_ref_result_t *answer);

#endif
