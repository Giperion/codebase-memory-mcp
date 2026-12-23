#ifndef CBM_MCP_INTERNAL_H
#define CBM_MCP_INTERNAL_H

#include <stdatomic.h>
#include <stdbool.h>

#include "mcp/mcp.h"

#include <yyjson/yyjson.h>

enum { CBM_MCP_DEFAULT_AUTO_INDEX_LIMIT = 50000 };

/* Serializes a tool payload; strings that are no UTF-8 are encoded. free() the result. */
char *cbm_mcp_doc_to_str(yyjson_mut_doc *doc);

/* The process ends now: cbm_mcp_server_free() stops the work but leaves the memory to Windows, which
 * is seconds faster after many questions. */
void cbm_mcp_server_leave_memory(cbm_mcp_server_t *srv);

/* A copy in which every byte that is no UTF-8 became U+FFFD. free() it. */
char *cbm_mcp_utf8_lossy(const char *text);

/* True for a tool result with isError; its text, free() it. */
bool cbm_mcp_result_is_error(const char *result);
char *cbm_mcp_result_text(const char *result);

/* Lists the files of an indexed project and scans the new and changed ones: the first stage of
 * index_repository with the options of the last run. A few changes stay in the memory of this process;
 * for many the index file is written, in a worker process where index_repository has one. Returns a
 * tool result. `written`: files of the index were. */
struct cbm_name_cache;
char *cbm_mcp_run_names_stage(const char *project, const atomic_int *cancel_requested, struct cbm_name_cache *cache,
                              bool *written);

/* Map an internal resolver strategy (as recorded on a CALLS edge by
 * pass_calls.c) to the CLOSED public class published by trace_path's
 * include_evidence output: "lsp" | "language_rule" | "heuristic" |
 * "unresolved". "language_rule" is an engine that resolves by its own
 * language's rules. NULL only for a NULL/empty strategy.
 *
 * Exposed so tests can pin every strategy production can emit to a known class:
 * a new resolver KIND must fail there rather than leaking an unmapped internal
 * name into a user-visible field. */
const char *cbm_mcp_edge_strategy_class(const char *strategy);

/* Count indexable files with the pipeline's native full-mode discovery policy,
 * without retaining per-file results. A false result means the count exceeded
 * file_limit or could not be established before the bounded deadline; every
 * such failure is fail-closed because this is the memory-admission guard. */
bool cbm_mcp_auto_index_within_file_limit(const char *root_path, int file_limit,
                                          int *file_count_out);

/* True when the `ignore_worktrees` config key is on for this server (default
 * off). Callers pair it with cbm_git_is_linked_worktree() to decide whether an
 * automatic index of a linked worktree should be skipped. */
bool cbm_mcp_ignore_worktrees_enabled(const cbm_mcp_server_t *srv);

#endif
