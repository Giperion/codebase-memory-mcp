/*
 * test_index_supervisor.c — Supervised index workers: how each way to end is
 * classified, which files stay behind, and what the caller learns.
 *
 * The supervisor starts its own executable, so the worker is this test runner:
 * test_main.c acts on the {"__cbm_test_worker":"<mode>"} arguments.
 */
#include "test_framework.h"
#include "test_helpers.h"

#include "cli/progress_sink.h"
#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/compat_thread.h"
#include "foundation/constants.h"
#include "foundation/log.h"
#include "foundation/platform.h"
#include "foundation/profile.h"
#include "mcp/index_supervisor.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── Fixture: a private cache directory, where the worker files go ─── */

enum { SV_PATH_CAP = 1024, SV_READY_MS = 60000 };

typedef struct {
    char cache[SV_PATH_CAP];
    char *saved_cache;
    CBMLogLevel saved_level;
    CBMLogFormat saved_format;
} sv_fixture_t;

static char g_sv_log[CBM_SZ_4K];

/* Keep the supervisor's own events of the parent process. */
static void sv_log_sink(const char *line) {
    size_t used = strlen(g_sv_log);
    if (strstr(line, "index.supervisor.")) {
        (void)snprintf(g_sv_log + used, sizeof(g_sv_log) - used, "%s\n", line);
    }
}

static bool sv_begin(sv_fixture_t *fx) {
    memset(fx, 0, sizeof(*fx));
    (void)snprintf(fx->cache, sizeof(fx->cache), "%s/cbm-supervisor-XXXXXX", cbm_tmpdir());
    if (!cbm_mkdtemp(fx->cache)) {
        return false;
    }
    fx->saved_cache = cbm_env_dup("CBM_CACHE_DIR");
    (void)cbm_setenv("CBM_CACHE_DIR", fx->cache, 1);
    fx->saved_level = cbm_log_get_level();
    fx->saved_format = cbm_log_get_format();
    cbm_log_set_level(CBM_LOG_INFO);
    cbm_log_set_format(CBM_LOG_FORMAT_TEXT);
    g_sv_log[0] = '\0';
    cbm_log_set_sink_ex(sv_log_sink, CBM_LOG_SINK_TEE);
    return true;
}

static void sv_end(sv_fixture_t *fx) {
    cbm_log_set_sink(NULL);
    cbm_log_set_level(fx->saved_level);
    cbm_log_set_format(fx->saved_format);
    if (fx->saved_cache) {
        (void)cbm_setenv("CBM_CACHE_DIR", fx->saved_cache, 1);
    } else {
        (void)cbm_unsetenv("CBM_CACHE_DIR");
    }
    free(fx->saved_cache);
    (void)th_rmtree(fx->cache);
}

static bool sv_wait_file(const char *path) {
    uint64_t deadline = cbm_now_ms() + SV_READY_MS;
    do {
        if (cbm_file_size(path) > 0) {
            return true;
        }
        cbm_usleep(10000);
    } while (cbm_now_ms() < deadline);
    return false;
}

/* Files of the fixture's logs/ directory whose name ends with `suffix`. */
static int sv_count_files(const sv_fixture_t *fx, const char *suffix) {
    char directory[SV_PATH_CAP + 8];
    (void)snprintf(directory, sizeof(directory), "%s/logs", fx->cache);
    cbm_dir_t *dir = cbm_opendir(directory);
    int count = 0;
    cbm_dirent_t *entry;
    while (dir && (entry = cbm_readdir(dir)) != NULL) {
        size_t length = strlen(entry->name);
        size_t tail = strlen(suffix);
        count += length > tail && strcmp(entry->name + length - tail, suffix) == 0;
    }
    if (dir) {
        cbm_closedir(dir);
    }
    return count;
}

typedef struct {
    int delivered;
    bool saw_probe;
    bool saw_discover;
} sv_capture_t;

