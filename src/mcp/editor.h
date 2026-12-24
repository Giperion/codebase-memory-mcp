/* The methods "editor/..." of the server: what an editor asks, see docs/EDITOR.md. They are no
 * tools: no agent sees them. */
#ifndef CBM_EDITOR_H
#define CBM_EDITOR_H

#include "mcp/mcp_names.h"
#include "mcp/mcp_update.h"

#include <stdatomic.h>

typedef struct cbm_editor cbm_editor_t; /* remembers the open project and its files */

typedef enum {
    CBM_EDITOR_JOB_NONE = 0,
    CBM_EDITOR_JOB_RUNNING,
    CBM_EDITOR_JOB_DONE,
    CBM_EDITOR_JOB_FAILED
} cbm_editor_job_t;

/* What the server lends for one request. */
typedef struct {
    cbm_name_cache_t *names;
    cbm_index_updates_t *updates; /* NULL: the index is not kept up to date */
    const atomic_int *cancelled;
    void *server;
    /* Runs index_repository with these arguments in the background; its result, free() it. */
    char *(*index)(void *server, const char *args);
    /* The last index job of a project: since when it runs, or what it failed with (valid until the
     * next job). */
    cbm_editor_job_t (*job)(void *server, const char *project, uint64_t *since_ms, const char **error);
} cbm_editor_host_t;

enum { CBM_EDITOR_BAD_PARAMS = -32602, CBM_EDITOR_NO_INDEX = -32001, CBM_EDITOR_NO_ANSWER = -32002 };
typedef struct {
    int code; /* 0 = none */
    char *message;
} cbm_editor_error_t;

cbm_editor_t *cbm_editor_new(void);
void cbm_editor_free(cbm_editor_t *editor);

/* The result of the request as JSON, free() it. NULL: *error, free() its message. Its code is 0 if
 * there is no such method. */
char *cbm_editor_answer(cbm_editor_t *editor, const cbm_editor_host_t *host, const char *method, const char *params,
                        cbm_editor_error_t *error);

#endif
