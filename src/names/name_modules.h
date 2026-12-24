/* The headers that the build puts in front of every source of a module, see discover/ue_module.h: read from the
 * *.Build.cs, kept in NI_MODULES, and worked out for each file in NI_FORCED. */
#ifndef CBM_NAME_MODULES_H
#define CBM_NAME_MODULES_H

#include "names/name_join.h"

typedef struct {
    const cbm_file_list_t *list;
    const wchar_t *root;         /* extended form, with a slash at the end */
    HANDLE volume;               /* see cbm_source_read_id() */
    const cbm_name_index_t *old; /* where a file that cannot be read now has its last state; or NULL */
    void (*on_unread)(void *context, const char *path, const char *reason);
    void *context;
} ni_modules_from_t;

/* False when out of memory. */
bool ni_read_modules(cbm_name_builder_t *b, const ni_modules_from_t *from);

/* When the files are placed: makes the rows, and says for every file which of them are its own. */
bool ni_join_modules(ni_join_t *j);
/* When the #includes are known: what a forced header includes itself comes before its end, so it does not see it. */
bool ni_exclude_included(const ni_join_t *j, ni_file_t *files, const ni_link_t *links);

#endif