static void sv_capture_line(const char *line, void *context) {
    sv_capture_t *capture = context;
    capture->delivered++;
    capture->saw_probe = capture->saw_probe || strstr(line, "async worker") != NULL;
    capture->saw_discover = capture->saw_discover || strstr(line, "msg=pipeline.discover") != NULL;
    cbm_progress_sink_fn(line);
}

static int sv_run(const char *mode, cbm_index_worker_result_t *result) {
    char args[128];
    (void)snprintf(args, sizeof(args), "{\"__cbm_test_worker\":\"%s\"}", mode);
    return cbm_index_spawn_worker(args, NULL, NULL, NULL, result);
}

/* ── Tests ──────────────────────────────────────────────────────────── */

/* The production path: a worker indexes a repository and its answer comes back. */
TEST(index_supervisor_worker_indexes_a_repository) {
    sv_fixture_t fx;
    ASSERT_TRUE(sv_begin(&fx));
    ASSERT_EQ(th_write_file(TH_PATH(fx.cache, "repo/a.cpp"), "int f() { return 1; }\n"), 0);
    char args[SV_PATH_CAP + 32];
    (void)snprintf(args, sizeof(args), "{\"repo_path\":\"%s/repo\"}", fx.cache);
    cbm_normalize_path_sep(args);
    cbm_index_worker_result_t result;
    int rc = cbm_index_spawn_worker(args, NULL, NULL, NULL, &result);
    bool indexed = result.response && strstr(result.response, "\"status\":\"indexed\"") != NULL;
    cbm_proc_outcome_t outcome = result.outcome;
    cbm_index_worker_result_free(&result);
    int logs = sv_count_files(&fx, ".log");
    int responses = sv_count_files(&fx, ".response");
    sv_end(&fx);

    ASSERT_EQ(rc, 0);
    ASSERT_EQ(outcome, CBM_PROC_CLEAN);
    ASSERT_TRUE(indexed);
    ASSERT_EQ(logs, 0);
    ASSERT_EQ(responses, 0);
    PASS();
}

TEST(index_supervisor_rejects_missing_arguments) {
    cbm_index_worker_result_t result;
    ASSERT_EQ(cbm_index_spawn_worker(NULL, NULL, NULL, NULL, &result), -1);
    ASSERT_EQ(result.outcome, CBM_PROC_SPAWN_FAILED);
    ASSERT_EQ(cbm_index_spawn_worker("", NULL, NULL, NULL, &result), -1);
    ASSERT_NULL(result.response);
    ASSERT_EQ(cbm_index_spawn_worker("{}", NULL, NULL, NULL, NULL), -1);
    PASS();
}

/* A clean worker's log is removed unless profiling keeps it; a crashed worker's
 * log stays and is named. No response file ever stays. */
TEST(index_supervisor_log_lifecycle_matches_outcome_and_profiling) {
    sv_fixture_t fx;
    ASSERT_TRUE(sv_begin(&fx));
    bool saved_profile = cbm_profile_active;

    cbm_index_worker_result_t clean;
    cbm_profile_active = false;
    int clean_rc = sv_run("clean", &clean);
    int clean_logs = sv_count_files(&fx, ".log");

    cbm_index_worker_result_t profiled;
    cbm_profile_active = true;
    int profile_rc = sv_run("clean", &profiled);
    int profile_logs = sv_count_files(&fx, ".log");
    cbm_profile_active = false;

    cbm_index_worker_result_t crash;
    int crash_rc = sv_run("crash", &crash);
    int crash_logs = sv_count_files(&fx, ".log");
    bool crash_log_named = cbm_file_size(crash.worker_log) > 0;
    cbm_profile_active = saved_profile;
    int responses = sv_count_files(&fx, ".response");
    bool clean_answer = clean.response && strcmp(clean.response, "{\"probe\":\"clean\"}") == 0;
    bool profile_answer = profiled.response != NULL;
    bool crash_answer = crash.response != NULL;
    cbm_index_worker_result_free(&clean);
    cbm_index_worker_result_free(&profiled);
    cbm_index_worker_result_free(&crash);
    sv_end(&fx);

    ASSERT_EQ(clean_rc, 0);
    ASSERT_EQ(clean.outcome, CBM_PROC_CLEAN);
    ASSERT_TRUE(clean_answer);
    ASSERT_EQ(clean_logs, 0);
    ASSERT_STR_EQ(clean.worker_log, "");
    ASSERT_EQ(profile_rc, 0);
    ASSERT_EQ(profiled.outcome, CBM_PROC_CLEAN);
    ASSERT_TRUE(profile_answer);
    ASSERT_EQ(profile_logs, 1);
    ASSERT_EQ(crash_rc, 0);
    ASSERT_TRUE(crash.outcome != CBM_PROC_CLEAN);
    ASSERT_FALSE(crash.response_missing); /* only a CLEAN exit can miss its response */
    ASSERT_FALSE(crash_answer);
    ASSERT_FALSE(crash.supervision_failed);
    ASSERT_EQ(crash_logs, 2);
    ASSERT_TRUE(crash_log_named);
    ASSERT_EQ(responses, 0);
    PASS();
}

