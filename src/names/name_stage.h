/* The first stage of an index: list the files, scan each of them once, write the name index. Scanning starts while the
 * listing still runs. */
#ifndef CBM_NAME_STAGE_H
#define CBM_NAME_STAGE_H

#include "discover/file_list.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    const char *root;
    const char *index_path; /* the file to write */
    const char *uproject;   /* these three as in cbm_file_list_opts_t */
    bool find_uproject;
    cbm_third_party_t third_party;
    bool reuse;                  /* take over unchanged files from the index that is at index_path now */
    int threads;                 /* 0 = automatic */
    int file_limit_ms;           /* time for one file, 0 = automatic; longer means that the scanner hangs. Negative: no
                                  * time at all, to test what happens to files that are given up */
    const atomic_int *cancelled; /* or NULL */
    /* Do not write a file: the new version stays in the memory of this process (cbm_name_builder_finish_in_memory()).
     * Only for a few changed files: if the one on disk has missed more than 1/CBM_NAME_MEMORY_PART of the sources, if
     * there is none, or if nothing of it may be reused, nothing happens and the report has `too_much`. So every write
     * is paid by many edits, and the next process has little to scan again. */
    bool in_memory;
    /* With `in_memory`: called when it is certain that there will be another version, before it takes its memory. So
     * who has the old one open can let go of it. */
    void (*on_new)(void *context);
    void *on_new_context;
} cbm_name_stage_opts_t;
enum { CBM_NAME_MEMORY_PART = 64 };

typedef struct {
    char *path;
    const char *reason;
    bool unread; /* could not be opened or read: this may be over in a moment. A folder ends with a slash */
} cbm_name_failure_t;

typedef struct {
    size_t files, symbols, scanned, reused;
    size_t unused_plugin_files, unused_third_party_files;
    uint64_t source_bytes, index_bytes;
    int list_ms, scan_ms, write_ms; /* scan_ms: what is left of it after the listing */
    char *uproject;                 /* the project that was used, absolute; NULL if none */
    char *warnings;                 /* of the file listing, for the user; NULL if none */
    const char *error;              /* why the stage failed */
    bool cancelled;
    bool replaced;                /* there is a new version; else the old one says the same */
    bool too_much;                /* see cbm_name_stage_opts_t.in_memory */
    cbm_name_failure_t *failures; /* files and folders that could not be read, files that broke the scanner */
    size_t failure_count;
} cbm_name_report_t;

/* False: no new index, the old one is untouched. The report must be freed in any case. */
bool cbm_name_stage_run(const cbm_name_stage_opts_t *opts, cbm_name_report_t *report);
void cbm_name_report_free(cbm_name_report_t *report);

#endif
