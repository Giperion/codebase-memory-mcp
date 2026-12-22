/*
 * test_subprocess.c — foundation/subprocess: spawn + supervise + classify.
 *
 * The children are this test executable itself, started in a TEST_ROLE.
 */
#include "test_framework.h"
#include "test_helpers.h"
#include "../src/foundation/subprocess.h"
#include "../src/foundation/compat.h"
#include "../src/foundation/platform.h"
#include "../src/foundation/compat_fs.h"
#include "../src/foundation/git_env.h"
#include "../src/foundation/win_utf8.h"

#include <fcntl.h>
#include <io.h>
#include <limits.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

/* ── Pure classifier ──────────────────────────────────────────────────────── */

TEST(subprocess_classify_clean) {
    ASSERT_EQ(cbm_proc_classify(0, false), CBM_PROC_CLEAN);
    PASS();
}

TEST(subprocess_classify_exit_nonzero) {
    ASSERT_EQ(cbm_proc_classify(3, false), CBM_PROC_EXIT_NONZERO);
    ASSERT_EQ(cbm_proc_classify(127, false), CBM_PROC_EXIT_NONZERO);
    PASS();
}

/* Exception exit codes classify as CRASH: 0xC0000005 = access violation,
 * 0xC00000FD = stack overflow, 0xC000001D = illegal instruction. Ctrl-C is not
 * a crash. */
TEST(subprocess_classify_windows_crash_codes) {
    ASSERT_EQ(cbm_proc_classify((int)0xC0000005u, false), CBM_PROC_CRASH);
    ASSERT_EQ(cbm_proc_classify((int)0xC00000FDu, false), CBM_PROC_CRASH);
    ASSERT_EQ(cbm_proc_classify((int)0xC000001Du, false), CBM_PROC_CRASH);
    ASSERT_EQ(cbm_proc_classify((int)0xC000013Au, false), CBM_PROC_KILLED);
    PASS();
}

/* timed_out dominates the exit code: a child killed for hanging is HANG. */
TEST(subprocess_classify_timeout_dominates) {
    ASSERT_EQ(cbm_proc_classify(-1, true), CBM_PROC_HANG);
    ASSERT_EQ(cbm_proc_classify(0, true), CBM_PROC_HANG);
    PASS();
}

TEST(subprocess_outcome_str) {
    ASSERT_STR_EQ(cbm_proc_outcome_str(CBM_PROC_CLEAN), "clean");
    ASSERT_STR_EQ(cbm_proc_outcome_str(CBM_PROC_CRASH), "crash");
    ASSERT_STR_EQ(cbm_proc_outcome_str(CBM_PROC_HANG), "hang");
    ASSERT_STR_EQ(cbm_proc_outcome_str(CBM_PROC_EXIT_NONZERO), "exit_nonzero");
    ASSERT_STR_EQ(cbm_proc_outcome_str(CBM_PROC_KILLED), "killed");
    PASS();
}

/* ── The child ────────────────────────────────────────────────────────────── */

static BOOL WINAPI child_ignore_ctrl(DWORD event) {
    (void)event;
    return TRUE;
}

static int child_sleep_forever(void) {
    for (;;) {
        Sleep(100);
    }
}

/* Start a grandchild that also ignores the polite request to stop, then record
 * both process ids. */
static bool child_start_grandchild(const char *pid_path) {
    char command[1200];
    (void)snprintf(command, sizeof(command), "\"%s\" subprocess_child ignore", cbm_test_program_path);
    STARTUPINFOA startup = {.cb = sizeof(startup)};
    PROCESS_INFORMATION child;
    if (!CreateProcessA(NULL, command, NULL, NULL, FALSE, 0, NULL, NULL, &startup, &child)) {
        return false;
    }
    char temporary[1200];
    (void)snprintf(temporary, sizeof(temporary), "%s.tmp", pid_path);
    char pids[64];
    (void)snprintf(pids, sizeof(pids), "%lu %lu", GetCurrentProcessId(), child.dwProcessId);
    return th_write_file(temporary, pids) == 0 && cbm_rename_replace(temporary, pid_path) == 0;
}

/* subprocess_child <mode> [argument] */
TEST_ROLE(subprocess_child) {
    const char *mode = argc > 2 ? argv[2] : "";
    const char *argument = argc > 3 ? argv[3] : "";
    if (strcmp(mode, "exit") == 0) {
        return atoi(argument);
    }
    if (strcmp(mode, "crash") == 0) {
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
        *(volatile int *)NULL = 1;
    }
    if (strcmp(mode, "lines") == 0) {
        /* line-0 .. line-<n-1>, the last one without a newline */
        int count = atoi(argument);
        for (int i = 0; i < count; i++) {
            printf(i + 1 < count ? "line-%d\n" : "line-%d", i);
        }
        return 0;
    }
    if (strcmp(mode, "git-env") == 0) {
        /* 0: no repository-local git variable, the unrelated one kept */
        const char *keep = getenv("CBM_GITENV_KEEP");
        if (!keep || strcmp(keep, "kept") != 0) {
            return 4;
        }
        for (int i = 0; i < CBM_GIT_REPO_ENV_VAR_COUNT; i++) {
            if (getenv(cbm_git_repo_env_vars[i])) {
                return 3;
            }
        }
        puts("probe");
        return 0;
    }
    if (strcmp(mode, "hang") == 0) {
        return child_sleep_forever();
    }
    if (strcmp(mode, "ignore") == 0) {
        SetConsoleCtrlHandler(child_ignore_ctrl, TRUE);
        return child_sleep_forever();
    }
    if (strcmp(mode, "tree") == 0) {
        SetConsoleCtrlHandler(child_ignore_ctrl, TRUE);
        return child_start_grandchild(argument) ? child_sleep_forever() : 98;
    }
    if (strcmp(mode, "orphan") == 0) {
        /* the root ends, its descendant does not */
        return child_start_grandchild(argument) ? 7 : 98;
    }
    return 99;
}

/* ── cbm_subprocess_run ───────────────────────────────────────────────────── */

static cbm_proc_result_t run_child(const char *mode, const char *argument, int quiet_timeout_ms) {
    const char *argv[] = {cbm_test_program_path, "subprocess_child", mode, argument, NULL};
    cbm_proc_opts_t opts = {
        .bin = cbm_test_program_path, .argv = argv, .quiet_timeout_ms = quiet_timeout_ms};
    cbm_proc_result_t result;
    (void)cbm_subprocess_run(&opts, &result);
    return result;
}