/* A worker logs at INFO by default: its progress lines are the heartbeat that
 * resets the quiet timeout. Every line reaches the caller, also those written
 * just before the worker exits, and the progress sink renders them. */
TEST(index_supervisor_forwards_every_log_line_to_the_callback) {
    sv_fixture_t fx;
    ASSERT_TRUE(sv_begin(&fx));
    char *saved_log_level = cbm_env_dup("CBM_LOG_LEVEL");
    (void)cbm_unsetenv("CBM_LOG_LEVEL");
    FILE *progress = tmpfile();
    ASSERT_NOT_NULL(progress);
    cbm_progress_sink_init(progress);

    sv_capture_t capture = {0};
    cbm_index_worker_result_t result;
    int rc = cbm_index_spawn_worker("{\"__cbm_test_worker\":\"heartbeat\"}", sv_capture_line,
                                    &capture, NULL, &result);
    bool answered = result.response != NULL;
    cbm_index_worker_result_free(&result);

    cbm_progress_sink_fini();
    char rendered[1024] = {0};
    rewind(progress);
    (void)fread(rendered, 1, sizeof(rendered) - 1, progress);
    (void)fclose(progress);
    if (saved_log_level) {
        (void)cbm_setenv("CBM_LOG_LEVEL", saved_log_level, 1);
    }
    free(saved_log_level);
    sv_end(&fx);

    ASSERT_EQ(rc, 0);
    ASSERT_EQ(result.outcome, CBM_PROC_CLEAN);
    ASSERT_TRUE(answered);
    ASSERT_GTE(capture.delivered, 3); /* the start header and the probe's two lines */
    ASSERT_TRUE(capture.saw_discover);
    ASSERT_TRUE(capture.saw_probe);
    ASSERT_NOT_NULL(strstr(rendered, "Discovering files (1 found)"));
    PASS();
}

/* #1300: a worker that exits 0 without writing its response. That is a named
 * failure: no response, the log retained, and the last phase the log recorded
 * (incremental.edge_snapshot, not the plain stderr line after it). */
TEST(index_supervisor_clean_exit_without_response_is_named_failure_issue1300) {
    sv_fixture_t fx;
    ASSERT_TRUE(sv_begin(&fx));
    cbm_index_worker_result_t result;
    int rc = sv_run("silent-exit", &result);
    bool log_retained = cbm_file_size(result.worker_log) > 0;
    bool event_named = strstr(g_sv_log, "index.supervisor.no_response") != NULL &&
                       strstr(g_sv_log, "last_phase=incremental.edge_snapshot") != NULL;
    cbm_index_worker_result_free(&result);
    sv_end(&fx);

    ASSERT_EQ(rc, 0);
    ASSERT_EQ(result.outcome, CBM_PROC_CLEAN);
    ASSERT_EQ(result.exit_code, 0);
    ASSERT_TRUE(result.response_missing);
    ASSERT_STR_EQ(result.last_phase, "incremental.edge_snapshot");
    ASSERT_TRUE(log_retained);
    ASSERT_TRUE(event_named);
    PASS();
}

