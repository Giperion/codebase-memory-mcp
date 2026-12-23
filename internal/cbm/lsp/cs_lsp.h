#ifndef CBM_LSP_CS_LSP_H
#define CBM_LSP_CS_LSP_H

#include "../cbm.h"
#include "lsp_def.h"

/*
 * cs_lsp — which method a C# call means (cs_lsp.c), by the names of the whole project (cs_world.c) and tables about
 * .NET (cs_net.c).
 *
 * Not modelled: flow analysis, reflection, code that source generators add. A call through such a member is
 * reported as unresolved, not dropped.
 */

struct CBMCsWorld;

/* The declaration facts of one parsed file, for cbm_cs_build_world; NULL when out of memory. */
const char *cbm_cs_collect_facts(CBMArena *a, const char *source, TSNode root);

/* One file on its own: resolves it against its own declarations. The pipeline does not: it has the whole project. */
void cbm_run_cs_lsp(CBMArena *arena, CBMFileResult *result, const char *source, TSNode root);

/* The names of all files whose facts are among `defs`; read-only afterwards, NULL when out of memory. */
struct CBMCsWorld *cbm_cs_build_world(CBMArena *a, const CBMLSPDef *defs, int def_count);

/* One file against the project. `calls` and `usages` are what the extractor found: they name the caller of a site.
 * `synthetic` receives calls the extractor has no record of. */
void cbm_run_cs_lsp_cross(CBMArena *arena, const char *source, int source_len, const char *module_qn,
                          const struct CBMCsWorld *world, TSTree *cached_tree, const CBMCallArray *calls,
                          const CBMUsageArray *usages, CBMResolvedCallArray *out, CBMCallArray *synthetic);

#endif /* CBM_LSP_CS_LSP_H */