TEST(subprocess_run_clean) {
    cbm_proc_result_t r = run_child("exit", "0", 0);
    ASSERT_EQ(r.outcome, CBM_PROC_CLEAN);
    ASSERT_EQ(r.exit_code, 0);
    PASS();
}

TEST(subprocess_run_exit_nonzero) {
    cbm_proc_result_t r = run_child("exit", "7", 0);
    ASSERT_EQ(r.outcome, CBM_PROC_EXIT_NONZERO);
    ASSERT_EQ(r.exit_code, 7);
    PASS();
}

/* A child that dies of an access violation must classify as CRASH — NOT
 * exit_nonzero and NOT killed: the supervisor reports the two differently. */
TEST(subprocess_run_crash_is_crash) {
    cbm_proc_result_t r = run_child("crash", "", 0);
    ASSERT_EQ(r.outcome, CBM_PROC_CRASH);
    ASSERT_EQ((unsigned)r.exit_code, 0xC0000005u);
    PASS();
}

/* A child that makes no progress within the quiet-timeout is killed and reported
 * as HANG — the sibling failure mode of a crash. */
TEST(subprocess_run_hang_is_hang) {
    cbm_proc_result_t r = run_child("hang", "", 300);
    ASSERT_EQ(r.outcome, CBM_PROC_HANG);
    ASSERT_TRUE(r.tree_quiesced);
    PASS();
}

/* A spawn of a non-existent binary fails cleanly (no child), not a crash. */
TEST(subprocess_run_spawn_failure) {
    cbm_proc_opts_t opts = {.bin = "C:/nonexistent/cbm-no-such-binary.exe"};
    cbm_proc_result_t r;
    ASSERT_EQ(cbm_subprocess_run(&opts, &r), -1);
    ASSERT_EQ(r.outcome, CBM_PROC_SPAWN_FAILED);
    PASS();
}

/* A reused result must not expose the previous run when validation rejects the
 * next spawn before a process exists. */
TEST(subprocess_run_null_bin_rejected) {
    cbm_proc_opts_t opts = {0};
    cbm_proc_result_t r = {.outcome = CBM_PROC_CLEAN, .tree_quiesced = true, .forced = true};
    ASSERT_EQ(cbm_subprocess_run(&opts, &r), -1);
    ASSERT_EQ(r.outcome, CBM_PROC_SPAWN_FAILED);
    ASSERT_EQ(r.exit_code, -1);
    ASSERT_FALSE(r.tree_quiesced);
    ASSERT_FALSE(r.forced);
    PASS();
}

/* ── Nonblocking handle + whole-tree cancellation ─────────────────────────── */

static bool poll_until_terminal(cbm_subprocess_t *process, uint64_t timeout_ms,
                                cbm_proc_result_t *result) {
    uint64_t deadline = cbm_now_ms() + timeout_ms;
    do {
        cbm_proc_poll_t state = cbm_subprocess_poll(process, result);
        if (state != CBM_PROC_POLL_RUNNING) {
            return state == CBM_PROC_POLL_TERMINAL;
        }
        Sleep(1);
    } while (cbm_now_ms() < deadline);
    return false;
}

static int spawn_child(const char *mode, const char *argument, cbm_proc_opts_t opts,
                       cbm_subprocess_t **process) {
    const char *argv[] = {cbm_test_program_path, "subprocess_child", mode, argument, NULL};
    opts.bin = cbm_test_program_path;
    opts.argv = argv;
    return cbm_subprocess_spawn(&opts, process);
}

TEST(subprocess_spawn_returns_while_child_is_running) {
    cbm_subprocess_t *process = NULL;
    ASSERT_EQ(spawn_child("hang", "", (cbm_proc_opts_t){.cancel_grace_ms = 100}, &process), 0);
    ASSERT_NOT_NULL(process);
    cbm_proc_result_t result;
    cbm_proc_poll_t first_poll = cbm_subprocess_poll(process, &result);
    bool cancel_accepted = cbm_subprocess_request_cancel(process);
    bool terminal = poll_until_terminal(process, 5000, &result);
    cbm_subprocess_destroy(process);

    ASSERT_EQ(first_poll, CBM_PROC_POLL_RUNNING);
    ASSERT_TRUE(cancel_accepted);
    ASSERT_TRUE(terminal);
    ASSERT_TRUE(result.cancellation_requested);
    ASSERT_TRUE(result.tree_quiesced);
    PASS();
}

TEST(subprocess_natural_completion_is_cached_across_polls) {
    cbm_subprocess_t *process = NULL;
    ASSERT_EQ(spawn_child("exit", "7", (cbm_proc_opts_t){0}, &process), 0);
    cbm_proc_result_t first;
    ASSERT_TRUE(poll_until_terminal(process, 10000, &first));
    cbm_proc_result_t second;
    cbm_proc_poll_t second_poll = cbm_subprocess_poll(process, &second);
    bool late_cancel = cbm_subprocess_request_cancel(process);
    cbm_proc_result_t third;
    cbm_proc_poll_t third_poll = cbm_subprocess_poll(process, &third);
    cbm_subprocess_destroy(process);

    ASSERT_EQ(first.outcome, CBM_PROC_EXIT_NONZERO);
    ASSERT_EQ(first.exit_code, 7);
    ASSERT_FALSE(first.cancellation_requested);
    ASSERT_FALSE(first.forced);
    ASSERT_TRUE(first.tree_quiesced);
    ASSERT_FALSE(late_cancel); /* too late to change a finished run */
    ASSERT_EQ(second_poll, CBM_PROC_POLL_TERMINAL);
    ASSERT_EQ(third_poll, CBM_PROC_POLL_TERMINAL);
    const cbm_proc_result_t *again[] = {&second, &third};
    for (int i = 0; i < 2; i++) {
        ASSERT_EQ(again[i]->outcome, first.outcome);
        ASSERT_EQ(again[i]->exit_code, first.exit_code);
        ASSERT_EQ(again[i]->cancellation_requested, first.cancellation_requested);
        ASSERT_EQ(again[i]->forced, first.forced);
        ASSERT_EQ(again[i]->tree_quiesced, first.tree_quiesced);
    }
    PASS();
}