/* #1070, #1130, #1132, #1133, #1145, #1450: six reports of an indexing worker
 * that died leaving "the worker log file is completely empty (0 KB)": the CRT
 * hands a redirected stderr a full buffer, and a terminated process flushes
 * nothing. The log of a failed worker must hold the startup header (version,
 * pid, repo path, arguments) and the line written after it. */
TEST(index_supervisor_killed_worker_log_is_never_empty_and_names_the_run) {
    sv_fixture_t fx;
    ASSERT_TRUE(sv_begin(&fx));
    /* A repo path with a space: the header must survive JSON-escaping intact,
     * because reporters index paths like C:/Users/Some Name/repo. */
    char args[256];
    (void)snprintf(args, sizeof(args),
                   "{\"__cbm_test_worker\":\"buffered-kill\","
                   "\"repo_path\":\"C:/some repo\"}");
    cbm_index_worker_result_t result;
    int rc = cbm_index_spawn_worker(args, NULL, NULL, NULL, &result);

    /* Read the log the way a reporter would: after the worker is gone. */
    char log_text[8192] = {0};
    FILE *log = cbm_fopen(result.worker_log, "rb");
    if (log) {
        (void)fread(log_text, 1, sizeof(log_text) - 1, log);
        (void)fclose(log);
    }
    cbm_index_worker_result_free(&result);
    sv_end(&fx);

    ASSERT_EQ(rc, 0);
    ASSERT_TRUE(result.outcome != CBM_PROC_CLEAN);
    ASSERT_NOT_NULL(strstr(log_text, "\"event\":\"" CBM_INDEX_WORKER_LOG_START_EVENT "\""));
    ASSERT_NOT_NULL(strstr(log_text, "\"version\":\""));
    ASSERT_NOT_NULL(strstr(log_text, "\"pid\":\""));
    ASSERT_NOT_NULL(strstr(log_text, "\"repo_path\":\"C:/some repo\""));
    ASSERT_NOT_NULL(strstr(log_text, "\"args\":\""));
    ASSERT_NOT_NULL(strstr(log_text, "buffered-kill"));
    ASSERT_NOT_NULL(strstr(log_text, "index.worker.buffered_kill_probe"));
    ASSERT_STR_EQ(result.last_phase, "index.worker.buffered_kill_probe");
    PASS();
}

/* A worker that logs nothing for CBM_INDEX_WORKER_TIMEOUT_S seconds is a hang. */
TEST(index_supervisor_silent_worker_is_a_hang) {
    sv_fixture_t fx;
    ASSERT_TRUE(sv_begin(&fx));
    char *saved = cbm_env_dup("CBM_INDEX_WORKER_TIMEOUT_S");
    (void)cbm_setenv("CBM_INDEX_WORKER_TIMEOUT_S", "1", 1);
    cbm_index_worker_result_t result;
    int rc = sv_run("hang-tree", &result);
    bool log_retained = cbm_file_size(result.worker_log) > 0;
    bool answered = result.response != NULL;
    cbm_index_worker_result_free(&result);
    if (saved) {
        (void)cbm_setenv("CBM_INDEX_WORKER_TIMEOUT_S", saved, 1);
    } else {
        (void)cbm_unsetenv("CBM_INDEX_WORKER_TIMEOUT_S");
    }
    free(saved);
    sv_end(&fx);

    ASSERT_EQ(rc, 0);
    ASSERT_EQ(result.outcome, CBM_PROC_HANG);
    ASSERT_FALSE(result.cancellation_requested);
    ASSERT_FALSE(result.supervision_failed);
    ASSERT_FALSE(answered);
    ASSERT_TRUE(log_retained);
    PASS();
}

