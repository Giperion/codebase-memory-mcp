/* One source file for the scanners: read it, choose its language module, scan it without risking the process. */
#ifndef CBM_NAME_SOURCE_H
#define CBM_NAME_SOURCE_H

#include "lang/lang.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <wchar.h>

/* A buffer that is reused from file to file. */
typedef struct {
    char *memory;
    size_t cap;
    char *text; /* the source as UTF-8 without a byte order mark, followed by 32 zero bytes */
    size_t len;
} cbm_source_t;

typedef enum {
    CBM_SOURCE_OK = 0,
    CBM_SOURCE_UNREADABLE,
    CBM_SOURCE_TOO_LARGE,
    CBM_SOURCE_NO_TEXT, /* many zero bytes */
    CBM_SOURCE_NO_MEMORY
} cbm_source_status_t;

/* `size` is the expected size, a hint. UTF-16 is converted, also without a byte order mark. */
cbm_source_status_t cbm_source_read(cbm_source_t *source, const wchar_t *path, uint64_t size);
/* The same by the id of the file, which is much faster. `volume`: any open file or folder (a HANDLE) of the same
 * volume. CBM_SOURCE_UNREADABLE does not mean much: not every file system can do it. */
cbm_source_status_t cbm_source_read_id(cbm_source_t *source, void *volume, uint64_t id, uint64_t size);
/* By the id if there is one, else by the path. `path` holds the folder that `file` is relative to, `folder_len`
 * characters, and has room for CBM_SOURCE_PATH. */
enum { CBM_SOURCE_PATH = 32768 };
cbm_source_status_t cbm_source_read_below(cbm_source_t *source, void *volume, wchar_t *path, size_t folder_len,
                                          const char *file, uint64_t id, uint64_t size);
void cbm_source_free(cbm_source_t *source);
const char *cbm_source_status_text(cbm_source_status_t status);

/* Extensions with a scanner, those of the active user config included. NULL-terminated; free() the array. */
const char **cbm_source_extensions(void);
/* The module for a file: by its name, for ".inc" and ".m" by the text. NULL if none is responsible. */
const cbm_lang_module_t *cbm_source_lang(const char *path, const cbm_source_t *source);

/* Runs lang->scan(). False if it crashed; the sink then holds nothing and is safe to use again. */
bool cbm_source_scan(const cbm_lang_module_t *lang, const char *path, const cbm_source_t *source, cbm_sym_sink_t *sink);
/* The same, and then lang->tokenize() if the language has it. */
bool cbm_source_scan_tokens(const cbm_lang_module_t *lang, const char *path, const cbm_source_t *source,
                            cbm_sym_sink_t *sink, cbm_token_sink_t *tokens);

#endif
