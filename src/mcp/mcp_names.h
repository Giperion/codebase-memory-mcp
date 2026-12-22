/* The tools on top of the name index: the first stage of index_repository, find_symbol, the outline of a file that
 * the graph does not know. */
#ifndef CBM_MCP_NAMES_H
#define CBM_MCP_NAMES_H

#include "discover/discover.h"
#include "names/name_project.h"
#include "names/name_stage.h"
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
/* The object "names" of an index_repository answer. */
void cbm_names_run_describe(const cbm_names_run_t *run, yyjson_mut_doc *doc, yyjson_mut_val *root);
void cbm_names_run_free(cbm_names_run_t *run);

/* The object "names" of index_status. False if the project has no name index. */
bool cbm_names_describe_project(const char *project, yyjson_mut_doc *doc, yyjson_mut_val *root);

/* ---- reading ---- */
/* The index that was used last stays open; it is opened again when a new one has been published. */
typedef struct cbm_name_cache cbm_name_cache_t;
cbm_name_cache_t *cbm_name_cache_new(void);
void cbm_name_cache_free(cbm_name_cache_t *cache);
/* Lets go of the open file, so that it can be deleted. */
void cbm_name_cache_drop(cbm_name_cache_t *cache);

/* The project to ask when the caller names none: the one that `directory` lies in, else the only one. free() it. */
char *cbm_names_default_project(const char *directory);

/* The answer of find_symbol as JSON, or NULL with *error (free() both). */
char *cbm_names_find(cbm_name_cache_t *cache, const char *project, const char *args, char **error);

/* Rows as cbm_store_get_file_outline returns them. False if the index does not have the file. */
bool cbm_names_outline(cbm_name_cache_t *cache, const char *project, const char *path, const char *const *labels,
                       int label_count, int limit, int offset, cbm_file_outline_row_t **rows, int *count, int *total);

#endif
