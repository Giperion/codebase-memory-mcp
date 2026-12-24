/* The tools on top of the name index: the first stage of index_repository, find_symbol, the outline of a file that
 * the graph does not know. */
#ifndef CBM_MCP_NAMES_H
#define CBM_MCP_NAMES_H

#include "discover/discover.h"
#include "names/name_index.h"
#include "names/name_project.h"
#include "names/name_stage.h"
#include "refs/refs.h"
#include "store/store.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <yyjson/yyjson.h>

/* ---- the first stage ---- */
typedef struct {
    cbm_name_project_t project; /* as it was saved */
    cbm_name_report_t report;
    cbm_source_selection_t selection; /* the same files for the graph stage; points into the two above */
    cbm_bad_file_t *bad_files;
    char *refusal; /* a wrong option or an unreadable project file: nothing should be indexed. NULL if none */
    bool published;
} cbm_names_run_t;

/* Options missing in `args` are those of the last run. */
void cbm_names_run(cbm_names_run_t *run, const char *args, const char *project, const char *root, const char *mode,
                   const atomic_int *cancelled);
/* The same with the options of the last run for a few changed files: nothing is written, see
 * cbm_name_stage_opts_t.in_memory. `cache`: lets go of the old version as soon as there will be a new one; or NULL. */
typedef struct cbm_name_cache cbm_name_cache_t;
void cbm_names_run_in_memory(cbm_names_run_t *run, const cbm_name_project_t *last, const atomic_int *cancelled,
                             cbm_name_cache_t *cache);
/* The object "names" of an index_repository answer. */
void cbm_names_run_describe(const cbm_names_run_t *run, yyjson_mut_doc *doc, yyjson_mut_val *root);
void cbm_names_run_free(cbm_names_run_t *run);
/* What the last run chose, for a graph stage of its own. False if there was none. */
bool cbm_names_run_load(cbm_names_run_t *run, const char *args, const char *project);

/* The object "names" of index_status. False if the project has no name index. */
bool cbm_names_describe_project(const char *project, yyjson_mut_doc *doc, yyjson_mut_val *root);

/* ---- reading ---- */
/* The index that was used last stays open; it is opened again when there is a new one, and the description is read
 * again when it has changed. An index of another folder than the description says does not count. */
cbm_name_cache_t *cbm_name_cache_new(void);
void cbm_name_cache_free(cbm_name_cache_t *cache);
/* Lets go of the open file, so that it can be deleted. */
void cbm_name_cache_drop(cbm_name_cache_t *cache);
/* The same if it is one of this project, without waiting until the memory is free. */
void cbm_name_cache_outdated(cbm_name_cache_t *cache, const char *project);

/* A new request: from now on a newer version counts. Until the next one all its parts get the same version. */
void cbm_name_cache_renew(cbm_name_cache_t *cache);
/* The open index and the description of the project; NULL if there is none. Valid until the next request, or the next
 * call for another project. */
const cbm_name_index_t *cbm_name_cache_index(cbm_name_cache_t *cache, const char *project);
const cbm_name_project_t *cbm_name_cache_project(const cbm_name_cache_t *cache);
/* Another number means another index. */
uint64_t cbm_name_cache_version(const cbm_name_cache_t *cache);
/* The references of the same index, opened when they are first needed. NULL: *why says what is wrong. */
cbm_refs_t *cbm_name_cache_refs(cbm_name_cache_t *cache, const char *project, const char **why);
/* Closes the references if they have grown too large; they are opened again when needed. */
void cbm_name_cache_trim(cbm_name_cache_t *cache);
/* Closes them in any case: after a question broke them. */
void cbm_name_cache_close_refs(cbm_name_cache_t *cache);

/* The project to ask when the caller names none: the one that `directory` lies in, else the only one. free() it. */
char *cbm_names_default_project(const char *directory);

/* "function,class" as a bit mask of cbm_sym_kind_t. False and *error if a word is unknown; NULL or "" = 0 = all. */
bool cbm_names_parse_kinds(const char *text, uint32_t *kinds, char **error);
/* What helps to choose between symbols or to use them: "virtual non-public". */
void cbm_names_describe_flags(uint8_t kind, uint16_t flags, char *text, size_t cap);

/* The answer of find_symbol as JSON, or NULL with *error (free() both). `notice`: see cbm_code_request_t. */
char *cbm_names_find(cbm_name_cache_t *cache, const char *project, const char *args, const char *notice, char **error);

/* Rows as cbm_store_get_file_outline returns them. False if the index does not have the file. */
bool cbm_names_outline(cbm_name_cache_t *cache, const char *project, const char *path, const char *const *labels,
                       int label_count, int limit, int offset, cbm_file_outline_row_t **rows, int *count, int *total);

#endif
