/* What an answer for an editor needs from the text of the sources: columns, parameters, lines of
 * code. */
#ifndef CBM_EDITOR_TEXT_H
#define CBM_EDITOR_TEXT_H

#include "names/name_index.h"

typedef struct {
    const char *path, *name; /* relative to the root */
    uint32_t line;
    bool function; /* may have parameters */
    /* found in the source; free with cbm_editor_free_spots() */
    uint32_t column, length; /* UTF-16; 0 = not known */
    uint32_t indent;         /* so many blanks stand in front of `code` */
    char *params, *code;     /* or NULL */
} cbm_editor_spot_t;

/* Reads the files, many at a time. For `text_path` `text` counts instead of the file; both may be
 * NULL. */
void cbm_editor_read_spots(const char *root, cbm_editor_spot_t *spots, int count, const char *text_path,
                           const char *text, size_t text_len);
void cbm_editor_free_spots(cbm_editor_spot_t *spots, int count);

#endif