/* A cancellation requested before the start still ends the worker. */
TEST(index_supervisor_forwards_an_early_cancel) {
    sv_fixture_t fx;
    ASSERT_TRUE(sv_begin(&fx));
    atomic_int cancel;
    atomic_init(&cancel, 1);
    cbm_index_worker_result_t result;
    int rc = cbm_index_spawn_worker("{\"__cbm_test_worker\":\"hang-tree\"}", NULL, NULL, &cancel,
                                    &result);
    bool answered = result.response != NULL;
    cbm_index_worker_result_free(&result);
    sv_end(&fx);

    ASSERT_EQ(rc, 0);
    ASSERT_TRUE(result.cancellation_requested);
    ASSERT_FALSE(result.supervision_failed);
    ASSERT_FALSE(answered);
    PASS();
}

typedef struct {
    atomic_int cancel;
    int rc;
    cbm_index_worker_result_t result;
} sv_job_t;

static void *sv_hang_job(void *context) {
    sv_job_t *job = context;
    job->rc = cbm_index_spawn_worker("{\"__cbm_test_worker\":\"hang-tree\"}", NULL, NULL,
                                     &job->cancel, &job->result);
    return NULL;
}

/* A second worker runs and answers beside a hung one; cancelling the hung one
 * ends only that one. */
TEST(index_supervisor_concurrent_workers_are_isolated) {
    sv_fixture_t fx;
    ASSERT_TRUE(sv_begin(&fx));
    char marker[SV_PATH_CAP + 16];
    (void)snprintf(marker, sizeof(marker), "%s/marker", fx.cache);
    (void)cbm_setenv("CBM_INDEX_MARKER_FILE", marker, 1);

    static sv_job_t job;
    memset(&job, 0, sizeof(job));
    atomic_init(&job.cancel, 0);
    cbm_thread_t thread;
    bool started = cbm_thread_create(&thread, 0, sv_hang_job, &job) == 0;
    bool ready = started && sv_wait_file(marker);

    cbm_index_worker_result_t other;
    int other_rc = sv_run("clean", &other);
    bool other_answered = other.response != NULL;
    int logs_while_running = sv_count_files(&fx, ".log");
    atomic_store(&job.cancel, 1);
    if (started) {
        (void)cbm_thread_join(&thread);
    }
    bool job_answered = job.result.response != NULL;
    bool job_log_retained = cbm_file_size(job.result.worker_log) > 0;
    cbm_index_worker_result_free(&other);
    cbm_index_worker_result_free(&job.result);
    (void)cbm_unsetenv("CBM_INDEX_MARKER_FILE");
    sv_end(&fx);

    ASSERT_TRUE(ready);
    ASSERT_EQ(other_rc, 0);
    ASSERT_EQ(other.outcome, CBM_PROC_CLEAN);
    ASSERT_TRUE(other_answered);
    ASSERT_EQ(logs_while_running, 1); /* the hung worker's own log */
    ASSERT_EQ(job.rc, 0);
    ASSERT_TRUE(job.result.cancellation_requested);
    ASSERT_FALSE(job.result.supervision_failed);
    ASSERT_FALSE(job_answered);
    ASSERT_TRUE(job_log_retained);
    PASS();
}

SUITE(index_supervisor) {
    RUN_TEST(index_supervisor_worker_indexes_a_repository);
    RUN_TEST(index_supervisor_rejects_missing_arguments);
    RUN_TEST(index_supervisor_log_lifecycle_matches_outcome_and_profiling);
    RUN_TEST(index_supervisor_forwards_every_log_line_to_the_callback);
    RUN_TEST(index_supervisor_clean_exit_without_response_is_named_failure_issue1300);
    RUN_TEST(index_supervisor_killed_worker_log_is_never_empty_and_names_the_run);
    RUN_TEST(index_supervisor_silent_worker_is_a_hang);
    RUN_TEST(index_supervisor_forwards_an_early_cancel);
    RUN_TEST(index_supervisor_concurrent_workers_are_isolated);
}