/* A child and a grandchild, both deaf to Ctrl-Break: only the Job Object ends
 * them. The handles are opened while both run, so a reused process id cannot
 * fake the verdict. */
typedef struct {
    char dir[1024];
    cbm_subprocess_t *process;
    HANDLE members[2];
    bool ready;
} tree_t;

static bool tree_start(tree_t *tree, const char *mode, cbm_proc_opts_t opts) {
    memset(tree, 0, sizeof(*tree));
    const char *dir = th_mktempdir("cbm-sp-tree");
    if (!dir) {
        return false;
    }
    (void)snprintf(tree->dir, sizeof(tree->dir), "%s", dir);
    char pid_path[1200];
    (void)snprintf(pid_path, sizeof(pid_path), "%s/pids", dir);
    if (spawn_child(mode, pid_path, opts, &tree->process) != 0) {
        return false;
    }
    unsigned long pids[2] = {0, 0};
    uint64_t deadline = cbm_now_ms() + 20000U;
    while (pids[1] == 0 && cbm_now_ms() < deadline) {
        FILE *file = cbm_fopen(pid_path, "rb");
        if (file) {
            (void)fscanf(file, "%lu %lu", &pids[0], &pids[1]);
            (void)fclose(file);
        } else {
            Sleep(5);
        }
    }
    for (int i = 0; i < 2; i++) {
        tree->members[i] = OpenProcess(SYNCHRONIZE, FALSE, pids[i]);
    }
    tree->ready = pids[1] != 0 && tree->members[1] != NULL;
    return tree->ready;
}

/* Waits for the end of the run and releases everything. True when the run became
 * terminal and neither process survived it. */
static bool tree_finish(tree_t *tree, uint64_t timeout_ms, cbm_proc_result_t *result) {
    bool gone = tree->process && poll_until_terminal(tree->process, timeout_ms, result);
    for (int i = 0; i < 2; i++) {
        if (tree->members[i]) {
            gone = WaitForSingleObject(tree->members[i], gone ? 2000 : 0) == WAIT_OBJECT_0 && gone;
            CloseHandle(tree->members[i]);
        }
    }
    if (tree->process) {
        cbm_subprocess_destroy(tree->process);
    }
    (void)th_rmtree(tree->dir);
    return gone;
}

TEST(subprocess_cancel_is_idempotent_and_kills_ignoring_tree) {
    tree_t tree;
    bool ready = tree_start(&tree, "tree", (cbm_proc_opts_t){.cancel_grace_ms = 100});
    bool first_cancel = ready && cbm_subprocess_request_cancel(tree.process);
    bool second_cancel = ready && cbm_subprocess_request_cancel(tree.process);
    cbm_proc_result_t result = {0};
    bool gone = tree_finish(&tree, 5000, &result);
    ASSERT_TRUE(ready);
    ASSERT_TRUE(first_cancel);
    ASSERT_TRUE(second_cancel);
    ASSERT_TRUE(gone);
    ASSERT_EQ(result.outcome, CBM_PROC_KILLED);
    ASSERT_TRUE(result.cancellation_requested);
    ASSERT_TRUE(result.forced);
    ASSERT_TRUE(result.tree_quiesced);
    ASSERT_FALSE(result.supervision_failed);
    PASS();
}

TEST(subprocess_quiet_timeout_kills_ignoring_tree) {
    tree_t tree;
    bool ready =
        tree_start(&tree, "tree", (cbm_proc_opts_t){.quiet_timeout_ms = 1500, .cancel_grace_ms = 100});
    cbm_proc_result_t result = {0};
    bool gone = tree_finish(&tree, 10000, &result);
    ASSERT_TRUE(ready);
    ASSERT_TRUE(gone);
    ASSERT_EQ(result.outcome, CBM_PROC_HANG);
    ASSERT_FALSE(result.cancellation_requested);
    ASSERT_TRUE(result.forced);
    ASSERT_TRUE(result.tree_quiesced);
    PASS();
}

/* A caller cannot ask for an unbounded grace period. */
TEST(subprocess_cancel_grace_is_hard_capped) {
    tree_t tree;
    bool ready = tree_start(&tree, "tree", (cbm_proc_opts_t){.cancel_grace_ms = INT_MAX});
    bool cancelled = ready && cbm_subprocess_request_cancel(tree.process);
    cbm_proc_result_t result = {0};
    bool gone = tree_finish(&tree, CBM_SUBPROCESS_MAX_CANCEL_GRACE_MS + 5000, &result);
    ASSERT_TRUE(ready);
    ASSERT_TRUE(cancelled);
    ASSERT_TRUE(gone);
    ASSERT_TRUE(result.forced);
    ASSERT_TRUE(result.tree_quiesced);
    PASS();
}

/* The root ends by itself and leaves a descendant: the root's own exit code
 * stands, and the run is not over before the descendant is gone. */
TEST(subprocess_root_exit_drains_surviving_descendant) {
    tree_t tree;
    bool ready = tree_start(&tree, "orphan", (cbm_proc_opts_t){.cancel_grace_ms = 100});
    cbm_proc_result_t result = {0};
    bool gone = tree_finish(&tree, 5000, &result);
    ASSERT_TRUE(ready);
    ASSERT_TRUE(gone);
    ASSERT_EQ(result.outcome, CBM_PROC_EXIT_NONZERO);
    ASSERT_EQ(result.exit_code, 7);
    ASSERT_FALSE(result.cancellation_requested);
    ASSERT_TRUE(result.forced);
    ASSERT_TRUE(result.tree_quiesced);
    PASS();
}

/* ── Log delivery ─────────────────────────────────────────────────────────── */

typedef struct {
    int count;
    int last_index; /* index of the final line; cancel from its callback */
    bool ordered;
    bool late_cancel_attempted;
    bool late_cancel_accepted;
    cbm_subprocess_t *process;
} log_capture_t;

static void log_capture_line(const char *line, void *opaque) {
    log_capture_t *capture = opaque;
    int index = -1;
    char trailing = '\0';
    bool parsed = sscanf(line, "line-%d%c", &index, &trailing) == 1;
    capture->ordered = capture->ordered && parsed && index == capture->count;
    capture->count++;
    if (index == capture->last_index) {
        capture->late_cancel_attempted = true;
        capture->late_cancel_accepted = cbm_subprocess_request_cancel(capture->process);
    }
}

