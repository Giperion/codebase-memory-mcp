/*
 * index_supervisor.c — see index_supervisor.h.
 */
#include "index_supervisor.h"

#include "cli/cli.h" /* cbm_cli_get_version */
#include "foundation/compat.h"
#include "foundation/compat_fs.h" /* cbm_mkdir_p, cbm_fopen */
#include "foundation/constants.h"
#include "foundation/log.h"
#include "foundation/platform.h" /* cbm_resolve_cache_dir, cbm_env_long */
#include "foundation/profile.h"  /* cbm_profile_active (keep worker log under CBM_PROFILE) */

#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

/* ── Worker-role state ────────────────────────────────────────────── */

static bool g_worker_active = false;

void cbm_index_set_worker_role(bool is_worker) {
    g_worker_active = is_worker;
}

bool cbm_index_worker_active(void) {
    return g_worker_active;
}

void cbm_index_worker_log_begin(const char *args_json, const char *repo_path) {
    /* Durability first, header second: if the header itself is the last thing
     * this process ever manages to write, it must already be on disk. */
    cbm_log_set_crash_durable(true);
    char pid_text[CBM_SZ_32];
    (void)snprintf(pid_text, sizeof(pid_text), "%lu", (unsigned long)GetCurrentProcessId());
    /* A control record, not an info line: a user who set CBM_LOG_LEVEL to warn
     * or error would otherwise get an empty log. JSON-encoded, so a repo path
     * with spaces or a quote survives. */
    cbm_log_control(CBM_INDEX_WORKER_LOG_START_EVENT, "version", cbm_cli_get_version(), "pid",
                    pid_text, "repo_path", repo_path ? repo_path : "", "args",
                    args_json ? args_json : "");
    (void)fflush(stderr);
}

static bool marker_path(const char *response_path, char *out, size_t cap) {
    int len = snprintf(out, cap, "%s.marks", response_path);
    return len > 0 && (size_t)len < cap;
}

void cbm_index_worker_mark_files(const char *response_path) {
    char path[CBM_SZ_4K];
    if (!marker_path(response_path, path, sizeof(path)) || !cbm_crash_marker_open(path)) {
        cbm_log_warn("index.worker.no_marks", "effect",
                     "a file that crashes the worker is not found");
    }
}

/* #845: opt-in host mark — see the header. Set once from the real binary's
 * main(); embedders never set it, so should_wrap() stays false for them. */
static bool g_host_marked = false;

void cbm_index_supervisor_mark_host(void) {
    g_host_marked = true;
}

bool cbm_index_supervisor_should_wrap(void) {
    return g_host_marked && !g_worker_active;
}

/* ── Spawn / reap ─────────────────────────────────────────────────── */

/* Quiet-timeout (ms) for a supervised worker: killed + reported as a hang if it
 * emits no NEW log line within the window. This is a NO-PROGRESS timeout — every
 * completed log line the worker tails (per-batch parallel.extract.progress every
 * 10 files, plus each pass boundary) resets it — NOT a total-time cap, so a large
 * repo that keeps making progress is never falsely killed. Default: 15 min (a
 * genuinely stuck file emits nothing, so this fires only on a real hang). The
 * CBM_INDEX_WORKER_TIMEOUT_S override is in seconds. */
static int worker_quiet_timeout_ms(void) {
    enum { DEFAULT_QUIET_TIMEOUT_MS = 900000 }; /* 15 min with no progress */
    enum { MS_PER_SECOND = 1000 };
    char timeout_seconds[CBM_SZ_32] = {0};
    long s = 0;
    /* The upper test only stops the seconds-to-ms multiply from overflowing an
     * int. It sets no policy: a longer timeout than the default is still fine. */
    if (cbm_env_long("CBM_INDEX_WORKER_TIMEOUT_S", &s) && s > 0 && s <= INT_MAX / MS_PER_SECOND) {
        return (int)(s * MS_PER_SECOND);
    }
    /* An unreadable value is reported before it is dropped. */
    if (cbm_safe_getenv("CBM_INDEX_WORKER_TIMEOUT_S", timeout_seconds, sizeof(timeout_seconds),
                        NULL) &&
        timeout_seconds[0]) {
        cbm_log_warn("index.supervisor.worker_timeout_ignored", "value", timeout_seconds, "action",
                     "using_default");
    }
    return DEFAULT_QUIET_TIMEOUT_MS;
}

/* Read the worker's complete response file. NULL when it is empty (the worker
 * never wrote its result) or unreadable. */
static char *slurp_worker_response(const char *path) {
    FILE *f = cbm_fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    long n = fseek(f, 0, SEEK_END) == 0 ? ftell(f) : -1;
    char *buf = n > 0 && fseek(f, 0, SEEK_SET) == 0 ? (char *)malloc((size_t)n + 1) : NULL;
    if (buf) {
        size_t rd = fread(buf, 1, (size_t)n, f);
        if (rd == (size_t)n && !ferror(f)) {
            buf[rd] = '\0';
        } else {
            free(buf);
            buf = NULL;
        }
    }
    (void)fclose(f);
    return buf;
}

