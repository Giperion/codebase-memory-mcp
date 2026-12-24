/* Keeps the index of C and C++ as new as the files: before a question is answered, the tools ask here.
 *
 * The first question about a project lists its files once (UE: 0.6 s); if the server knows the project from its start,
 * that has happened already. From then on Windows reports changes (folder_watch.h), so that a question without changes
 * costs nothing, and one after a change waits for the update (UE: about 1 s). An answer is therefore as new as the
 * question. Where Windows cannot watch, the files are listed again after a few seconds.
 *
 * An update after a few changes stays in the memory of this process, see cbm_name_stage_opts_t.in_memory; after many
 * the index file is written. If another process has replaced it, the files are looked at again. What could not be read
 * is named in every answer, and every question tries again. */
#ifndef CBM_MCP_UPDATE_H
#define CBM_MCP_UPDATE_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <yyjson/yyjson.h>

typedef struct cbm_index_updates cbm_index_updates_t;
struct cbm_name_cache;

cbm_index_updates_t *cbm_index_updates_new(void);
void cbm_index_updates_free(cbm_index_updates_t *updates); /* stops a running update */

/* Does the work now. Returns NULL if the index is up to date, else why it may be behind; valid until the next call.
 * `cache`: what this thread has open lets go of an old version before the new one takes its memory; or NULL. */
const char *cbm_index_update(cbm_index_updates_t *updates, const char *project, const atomic_int *cancelled,
                             struct cbm_name_cache *cache);
/* Starts it, so that the first question need not wait. */
void cbm_index_update_begin(cbm_index_updates_t *updates, const char *project);

/* The same in the background, for a question that must not wait: true while an update runs, since so many milliseconds;
 * until then the index is as it was. *notice: as above. */
bool cbm_index_update_later(cbm_index_updates_t *updates, const char *project, const char **notice, uint64_t *since_ms);
/* True once if files that are in no index may have come or gone, see cbm_editor_lists(). */
bool cbm_index_files_changed(cbm_index_updates_t *updates, const char *project);

/* Around an index_repository of this process: what it reads need not be read again. `missing`: CBM_CHANGED_*, what it
 * did not bring up to date after all. */
void cbm_index_update_before(cbm_index_updates_t *updates, const char *project, const char *root);
void cbm_index_update_after(cbm_index_updates_t *updates, const char *project, unsigned missing);
void cbm_index_update_forget(cbm_index_updates_t *updates, const char *project); /* the project is deleted */

/* True once if files of C# or Rust may have changed since the last time. */
bool cbm_index_graph_changed(cbm_index_updates_t *updates, const char *project);

/* The object "update" of index_status. */
void cbm_index_updates_describe(const cbm_index_updates_t *updates, const char *project, yyjson_mut_doc *doc,
                                yyjson_mut_val *root);

#endif