static bool file_ends_with(const char *path, const char *tail) {
    char contents[8192];
    FILE *file = cbm_fopen(path, "rb");
    if (!file) {
        return false;
    }
    size_t used = fread(contents, 1, sizeof(contents), file);
    (void)fclose(file);
    size_t length = strlen(tail);
    return used >= length && memcmp(contents + used - length, tail, length) == 0;
}

static bool wait_for_tail(const char *path, const char *tail) {
    uint64_t deadline = cbm_now_ms() + 20000U;
    while (cbm_now_ms() < deadline) {
        if (file_ends_with(path, tail)) {
            return true;
        }
        Sleep(5);
    }
    return false;
}

TEST(subprocess_poll_log_delivery_is_bounded_and_terminal_is_lossless) {
    char dir[1024];
    const char *created = th_mktempdir("cbm-sp-log");
    ASSERT_NOT_NULL(created);
    (void)snprintf(dir, sizeof(dir), "%s", created);
    char log_path[1200];
    (void)snprintf(log_path, sizeof(log_path), "%s/child.log", dir);

    log_capture_t capture = {.ordered = true, .last_index = 399};
    cbm_proc_opts_t opts = {.log_file = log_path,
                            .on_log_line = log_capture_line,
                            .log_ud = &capture,
                            .delete_log_on_exit = true};
    ASSERT_EQ(spawn_child("lines", "400", opts, &capture.process), 0);
    bool backlog_ready = wait_for_tail(log_path, "line-399");
    cbm_proc_result_t result = {0};
    cbm_proc_poll_t state = CBM_PROC_POLL_RUNNING;
    int max_poll_delivery = 0;
    uint64_t deadline = cbm_now_ms() + 10000U;
    while (state == CBM_PROC_POLL_RUNNING && cbm_now_ms() < deadline) {
        int before = capture.count;
        state = cbm_subprocess_poll(capture.process, &result);
        if (capture.count - before > max_poll_delivery) {
            max_poll_delivery = capture.count - before;
        }
    }
    cbm_subprocess_destroy(capture.process);
    bool log_deleted = !cbm_file_exists(log_path);
    (void)th_rmtree(dir);

    ASSERT_TRUE(backlog_ready);
    ASSERT_EQ(state, CBM_PROC_POLL_TERMINAL);
    ASSERT_EQ(max_poll_delivery, 64);
    ASSERT_EQ(capture.count, 400);
    ASSERT_TRUE(capture.ordered);
    /* The unterminated last line only arrives once the tree is gone. */
    ASSERT_TRUE(capture.late_cancel_attempted);
    ASSERT_FALSE(capture.late_cancel_accepted);
    ASSERT_FALSE(result.cancellation_requested);
    ASSERT_TRUE(log_deleted);
    PASS();
}

/* The log disappears before it was fully read: the run still ends, with the
 * child's own verdict. */
TEST(subprocess_final_log_drain_error_is_terminal_and_preserves_classification) {
    char dir[1024];
    const char *created = th_mktempdir("cbm-sp-drain");
    ASSERT_NOT_NULL(created);
    (void)snprintf(dir, sizeof(dir), "%s", created);
    char log_path[1200];
    char saved_path[1200];
    (void)snprintf(log_path, sizeof(log_path), "%s/child.log", dir);
    (void)snprintf(saved_path, sizeof(saved_path), "%s/saved.log", dir);

    log_capture_t capture = {.ordered = true, .last_index = -1};
    cbm_proc_opts_t opts = {.log_file = log_path,
                            .on_log_line = log_capture_line,
                            .log_ud = &capture,
                            .delete_log_on_exit = true};
    ASSERT_EQ(spawn_child("lines", "130", opts, &capture.process), 0);
    bool backlog_ready = wait_for_tail(log_path, "line-129");
    cbm_proc_result_t result = {0};
    cbm_proc_poll_t first = cbm_subprocess_poll(capture.process, &result);
    int first_delivery = capture.count;
    /* Works as soon as the child, which holds the log open, has ended. */
    bool moved = false;
    for (int i = 0; i < 2000 && !moved; i++) {
        moved = rename(log_path, saved_path) == 0;
        if (!moved) {
            Sleep(5);
        }
    }
    bool terminal = poll_until_terminal(capture.process, 10000, &result);
    int delivered = capture.count;
    cbm_proc_result_t cached = {0};
    cbm_proc_poll_t cached_state = cbm_subprocess_poll(capture.process, &cached);
    bool saved_preserved = cbm_file_exists(saved_path);
    cbm_subprocess_destroy(capture.process);
    (void)th_rmtree(dir);

    ASSERT_TRUE(backlog_ready);
    ASSERT_EQ(first, CBM_PROC_POLL_RUNNING);
    ASSERT_EQ(first_delivery, 64);
    ASSERT_TRUE(moved);
    ASSERT_TRUE(terminal);
    ASSERT_TRUE(capture.ordered);
    ASSERT_EQ(delivered, 64);
    ASSERT_EQ(capture.count, 64);
    ASSERT_EQ(cached_state, CBM_PROC_POLL_TERMINAL);
    ASSERT_EQ(result.outcome, CBM_PROC_CLEAN);
    ASSERT_EQ(result.exit_code, 0);
    ASSERT_TRUE(result.tree_quiesced);
    ASSERT_FALSE(result.supervision_failed);
    ASSERT_EQ(cached.outcome, result.outcome);
    ASSERT_TRUE(saved_preserved);
    PASS();
}

/* ── Command-line quoting ─────────────────────────────────────────────────── */

/* The index-worker "crash" was a quoting bug: each argv element was wrapped in
 * bare quotes without escaping, so a JSON argument like {"repo_path":"C:/r"} lost
 * its inner quotes when the child re-parsed the command line. The invariant: the
 * emitted line, parsed by Windows itself, gives the original argv back. */
static bool cmdline_roundtrips(const char *const *args) {
    enum { MAX_ARGS = 16 };
    /* The program name comes first: Windows parses it by other rules. */
    const char *argv[MAX_ARGS + 2] = {"program.exe"};
    int count = 1;
    for (; args[count - 1]; count++) {
        argv[count] = args[count - 1];
    }
    char line[4096];
    if (!cbm_build_win_cmdline(line, sizeof(line), argv)) {
        return false;
    }
    wchar_t *wide = cbm_utf8_to_wide(line);
    int parsed_count = 0;
    wchar_t **parsed = CommandLineToArgvW(wide, &parsed_count);
    bool same = parsed && parsed_count == count;
    for (int i = 0; same && i < count; i++) {
        char *text = cbm_wide_to_utf8(parsed[i]);
        same = text && strcmp(text, argv[i]) == 0;
        free(text);
    }
    LocalFree(parsed);
    free(wide);
    return same;
}