enum {
    WORKER_LOG_TAIL_BYTES = 64 * 1024, /* last-phase scan window: bounded, never the whole log */
    WORKER_LOG_LINE_CAP = 1024,
};

/* Copy the event name of one structured log line ("level=... msg=<event> ..."
 * or {"level":...,"event":"<event>",...}) into out. False for any other line
 * (plain stderr text, a truncated fragment). */
static bool worker_log_line_event(const char *line, char *out, size_t out_size) {
    static const char text_key[] = " msg=";
    static const char json_key[] = "\"event\":\"";
    const char *start = NULL;
    char stop = ' ';
    if (strncmp(line, "level=", strlen("level=")) == 0) {
        const char *msg = strstr(line, text_key);
        start = msg ? msg + strlen(text_key) : NULL;
    } else if (strncmp(line, "{\"level\":", strlen("{\"level\":")) == 0) {
        const char *event = strstr(line, json_key);
        start = event ? event + strlen(json_key) : NULL;
        stop = '"';
    }
    if (!start) {
        return false;
    }
    size_t length = 0;
    while (start[length] && start[length] != stop && start[length] != '\n' &&
           start[length] != '\r') {
        length++;
    }
    if (length == 0 || length >= out_size) {
        return false;
    }
    memcpy(out, start, length);
    out[length] = '\0';
    return true;
}

/* #1300: the last structured event the worker logged before it exited — the
 * phase it reached. Scans only the log's final WORKER_LOG_TAIL_BYTES. */
static void worker_log_last_phase(const char *log_path, char *out, size_t out_size) {
    (void)snprintf(out, out_size, "%s", "unknown");
    FILE *log = cbm_fopen(log_path, "rb");
    if (!log) {
        return;
    }
    if (fseek(log, 0, SEEK_END) == 0) {
        long size = ftell(log);
        long from = size > WORKER_LOG_TAIL_BYTES ? size - WORKER_LOG_TAIL_BYTES : 0;
        if (size >= 0 && fseek(log, from, SEEK_SET) == 0) {
            char line[WORKER_LOG_LINE_CAP];
            char event[CBM_SZ_128];
            while (fgets(line, sizeof(line), log)) {
                if (worker_log_line_event(line, event, sizeof(event))) {
                    (void)snprintf(out, out_size, "%s", event);
                }
            }
        }
    }
    (void)fclose(log);
}

enum {
    INDEX_WORKER_PATH_CAP = CBM_SZ_4K,
    INDEX_WORKER_POLL_NS = 10000000,
};

/* <cache_dir>/logs/index-worker-<pid>-<seq>.<extension>: unique per attempt, so
 * a background index and a foreground one never share a file. */
static bool worker_file_path(char out[INDEX_WORKER_PATH_CAP], unsigned long sequence,
                             const char *extension) {
    const char *cache_dir = cbm_resolve_cache_dir();
    if (!cache_dir) {
        return false;
    }
    char directory[INDEX_WORKER_PATH_CAP];
    int written = snprintf(directory, sizeof(directory), "%s/logs", cache_dir);
    if (written <= 0 || written >= (int)sizeof(directory) || !cbm_mkdir_p(directory, 0700)) {
        return false;
    }
    written = snprintf(out, INDEX_WORKER_PATH_CAP, "%s/index-worker-%lu-%lu.%s", directory,
                       (unsigned long)GetCurrentProcessId(), sequence, extension);
    return written > 0 && written < INDEX_WORKER_PATH_CAP;
}

/* UTF-8 path of the running executable. */
static bool worker_self_path(char out[INDEX_WORKER_PATH_CAP]) {
    wchar_t wide[INDEX_WORKER_PATH_CAP];
    DWORD length = GetModuleFileNameW(NULL, wide, INDEX_WORKER_PATH_CAP);
    return length > 0 && length < INDEX_WORKER_PATH_CAP &&
           WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, -1, out, INDEX_WORKER_PATH_CAP,
                               NULL, NULL) > 0;
}

static void worker_wait(cbm_subprocess_t *process, const atomic_int *cancel_requested,
                        cbm_proc_result_t *result) {
    bool cancellation_forwarded = false;
    for (;;) {
        if (!cancellation_forwarded && cancel_requested &&
            atomic_load_explicit(cancel_requested, memory_order_acquire) != 0) {
            cancellation_forwarded = cbm_subprocess_request_cancel(process);
        }
        if (cbm_subprocess_poll(process, result) == CBM_PROC_POLL_TERMINAL) {
            return;
        }
        const struct timespec pause = {0, INDEX_WORKER_POLL_NS};
        (void)cbm_nanosleep(&pause, NULL);
    }
}

