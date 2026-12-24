/* The files of a project by fragments of their names, for "open file" in an editor: those of the
 * index, and others that people open, as *.Build.cs, *.ini and shaders. */
#ifndef CBM_EDITOR_FILES_H
#define CBM_EDITOR_FILES_H

#include "names/name_index.h"

typedef struct cbm_editor_files cbm_editor_files_t;
struct cbm_name_project;

cbm_editor_files_t *cbm_editor_files_new(void);
void cbm_editor_files_free(cbm_editor_files_t *files); /* waits for the listing in the background */

/* Is it one of the other files, by its extension? */
bool cbm_editor_lists(const char *name);

/* To be called before each question. `version`: another number means another index, which has to
 * stay open until the next call. `changed`: other files may have come or gone; they are listed
 * again in the background. */
bool cbm_editor_files_use(cbm_editor_files_t *files, const cbm_name_index_t *ix, uint64_t version, const char *uproject,
                          const char *third_party, bool changed);
/* The other files are not listed yet. */
bool cbm_editor_files_partial(const cbm_editor_files_t *files);

typedef struct {
    const char *path;
    uint32_t flags; /* CBM_FILEF_* */
} cbm_editor_file_t;
typedef struct {
    cbm_editor_file_t *items; /* the best first; free() it */
    int count;
    uint32_t total;
} cbm_editor_file_list_t;

typedef struct {
    const char *text; /* all words have to fit; see docs/EDITOR.md. Empty: the open files, then those of the game */
    int limit;
    uint32_t origins; /* mask of cbm_origin_t, 0 = all */
    bool no_abbreviations;
    const char *const *open; /* open in the editor: come before others that fit as well. Relative to the root */
    int open_count;
} cbm_editor_files_query_t;
bool cbm_editor_files_find(const cbm_editor_files_t *files, const cbm_editor_files_query_t *query,
                           cbm_editor_file_list_t *out);
/* The files that belong to a header or source: the same name in the same module. `path` is relative
 * to the root. */
bool cbm_editor_files_counterpart(const cbm_editor_files_t *files, const char *path, cbm_editor_file_list_t *out);

#endif