/* The exact index-worker argv: the command line with a JSON arg full of quotes.
 * Round-trips, AND the emitted line must contain an ESCAPED quote (\") — the bare
 * `"%s"` wrap that caused the bug never would. */
TEST(win_cmdline_index_worker_json) {
    const char *const argv[] = {
        "cli",           "--index-worker",
        "index_repository", "{\"repo_path\":\"C:/r\"}",
        "--response-out", "C:/c/w.response",
        NULL,
    };
    ASSERT(cmdline_roundtrips(argv));
    char cmd[4096];
    ASSERT(cbm_build_win_cmdline(cmd, sizeof(cmd), argv));
    ASSERT(strstr(cmd, "\\\"repo_path\\\"") != NULL); /* inner quotes are escaped */
    PASS();
}

/* A battery of adversarial argv (spaces, tabs, embedded quotes, backslash runs,
 * trailing backslashes, backslash-before-quote, real Windows paths) must all
 * round-trip byte-for-byte through the builder + reference parser. */
TEST(win_cmdline_roundtrip_battery) {
    const char *const a1[] = {"a", "b", NULL};
    const char *const a2[] = {"has space", "tab\there", NULL};
    const char *const a3[] = {"trailing\\", "a\\b\\c", NULL};
    const char *const a4[] = {"a\\\"b", "\"", "\\\\\"", NULL};
    const char *const a5[] = {"C:\\Users\\me\\my repo", "{\"name\":\"a b\",\"x\":\"y\\\\z\"}",
                              NULL};
    const char *const a6[] = {"", "plain", NULL};
    const char *const a7[] = {"caf\xc3\xa9 dir", "t\xc3\xa4st \xe4\xb8\x96\xe7\x95\x8c", NULL};
    ASSERT(cmdline_roundtrips(a1));
    ASSERT(cmdline_roundtrips(a2));
    ASSERT(cmdline_roundtrips(a3));
    ASSERT(cmdline_roundtrips(a4));
    ASSERT(cmdline_roundtrips(a5));
    ASSERT(cmdline_roundtrips(a6));
    ASSERT(cmdline_roundtrips(a7));
    PASS();
}

/* Overflow is reported (false), never a silent truncation that would spawn a
 * corrupted command line. */
TEST(win_cmdline_overflow_rejected) {
    const char *const argv[] = {"aaaaaaaaaa", "bbbbbbbbbb", NULL};
    char tiny[8];
    ASSERT_FALSE(cbm_build_win_cmdline(tiny, sizeof(tiny), argv));
    PASS();
}

/* The overflow contract (subprocess.h): buf is left a valid, empty string. */
TEST(win_cmdline_overflow_leaves_empty_string) {
    char buf[8];
    const char *const argv[] = {"averylongprogramname", "x", NULL};
    ASSERT_FALSE(cbm_build_win_cmdline(buf, sizeof(buf), argv)); /* overflows cap */
    ASSERT_EQ(buf[0], '\0');
    PASS();
}

/* ── Separate stdout capture, stdin ───────────────────────────────────────── */

enum { SP_STDOUT_BYTES = 2305, SP_STDOUT_PATH = 1024 };
static const char sp_stderr_text[] = "stderr-first\nstderr-tail";
static const char sp_stdout_text[] = "stdout-only\n";

static void sp_stdout_payload(unsigned char bytes[SP_STDOUT_BYTES]) {
    for (int i = 0; i < SP_STDOUT_BYTES; i++)
        bytes[i] = (unsigned char)('a' + i % 26);
    bytes[0] = 'B';
    bytes[1] = '\0';
    bytes[2] = '\r';
    bytes[3] = '\n';
    bytes[4] = '\n';
    bytes[1022] = 'X';
    bytes[1023] = '\r';
    bytes[1024] = '\n';
    bytes[2048] = '\0';
    bytes[SP_STDOUT_BYTES - 1] = 'Z'; /* final byte has no newline */
}

/* subprocess_stdout_probe binary|text|empty <gate file or ""> */
TEST_ROLE(subprocess_stdout_probe) {
    if (argc != 4)
        return 91;
    if (_setmode(cbm_fileno(stdout), _O_BINARY) == -1 ||
        _setmode(cbm_fileno(stderr), _O_BINARY) == -1)
        return 92;
    if (argv[3][0]) {
        /* A state barrier, not a transient timing assertion. The deadline only
         * bounds cleanup if the parent fails before releasing this child. */
        uint64_t deadline = cbm_now_ms() + 30000U;
        while (!cbm_file_exists(argv[3])) {
            if (cbm_now_ms() >= deadline)
                return 93;
            cbm_usleep(1000);
        }
    }
    if (strcmp(argv[2], "binary") == 0) {
        unsigned char bytes[SP_STDOUT_BYTES];
        sp_stdout_payload(bytes);
        if (fwrite(bytes, 1, sizeof(bytes), stdout) != sizeof(bytes))
            return 94;
    } else if (strcmp(argv[2], "text") == 0) {
        if (fwrite(sp_stdout_text, 1, sizeof(sp_stdout_text) - 1, stdout) !=
            sizeof(sp_stdout_text) - 1)
            return 94;
    }
    if (fflush(stdout) != 0)
        return 94;
    if (fwrite(sp_stderr_text, 1, sizeof(sp_stderr_text) - 1, stderr) !=
            sizeof(sp_stderr_text) - 1 ||
        fflush(stderr) != 0)
        return 95;
    return 0;
}

typedef struct {
    char root[SP_STDOUT_PATH];
    char out[SP_STDOUT_PATH];
    char log[SP_STDOUT_PATH];
    char other[SP_STDOUT_PATH];
    char gate[SP_STDOUT_PATH];
} sp_stdout_fixture_t;

static bool sp_stdout_path(char *out, const char *root, const char *leaf) {
    int n = snprintf(out, SP_STDOUT_PATH, "%s/%s", root, leaf);
    return n > 0 && n < SP_STDOUT_PATH;
}