static void worker_log_outcome(const cbm_index_worker_result_t *result, const char *log_path) {
    char exit_text[CBM_SZ_16];
    (void)snprintf(exit_text, sizeof(exit_text), "%d", result->exit_code);
    const char *outcome = cbm_proc_outcome_str(result->outcome);
    cbm_log_info("index.supervisor.reap", "outcome", outcome, "exit_code", exit_text);
    if (result->supervision_failed) {
        cbm_log_error("index.supervisor.containment_failed", "outcome", outcome, "log", log_path);
    } else if (result->cancellation_requested) {
        cbm_log_warn("index.supervisor.worker_cancelled", "outcome", outcome, "log", log_path);
    } else if (result->response_missing) {
        /* #1300: keep and name the log — it is the only record of the run. */
        cbm_log_error("index.supervisor.no_response", "exit_code", exit_text, "last_phase",
                      result->last_phase, "log", log_path);
    } else if (result->outcome != CBM_PROC_CLEAN) {
        cbm_log_warn("index.supervisor.worker_failed", "outcome", outcome, "exit_code", exit_text,
                     "last_phase", result->last_phase, "log", log_path);
    } else if (cbm_profile_active) {
        cbm_log_info("index.supervisor.profile_log", "log", log_path);
    } else {
        (void)cbm_unlink(log_path);
    }
}

static void collect_marks(cbm_index_worker_result_t *result, const char *response_path) {
    enum { MAX_MARKS = 256 };
    char path[CBM_SZ_4K + 8];
    if (!marker_path(response_path, path, sizeof(path))) {
        return;
    }
    if (result->outcome == CBM_PROC_CRASH || result->outcome == CBM_PROC_HANG) {
        result->marks = calloc(MAX_MARKS, sizeof(*result->marks));
        result->mark_count =
            result->marks ? cbm_crash_marker_read(path, result->marks, MAX_MARKS) : 0;
    }
    (void)cbm_unlink(path);
}

int cbm_index_spawn_worker(const char *args_json, cbm_proc_log_cb log_callback, void *log_context,
                           const atomic_int *cancel_requested, cbm_index_worker_result_t *result) {
    if (!result) {
        return -1;
    }
    memset(result, 0, sizeof(*result));
    result->outcome = CBM_PROC_SPAWN_FAILED;
    result->exit_code = -1;
    if (!args_json || !args_json[0]) {
        return -1;
    }

    static atomic_ulong spawn_sequence = 0;
    unsigned long sequence = atomic_fetch_add_explicit(&spawn_sequence, 1, memory_order_relaxed);
    char self[INDEX_WORKER_PATH_CAP];
    char response_path[INDEX_WORKER_PATH_CAP];
    char log_path[INDEX_WORKER_PATH_CAP];
    if (!worker_self_path(self)) {
        cbm_log_error("index.supervisor.no_self_path", "action", "fail_closed");
        return -1;
    }
    if (!worker_file_path(response_path, sequence, "response") ||
        !worker_file_path(log_path, sequence, "log")) {
        cbm_log_error("index.supervisor.artifact_create_failed", "action", "fail_closed");
        return -1;
    }
    /* A file left by an earlier process with the same id is not this result. */
    (void)cbm_unlink(response_path);

    const char *argv[] = {
        self,          "cli", "--index-worker", "index_repository", args_json, "--response-out",
        response_path, NULL};
    cbm_proc_opts_t options = {0};
    options.bin = self;
    options.argv = argv;
    options.log_file = log_path;
    options.on_log_line = log_callback;
    options.log_ud = log_context;
    options.quiet_timeout_ms = worker_quiet_timeout_ms();
    cbm_subprocess_t *process = NULL;
    if (cbm_subprocess_spawn(&options, &process) != 0) {
        (void)cbm_unlink(log_path);
        cbm_log_error("index.supervisor.spawn_failed", "action", "fail_closed");
        return -1;
    }
    cbm_proc_result_t process_result = {0};
    worker_wait(process, cancel_requested, &process_result);
    cbm_subprocess_destroy(process);

    result->outcome = process_result.outcome;
    result->exit_code = process_result.exit_code;
    result->cancellation_requested = process_result.cancellation_requested;
    result->supervision_failed = process_result.supervision_failed || !process_result.tree_quiesced;
    if (result->outcome == CBM_PROC_CLEAN && !result->cancellation_requested &&
        !result->supervision_failed) {
        result->response = slurp_worker_response(response_path);
        result->response_missing = !result->response;
    }
    if (!result->response) {
        worker_log_last_phase(log_path, result->last_phase, sizeof(result->last_phase));
        (void)snprintf(result->worker_log, sizeof(result->worker_log), "%s", log_path);
    }
    collect_marks(result, response_path);
    (void)cbm_unlink(response_path);
    worker_log_outcome(result, log_path);
    return 0;
}

void cbm_index_worker_result_free(cbm_index_worker_result_t *result) {
    if (result) {
        free(result->marks);
        result->marks = NULL;
        result->mark_count = 0;
        free(result->response);
        result->response = NULL;
    }
}
