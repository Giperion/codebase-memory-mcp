/*
 * index_supervisor.h — run index_repository in a supervised worker subprocess.
 *
 * A single pathological file can hard-crash (access violation / stack overflow /
 * abort) or hang the native indexer, which would take down the whole MCP server
 * or CLI. The supervisor runs the actual index in a CHILD process (this same
 * binary re-invoked with `cli --index-worker …`), waits for it, and classifies
 * how it ended. A crash/hang is contained to the child; the parent survives and
 * reports it instead of dying.
 *
 * This module owns only the spawn/reap MECHANISM and the worker-role state. The
 * MCP handler (mcp.c) owns the gate placement and the response building, so this
 * module has no dependency on the response format.
 *
 * Recursion is prevented by an argv flag (`--index-worker`), never an ambient
 * env var.
 */
#ifndef CBM_INDEX_SUPERVISOR_H
#define CBM_INDEX_SUPERVISOR_H

#include <stdbool.h>
#include <stdatomic.h>

#include "foundation/crash_marker.h"
#include "foundation/subprocess.h" /* cbm_proc_outcome_t */

/* Worker-role state, set once from main.c when this process was spawned as a
 * supervised worker. When active, indexing must run in-process (the gate must
 * NOT re-supervise). */
void cbm_index_set_worker_role(bool is_worker);
bool cbm_index_worker_active(void);

/* Event name of the worker log's startup header. Shared with the tests so the
 * contract has exactly one spelling. */
#define CBM_INDEX_WORKER_LOG_START_EVENT "index.worker.start"

/* Worker-side: open the worker log for post-mortem use. Call this FIRST in a
 * worker process, before any indexing work. The stream becomes crash-durable
 * (see cbm_log_set_crash_durable), so a crash or a hang cannot swallow what was
 * written, and a startup header (version, pid, repo path and the worker's own
 * arguments) is written and flushed synchronously, so even a worker that dies
 * before its first unit of work is identifiable. */
void cbm_index_worker_log_begin(const char *args_json, const char *repo_path);

/* Worker-side: the files in work are noted beside the response file from now on, so that the
 * supervisor can tell which one broke the process. */
void cbm_index_worker_mark_files(const char *response_path);

/* The files the graph stage must leave out because they broke an earlier attempt:
 * [{"path":...,"phase":"crash"|"hang"}], set by the supervisor. */
#define CBM_INDEX_BAD_FILES_ARG "_cbm_bad_files"

/* Host marking (#845): the supervisor gate is OPT-IN per process. Only the real
 * codebase-memory-mcp binary calls this, first thing in main(). EMBEDDERS of
 * cbm_mcp_handle_tool (test binaries, future library users) never call it, so
 * they index in-process by default: a test binary re-invoked as
 * `<self> cli --index-worker …` would ignore those args and re-run its suites. */
void cbm_index_supervisor_mark_host(void);

/* True when handle_index_repository must wrap the run in a supervised child:
 * this process called cbm_index_supervisor_mark_host() (i.e. it IS the real
 * binary, not an embedder) and is not itself a worker. */
bool cbm_index_supervisor_should_wrap(void);

typedef struct {
    cbm_proc_outcome_t outcome; /* how the worker ended */
    int exit_code;              /* worker exit code */
    bool cancellation_requested;
    bool supervision_failed; /* the worker's process tree could not be reaped */
    /* #1300: the worker exited CLEAN but wrote no response (an empty or
     * unreadable response file). A contained failure, never a success: the
     * response stays NULL. */
    bool response_missing;
    /* Set for every worker that did not deliver a response: the retained worker
     * log and the last structured event it recorded ("unknown" when it holds
     * none), so the report says where the run stopped. */
    char last_phase[128];
    char worker_log[4096];
    /* After a crash or a hang: the files that were in work, the most suspicious first. */
    cbm_crash_mark_t *marks;
    size_t mark_count;
    char *response; /* the worker's result string, only after an uncancelled CLEAN exit;
                     * caller-owned, see cbm_index_worker_result_free */
} cbm_index_worker_result_t;

/* Spawn `<self> cli --index-worker index_repository <args_json> --response-out
 * <tmp>`, supervise it (quiet-timeout for hangs), wait for its whole process
 * tree, and classify how it ended. On a clean exit, result->response holds the
 * worker's response string (read from the temp file).
 *
 * log_callback (may be NULL) receives every completed worker log line on the
 * calling thread. A nonzero *cancel_requested (may be NULL) terminates the
 * worker; the call still returns only after it is gone.
 *
 * Returns 0 if a worker ran, or -1 if no child was spawned
 * (result->outcome == CBM_PROC_SPAWN_FAILED). */
int cbm_index_spawn_worker(const char *args_json, cbm_proc_log_cb log_callback, void *log_context,
                           const atomic_int *cancel_requested, cbm_index_worker_result_t *result);

void cbm_index_worker_result_free(cbm_index_worker_result_t *result);

#endif /* CBM_INDEX_SUPERVISOR_H */