static bool sp_stdout_fixture_open(sp_stdout_fixture_t *fx) {
    memset(fx, 0, sizeof(*fx));
    const char *root = th_mktempdir("cbm-sp-stdout");
    if (!root)
        return false;
    int n = snprintf(fx->root, sizeof(fx->root), "%s", root);
    bool ok = n > 0 && (size_t)n < sizeof(fx->root) && sp_stdout_path(fx->out, root, "out.bin") &&
              sp_stdout_path(fx->log, root, "err.log") &&
              sp_stdout_path(fx->other, root, "other.bin") &&
              sp_stdout_path(fx->gate, root, "release");
    if (!ok)
        (void)th_rmtree(root);
    return ok;
}

static bool sp_stdout_file_equals(const char *path, const void *bytes, size_t count) {
    FILE *file = cbm_fopen(path, "rb");
    if (!file)
        return false;
    const unsigned char *expected = bytes;
    bool equal = true;
    for (size_t i = 0; i < count; i++) {
        int byte = fgetc(file);
        if (byte == EOF || (unsigned char)byte != expected[i]) {
            equal = false;
            break;
        }
    }
    if (equal)
        equal = fgetc(file) == EOF && !ferror(file);
    if (fclose(file) != 0)
        equal = false;
    return equal;
}

typedef struct {
    char lines[4][64];
    int count;
    bool overflow;
} sp_stdout_logs_t;

static void sp_stdout_log(const char *line, void *opaque) {
    sp_stdout_logs_t *log = opaque;
    if (log->count >= 4 || strlen(line) >= sizeof(log->lines[0])) {
        log->overflow = true;
    } else {
        memcpy(log->lines[log->count], line, strlen(line) + 1);
    }
    log->count++;
}

static bool sp_stdout_stderr_only(const sp_stdout_logs_t *log) {
    return !log->overflow && log->count == 2 && strcmp(log->lines[0], "stderr-first") == 0 &&
           strcmp(log->lines[1], "stderr-tail") == 0;
}

static int sp_stdout_run(const char *mode, cbm_proc_opts_t *opts, cbm_proc_result_t *result) {
    const char *argv[] = {cbm_test_program_path, "subprocess_stdout_probe", mode, "", NULL};
    opts->bin = cbm_test_program_path;
    opts->argv = argv;
    return cbm_subprocess_run(opts, result);
}

/* The finite child normally exits immediately. On a RED path, cancel and drain
 * before destroying; never pass a live handle to destroy. */
static bool sp_stdout_reap(cbm_subprocess_t *process, cbm_proc_result_t *result) {
    bool terminal = poll_until_terminal(process, 10000, result);
    bool cleaned = terminal;
    if (!cleaned) {
        (void)cbm_subprocess_request_cancel(process);
        cleaned = poll_until_terminal(process, 4000, result);
    }
    if (cleaned)
        cbm_subprocess_destroy(process);
    return terminal;
}

TEST(subprocess_stdout_null_preserves_merged_log) {
    sp_stdout_fixture_t fx;
    ASSERT_TRUE(sp_stdout_fixture_open(&fx));
    sp_stdout_logs_t logs = {0};
    cbm_proc_opts_t opts = {
        .log_file = fx.log, .stdout_file = NULL, .on_log_line = sp_stdout_log, .log_ud = &logs};
    cbm_proc_result_t result = {0};
    int rc = sp_stdout_run("text", &opts, &result);
    const char expected[] = "stdout-only\nstderr-first\nstderr-tail";
    bool exact = sp_stdout_file_equals(fx.log, expected, sizeof(expected) - 1);
    bool callbacks =
        !logs.overflow && logs.count == 3 && strcmp(logs.lines[0], "stdout-only") == 0 &&
        strcmp(logs.lines[1], "stderr-first") == 0 && strcmp(logs.lines[2], "stderr-tail") == 0;
    int cleanup = th_rmtree(fx.root);
    ASSERT_EQ(cleanup, 0);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(result.outcome, CBM_PROC_CLEAN);
    ASSERT_TRUE(result.tree_quiesced);
    ASSERT_TRUE(exact);
    ASSERT_TRUE(callbacks);
    PASS();
}

TEST(subprocess_stdout_capture_exact_binary_and_stderr_isolation) {
    sp_stdout_fixture_t fx;
    ASSERT_TRUE(sp_stdout_fixture_open(&fx));
    sp_stdout_logs_t logs = {0};
    cbm_proc_opts_t opts = {
        .stdout_file = fx.out, .log_file = fx.log, .on_log_line = sp_stdout_log, .log_ud = &logs};
    cbm_proc_result_t result = {0};
    int rc = sp_stdout_run("binary", &opts, &result);
    unsigned char expected[SP_STDOUT_BYTES];
    sp_stdout_payload(expected);
    bool exact = sp_stdout_file_equals(fx.out, expected, sizeof(expected));
    bool stderr_exact = sp_stdout_file_equals(fx.log, sp_stderr_text, sizeof(sp_stderr_text) - 1);
    bool callbacks = sp_stdout_stderr_only(&logs);
    int cleanup = th_rmtree(fx.root);
    ASSERT_EQ(cleanup, 0);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(result.outcome, CBM_PROC_CLEAN);
    ASSERT_TRUE(result.tree_quiesced);
    ASSERT_TRUE(exact);
    ASSERT_TRUE(stderr_exact);
    ASSERT_TRUE(callbacks);
    PASS();
}

TEST(subprocess_stdout_capture_without_log_discards_only_stderr) {
    sp_stdout_fixture_t fx;
    ASSERT_TRUE(sp_stdout_fixture_open(&fx));
    sp_stdout_logs_t logs = {0};
    cbm_proc_opts_t opts = {
        .stdout_file = fx.out, .log_file = NULL, .on_log_line = sp_stdout_log, .log_ud = &logs};
    cbm_proc_result_t result = {0};
    int rc = sp_stdout_run("binary", &opts, &result);
    unsigned char expected[SP_STDOUT_BYTES];
    sp_stdout_payload(expected);
    bool exact = sp_stdout_file_equals(fx.out, expected, sizeof(expected));
    bool absent_log = !cbm_file_exists(fx.log);
    int cleanup = th_rmtree(fx.root);
    ASSERT_EQ(cleanup, 0);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(result.outcome, CBM_PROC_CLEAN);
    ASSERT_TRUE(exact);
    ASSERT_TRUE(absent_log);
    ASSERT_EQ(logs.count, 0);
    PASS();
}

TEST(subprocess_stdout_empty_capture_survives_log_deletion) {
    sp_stdout_fixture_t fx;
    ASSERT_TRUE(sp_stdout_fixture_open(&fx));
    sp_stdout_logs_t logs = {0};
    cbm_proc_opts_t opts = {.stdout_file = fx.out,
                            .log_file = fx.log,
                            .on_log_line = sp_stdout_log,
                            .log_ud = &logs,
                            .delete_log_on_exit = true};
    cbm_proc_result_t result = {0};
    int rc = sp_stdout_run("empty", &opts, &result);
    bool exact_empty = sp_stdout_file_equals(fx.out, "", 0);
    bool deleted_log = !cbm_file_exists(fx.log);
    bool callbacks = sp_stdout_stderr_only(&logs);
    int cleanup = th_rmtree(fx.root);
    ASSERT_EQ(cleanup, 0);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(result.outcome, CBM_PROC_CLEAN);
    ASSERT_TRUE(exact_empty);
    ASSERT_TRUE(deleted_log);
    ASSERT_TRUE(callbacks);
    PASS();
}

TEST(subprocess_stdout_capture_owns_caller_path) {
    sp_stdout_fixture_t fx;
    ASSERT_TRUE(sp_stdout_fixture_open(&fx));
    char caller_path[SP_STDOUT_PATH];
    memcpy(caller_path, fx.out, strlen(fx.out) + 1);
    const char sentinel[] = "untouched-alternate-file";
    int sentinel_rc = th_write_file(fx.other, sentinel);
    const char *argv[] = {cbm_test_program_path, "subprocess_stdout_probe", "binary", fx.gate,
                          NULL};
    cbm_proc_opts_t opts = {
        .bin = cbm_test_program_path, .argv = argv, .stdout_file = caller_path, .log_file = fx.log};
    cbm_subprocess_t *process = NULL;
    int spawn_rc = sentinel_rc == 0 ? cbm_subprocess_spawn(&opts, &process) : -1;
    bool got_process = process != NULL;
    /* The child cannot emit before this mutation: its gate is still absent. */
    memcpy(caller_path, fx.other, strlen(fx.other) + 1);
    int gate_rc = th_write_file(fx.gate, "release");
    cbm_proc_result_t result = {0};
    bool terminal = process && sp_stdout_reap(process, &result);
    unsigned char expected[SP_STDOUT_BYTES];
    sp_stdout_payload(expected);
    bool exact = sp_stdout_file_equals(fx.out, expected, sizeof(expected));
    bool alternate_unchanged = sp_stdout_file_equals(fx.other, sentinel, sizeof(sentinel) - 1);
    int cleanup = th_rmtree(fx.root);
    ASSERT_EQ(cleanup, 0);
    ASSERT_EQ(sentinel_rc, 0);
    ASSERT_EQ(spawn_rc, 0);
    ASSERT_TRUE(got_process);
    ASSERT_EQ(gate_rc, 0);
    ASSERT_TRUE(terminal);
    ASSERT_EQ(result.outcome, CBM_PROC_CLEAN);
    ASSERT_TRUE(result.tree_quiesced);
    ASSERT_TRUE(exact);
    ASSERT_TRUE(alternate_unchanged);
    PASS();
}

TEST(subprocess_stdout_rejects_invalid_capture_paths_and_cleans_up) {
    sp_stdout_fixture_t fx;
    ASSERT_TRUE(sp_stdout_fixture_open(&fx));
    char missing_parent[SP_STDOUT_PATH];
    bool path_ok = sp_stdout_path(missing_parent, fx.root, "missing-parent/out.bin");
    const char *paths[] = {"", fx.log, fx.root, missing_parent};
    bool rejected[4] = {false};
    bool null_handle[4] = {false};
    bool cleanup_terminal[4] = {true, true, true, true};
    if (path_ok) {
        for (int i = 0; i < 4; i++) {
            const char *argv[] = {cbm_test_program_path, "subprocess_stdout_probe", "text",
                                  "", NULL};
            cbm_proc_opts_t opts = {.bin = cbm_test_program_path,
                                    .argv = argv,
                                    .stdout_file = paths[i],
                                    .log_file = fx.log};
            cbm_subprocess_t *process = NULL;
            int rc = cbm_subprocess_spawn(&opts, &process);
            rejected[i] = rc == -1;
            null_handle[i] = process == NULL;
            if (process) {
                cbm_proc_result_t ignored;
                cleanup_terminal[i] = sp_stdout_reap(process, &ignored);
            }
        }
    }
    int cleanup = th_rmtree(fx.root);
    ASSERT_EQ(cleanup, 0);
    ASSERT_TRUE(path_ok);
    for (int i = 0; i < 4; i++) {
        ASSERT_TRUE(cleanup_terminal[i]);
        ASSERT_TRUE(rejected[i]);
        ASSERT_TRUE(null_handle[i]);
    }
    PASS();
}

/* subprocess_stdin_parent <input> <child stdout> <child log>: make <input> this
 * process's readable stdin, then start subprocess_stdin_echo, which must see the
 * end of file at once instead of these bytes. */
TEST_ROLE(subprocess_stdin_parent) {
    if (argc != 5) {
        return 91;
    }
    HANDLE input = CreateFileA(argv[2], GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (input == INVALID_HANDLE_VALUE || !SetStdHandle(STD_INPUT_HANDLE, input)) {
        return 92;
    }
    const char *child_argv[] = {cbm_test_program_path, "subprocess_stdin_echo", NULL};
    cbm_proc_opts_t opts = {.bin = cbm_test_program_path,
                            .argv = child_argv,
                            .stdout_file = argv[3],
                            .log_file = argv[4],
                            .quiet_timeout_ms = 10000};
    cbm_proc_result_t result = {0};
    if (cbm_subprocess_run(&opts, &result) != 0 || result.outcome != CBM_PROC_CLEAN) {
        return 93;
    }
    char witness;
    DWORD got = 0;
    return ReadFile(input, &witness, 1, &got, NULL) && got == 1 ? 0 : 94;
}

TEST_ROLE(subprocess_stdin_echo) {
    (void)argc;
    (void)argv;
    for (int c = getchar(); c != EOF; c = getchar()) {
        putchar(c);
    }
    fputs("stdin-ended", stderr);
    return 0;
}

TEST(subprocess_stdin_is_eof_even_with_readable_parent_input) {
    sp_stdout_fixture_t fx;
    ASSERT_TRUE(sp_stdout_fixture_open(&fx));
    ASSERT_EQ(th_write_file(fx.other, "parent-only input\n"), 0);
    const char *argv[] = {cbm_test_program_path, "subprocess_stdin_parent", fx.other, fx.out, fx.log,
                          NULL};
    cbm_proc_opts_t opts = {.bin = cbm_test_program_path, .argv = argv, .quiet_timeout_ms = 20000};
    cbm_proc_result_t result = {0};
    int rc = cbm_subprocess_run(&opts, &result);
    bool empty = sp_stdout_file_equals(fx.out, "", 0);
    bool ended = sp_stdout_file_equals(fx.log, "stdin-ended", 11);
    ASSERT_EQ(th_rmtree(fx.root), 0);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(result.exit_code, 0);
    ASSERT_TRUE(empty);
    ASSERT_TRUE(ended);
    PASS();
}

/* ── Git children: no repository-local environment ────────────────────────── */

static char *git_env_enter(void) {
    const char *old = getenv("GIT_DIR");
    char *saved = old ? cbm_strdup(old) : NULL;
    (void)cbm_setenv("GIT_DIR", "C:/cbm-decoy-repo", 1);
    (void)cbm_setenv("CBM_GITENV_KEEP", "kept", 1);
    return saved;
}

/* True when the parent's own environment still holds the decoy. */
static bool git_env_leave(char *saved) {
    const char *now = getenv("GIT_DIR");
    bool kept = now && strcmp(now, "C:/cbm-decoy-repo") == 0;
    (void)(saved ? cbm_setenv("GIT_DIR", saved, 1) : cbm_unsetenv("GIT_DIR"));
    (void)cbm_unsetenv("CBM_GITENV_KEEP");
    free(saved);
    return kept;
}

static int git_env_child(bool strip) {
    const char *argv[] = {cbm_test_program_path, "subprocess_child", "git-env", NULL};
    cbm_proc_opts_t opts = {
        .bin = cbm_test_program_path, .argv = argv, .strip_git_repo_env = strip};
    cbm_proc_result_t result;
    return cbm_subprocess_run(&opts, &result) == 0 ? result.exit_code : -1;
}

TEST(subprocess_strip_git_repo_env_is_per_child) {
    char *saved = git_env_enter();
    int stripped = git_env_child(true);
    int inherited = git_env_child(false);
    bool parent_kept = git_env_leave(saved);
    ASSERT_EQ(stripped, 0);  /* git variables gone, CBM_GITENV_KEEP passed through */
    ASSERT_EQ(inherited, 3); /* without the flag the child inherits as before */
    ASSERT_TRUE(parent_kept);
    PASS();
}

TEST(popen_git_strips_repo_env_and_reports_exit_status) {
    char command[1200];
    (void)snprintf(command, sizeof(command), "\"\"%s\" subprocess_child git-env\"",
                   cbm_test_program_path);
    char *saved = git_env_enter();
    FILE *probe = cbm_popen_git(command);
    char line[64] = {0};
    bool got_line = probe && fgets(line, sizeof(line), probe) != NULL;
    int status = probe ? cbm_pclose(probe) : -1;
    FILE *fail = cbm_popen_git("exit 7");
    int fail_status = fail ? cbm_pclose(fail) : -1;
    bool parent_kept = git_env_leave(saved);
    ASSERT_TRUE(got_line);
    ASSERT_EQ(strncmp(line, "probe", 5), 0);
    ASSERT_EQ(status, 0);
    ASSERT_EQ(fail_status, 7);
    ASSERT_TRUE(parent_kept);
    PASS();
}

SUITE(subprocess) {
    RUN_TEST(subprocess_classify_clean);
    RUN_TEST(subprocess_classify_exit_nonzero);
    RUN_TEST(subprocess_classify_windows_crash_codes);
    RUN_TEST(subprocess_classify_timeout_dominates);
    RUN_TEST(subprocess_outcome_str);
    RUN_TEST(subprocess_run_clean);
    RUN_TEST(subprocess_run_exit_nonzero);
    RUN_TEST(subprocess_run_crash_is_crash);
    RUN_TEST(subprocess_run_hang_is_hang);
    RUN_TEST(subprocess_run_spawn_failure);
    RUN_TEST(subprocess_run_null_bin_rejected);
    RUN_TEST(subprocess_spawn_returns_while_child_is_running);
    RUN_TEST(subprocess_natural_completion_is_cached_across_polls);
    RUN_TEST(subprocess_cancel_is_idempotent_and_kills_ignoring_tree);
    RUN_TEST(subprocess_quiet_timeout_kills_ignoring_tree);
    RUN_TEST(subprocess_cancel_grace_is_hard_capped);
    RUN_TEST(subprocess_root_exit_drains_surviving_descendant);
    RUN_TEST(subprocess_poll_log_delivery_is_bounded_and_terminal_is_lossless);
    RUN_TEST(subprocess_final_log_drain_error_is_terminal_and_preserves_classification);
    RUN_TEST(win_cmdline_index_worker_json);
    RUN_TEST(win_cmdline_roundtrip_battery);
    RUN_TEST(win_cmdline_overflow_rejected);
    RUN_TEST(win_cmdline_overflow_leaves_empty_string);
    RUN_TEST(subprocess_stdout_null_preserves_merged_log);
    RUN_TEST(subprocess_stdout_capture_exact_binary_and_stderr_isolation);
    RUN_TEST(subprocess_stdout_capture_without_log_discards_only_stderr);
    RUN_TEST(subprocess_stdout_empty_capture_survives_log_deletion);
    RUN_TEST(subprocess_stdout_capture_owns_caller_path);
    RUN_TEST(subprocess_stdout_rejects_invalid_capture_paths_and_cleans_up);
    RUN_TEST(subprocess_stdin_is_eof_even_with_readable_parent_input);
    RUN_TEST(subprocess_strip_git_repo_env_is_per_child);
    RUN_TEST(popen_git_strips_repo_env_and_reports_exit_status);
}
