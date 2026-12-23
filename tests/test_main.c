/*
 * test_main.c — Test runner.
 *
 *   tests                     run everything, each suite in a process of its own,
 *                             several at a time; prints totals and failures only
 *   tests mem watcher         run these suites here, with all their output
 *   tests some_test_name      run this test of any suite
 *   tests --list              print the suite names
 *
 * Exit code: 0 = all passed, 1 = a failure or an argument that matched nothing.
 *
 * Suites are not listed here: SUITE() registers them, so linking a test file is
 * enough. A test that needs a child process starts this executable again, see
 * TEST_ROLE() in test_framework.h.
 */
#include "test_framework.h"
#include "test_helpers.h"

#include "cbm.h"
#include "foundation/constants.h"
#include "foundation/log.h"
#include "foundation/mem.h"
#include "foundation/platform.h"
#include "foundation/subprocess.h"
#include "mcp/index_supervisor.h"
#include "mcp/mcp.h"
#include "result_spill.h"

#include <windows.h>

int tf_pass_count = 0;
int tf_fail_count = 0;
int tf_skip_count = 0;
const char *cbm_test_program_path;

/* ── Registration (runs before main) ───────────────────────────── */

enum { TF_MAX_SUITES = 256, TF_MAX_ROLES = 32 };

static struct {
    const char *name;
    void (*run)(void);
} g_suites[TF_MAX_SUITES];
static int g_suite_count;

static struct {
    const char *name;
    int (*run)(int argc, char **argv);
} g_roles[TF_MAX_ROLES];
static int g_role_count;

void tf_register_suite(const char *name, void (*run)(void)) {
    if (g_suite_count == TF_MAX_SUITES) {
        abort();
    }
    g_suites[g_suite_count].name = name;
    g_suites[g_suite_count++].run = run;
}

void tf_register_role(const char *name, int (*run)(int argc, char **argv)) {
    if (g_role_count == TF_MAX_ROLES) {
        abort();
    }
    g_roles[g_role_count].name = name;
    g_roles[g_role_count++].run = run;
}

/* ── Selection ─────────────────────────────────────────────────── */

static int g_filter_count;
static char **g_filters;
static bool *g_filter_matched;
static const char *g_current_suite;
static bool g_suite_selected; /* the whole suite, not single tests of it */
static bool g_header_printed;

static bool filter_match(const char *name) {
    bool matched = false;
    for (int i = 0; i < g_filter_count; i++) {
        if (strcmp(g_filters[i], name) == 0) {
            g_filter_matched[i] = true;
            matched = true;
        }
    }
    return matched;
}

bool tf_test_selected(const char *test) {
    if (!filter_match(test) && !g_suite_selected) {
        return false;
    }
    if (!g_header_printed) {
        printf("\n%s=== %s ===%s\n", tf_dim(), g_current_suite, tf_reset());
        g_header_printed = true;
    }
    return true;
}

/* ── The supervised index worker ───────────────────────────────── */

/* {"__cbm_test_worker":"<mode>"} instead of real arguments: end in the way the
 * supervisor test asks for. */
static void worker_probe(const char *mode, const char *response_path) {
    if (strcmp(mode, "clean") == 0 || strcmp(mode, "heartbeat") == 0) {
        FILE *response = cbm_fopen(response_path, "wb");
        if (response) {
            (void)fprintf(response, "{\"probe\":\"%s\"}", mode);
            (void)fclose(response);
        }
        if (strcmp(mode, "heartbeat") == 0) {
            cbm_log_info("pipeline.discover", "files", "1");
        }
        (void)fprintf(stderr, "async worker %s probe\n", mode);
        fflush(NULL);
        _Exit(response ? 0 : 1);
    }
    if (strcmp(mode, "silent-exit") == 0) {
        /* #1300: reach a phase, then exit 0 without writing the response. The
         * trailing plain-text line must not be mistaken for a phase. */
        cbm_log_info("incremental.edge_snapshot", "captured", "3");
        (void)fprintf(stderr, "async worker silent-exit probe\n");
        fflush(NULL);
        _Exit(0);
    }
    if (strcmp(mode, "crash") == 0) {
        (void)fprintf(stderr, "async worker crash probe\n");
        fflush(NULL);
        abort();
    }
    if (strcmp(mode, "buffered-kill") == 0) {
        /* The empty-worker-log bug: this line only reaches the log if
         * cbm_index_worker_log_begin made the stream crash-durable, because
         * nothing flushes a terminated process. */
        cbm_log_info("index.worker.buffered_kill_probe", "phase", "before_kill");
        TerminateProcess(GetCurrentProcess(), 9);
    }
    if (strcmp(mode, "hang-tree") == 0) {
        /* CBM_INDEX_MARKER_FILE tells the test that the worker is up. */
        const char *marker = getenv("CBM_INDEX_MARKER_FILE");
        FILE *ready = marker ? cbm_fopen(marker, "wb") : NULL;
        if (ready) {
            (void)fprintf(ready, "pid=%lu\n", GetCurrentProcessId());
            (void)fclose(ready);
        }
        (void)fprintf(stderr, "async worker hang-tree probe\n");
        fflush(NULL);
        for (;;) {
            Sleep(100);
        }
    }
    (void)fprintf(stderr, "unknown worker probe '%s'\n", mode);
    _Exit(2);
}

/* index_supervisor.c starts its own executable as
 *   cli --index-worker index_repository <args_json> --response-out <file>
 * Under test that is this runner, so it does what main.c does there. */
static int run_index_worker(int argc, char **argv) {
    if (argc != 7 || strcmp(argv[2], "--index-worker") != 0 ||
        strcmp(argv[3], "index_repository") != 0 || strcmp(argv[5], "--response-out") != 0) {
        (void)fprintf(stderr, "invalid index worker arguments\n");
        return 2;
    }
    const char *args_json = argv[4];
    cbm_log_set_crash_durable(true);
    cbm_log_init_for_process(false, true);
    char *repo_path = cbm_mcp_get_string_arg(args_json, "repo_path");
    cbm_index_worker_log_begin(args_json, repo_path);
    cbm_index_worker_mark_files(argv[6]);
    free(repo_path);
    char *mode = cbm_mcp_get_string_arg(args_json, "__cbm_test_worker");
    if (mode) {
        worker_probe(mode, argv[6]);
    }
    cbm_index_set_worker_role(true);
    cbm_mem_init(cbm_mem_ram_fraction_for_total(cbm_system_info().total_ram));
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    char *result = srv ? cbm_mcp_handle_tool(srv, "index_repository", args_json) : NULL;
    FILE *response = result ? cbm_fopen(argv[6], "wb") : NULL;
    bool written = response && fputs(result, response) >= 0;
    if (response) {
        written = fclose(response) == 0 && written;
    }
    fflush(NULL);
    _Exit(written ? 0 : 1);
}

/* ── Isolation from the user's files ───────────────────────────── */

static char g_home[CBM_SZ_512];

static void remove_home(void) {
    (void)th_rmtree(g_home);
}

/* Indexing under test must never touch the user's real cache, which is derived
 * from HOME unless CBM_CACHE_DIR is set, or read the global config in APPDATA.
 * Temporary folders go there too, so that nothing stays behind in TEMP. */
static bool isolate_home(void) {
    (void)snprintf(g_home, sizeof(g_home), "/tmp/cbmt-XXXXXX");
    if (!cbm_mkdtemp(g_home) || cbm_setenv("HOME", g_home, 1) != 0 ||
        cbm_setenv("APPDATA", g_home, 1) != 0 || cbm_setenv("TEMP", g_home, 1) != 0 ||
        cbm_setenv("TMP", g_home, 1) != 0) {
        return false;
    }
    (void)cbm_unsetenv("CBM_CACHE_DIR");
    return atexit(remove_home) == 0;
}

/* ── All suites, in parallel ───────────────────────────────────── */

typedef struct {
    int suite;
    cbm_subprocess_t *process;
    char log[CBM_SZ_1K];
    ULONGLONG started;
} suite_run_t;

/* The whole file as a string, or NULL. Free it. */
static char *read_text(const char *path) {
    FILE *f = cbm_fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    (void)fseek(f, 0, SEEK_END);
    long size = ftell(f);
    rewind(f);
    char *text = size >= 0 ? malloc((size_t)size + 1) : NULL;
    if (text) {
        text[fread(text, 1, (size_t)size, f)] = '\0';
    }
    (void)fclose(f);
    return text;
}

static bool line_has(const char *line, int length, const char *word) {
    const char *at = strstr(line, word);
    return at && at < line + length;
}

/* Adds the child's totals to ours and prints what went wrong. */
static void report_suite(const suite_run_t *run, const cbm_proc_result_t *result) {
    const char *name = g_suites[run->suite].name;
    double seconds = (double)(GetTickCount64() - run->started) / 1000.0;
    char *text = read_text(run->log);
    char *totals = NULL, *error = NULL; /* `error`: the last one that was logged, it may be the reason */
    for (char *line = text; line && *line; line += strcspn(line, "\n"), line += *line == '\n') {
        int length = (int)strcspn(line, "\r\n");
        error = line_has(line, length, "level=error") ? line : line_has(line, length, " PASS") ? NULL : error;
        if (line_has(line, length, "FAIL") || line_has(line, length, "SKIP ")) {
            if (error) {
                printf("  %.*s\n", (int)strcspn(error, "\r\n"), error);
            }
            printf("%.*s\n", length, line);
        }
        if (length > 0) {
            totals = line;
        }
    }
    int passed = 0;
    int failed = 0;
    int skipped = 0;
    bool complete = totals && sscanf(totals, "%d passed, %d failed, %d skipped", &passed, &failed,
                                     &skipped) == 3 &&
                    result->exit_code == (failed > 0);
    if (!complete) {
        /* The last lines name the test that ended the process. */
        size_t length = text ? strlen(text) : 0;
        printf("%s\n  %sFAIL%s suite %s: %s, exit code 0x%x\n",
               text ? text + (length > 2000 ? length - 2000 : 0) : "", tf_red(), tf_reset(), name,
               cbm_proc_outcome_str(result->outcome), (unsigned)result->exit_code);
        failed++;
    }
    printf("%-38s %4d passed, %d failed, %d skipped  %.1f s\n", name, passed, failed, skipped,
           seconds);
    fflush(stdout);
    tf_pass_count += passed;
    tf_fail_count += failed;
    tf_skip_count += skipped;
    free(text);
}

static void run_all_suites(void) {
    /* Half of the cores: some tests measure time, and many start threads. More
     * than 8 gain nothing, the disk is the limit then. */
    enum { MAX_SLOTS = 8, HANG_MS = 180000 }; /* no test takes a tenth of that */
    int slots = cbm_system_info().total_cores / 2;
    slots = slots < 1 ? 1 : slots > MAX_SLOTS ? MAX_SLOTS : slots;
    suite_run_t runs[MAX_SLOTS] = {0};
    /* From the end of the list, where most of the slow suites are. */
    int next = g_suite_count - 1;
    int active = 0;
    while (next >= 0 || active > 0) {
        for (int i = 0; i < slots; i++) {
            suite_run_t *run = &runs[i];
            if (!run->process && next >= 0) {
                run->suite = next--;
                run->started = GetTickCount64();
                const char *name = g_suites[run->suite].name;
                (void)snprintf(run->log, sizeof(run->log), "%s/%s.log", g_home, name);
                const char *argv[] = {cbm_test_program_path, name, NULL};
                cbm_proc_opts_t opts = {.bin = cbm_test_program_path,
                                        .argv = argv,
                                        .log_file = run->log,
                                        .quiet_timeout_ms = HANG_MS};
                if (cbm_subprocess_spawn(&opts, &run->process) != 0) {
                    printf("  %sFAIL%s cannot start suite %s\n", tf_red(), tf_reset(), name);
                    tf_fail_count++;
                } else {
                    active++;
                }
            }
            cbm_proc_result_t result;
            if (run->process &&
                cbm_subprocess_poll(run->process, &result) == CBM_PROC_POLL_TERMINAL) {
                report_suite(run, &result);
                cbm_subprocess_destroy(run->process);
                run->process = NULL;
                active--;
            }
        }
        Sleep(10);
    }
}

/* ── Main ──────────────────────────────────────────────────────── */

int main(int argc, char **argv) {
    /* First, as in main.c: binds the allocators of SQLite and tree-sitter. */
    cbm_alloc_init();
    cbm_test_program_path = cbm_module_path_utf8();
#ifdef CBM_ENABLE_TEST_SEAMS
    /* The spill store refuses to work below 10 GB of free disk. Pin the reading,
     * so that no verdict depends on how full this machine's disk is. */
    (void)cbm_result_spill_pin_free_bytes_for_tests((size_t)64 * 1024 * 1024 * 1024);
#endif
    if (argc > 1) {
        for (int i = 0; i < g_role_count; i++) {
            if (strcmp(argv[1], g_roles[i].name) == 0) {
                return g_roles[i].run(argc, argv);
            }
        }
        if (strcmp(argv[1], "cli") == 0) {
            return run_index_worker(argc, argv);
        }
        if (strcmp(argv[1], "--list") == 0) {
            for (int i = 0; i < g_suite_count; i++) {
                puts(g_suites[i].name);
            }
            return 0;
        }
    }

    /* A crash ends the run at once instead of waiting in an error dialog. */
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    (void)_set_abort_behavior(0, _WRITE_ABORT_MSG);
    DWORD mode = 0;
    HANDLE console = GetStdHandle(STD_OUTPUT_HANDLE);
    if (GetConsoleMode(console, &mode)) {
        (void)SetConsoleMode(console, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    }

    /* Many tests judge the old graph of C and C++, which the program does not build any more, and the
     * tools on top of it. They run as long as that code exists; test_code_tools.c turns it off and
     * tests what took its place. */
    (void)cbm_setenv("CBM_OLD_C_GRAPH", "1", 1);
    th_clear_git_repo_env();
    if (!isolate_home()) {
        (void)fprintf(stderr, "cannot create a private home directory for the tests\n");
        return 2;
    }

    if (argc == 1) {
        ULONGLONG started = GetTickCount64();
        run_all_suites();
        printf("\n%d suites, %.1f s", g_suite_count,
               (double)(GetTickCount64() - started) / 1000.0);
    }
    g_filter_count = argc - 1;
    g_filters = argv + 1;
    g_filter_matched = calloc((size_t)argc, sizeof(*g_filter_matched));
    int suite_names = 0;
    for (int i = 0; i < g_suite_count; i++) {
        for (int j = 0; j < g_filter_count; j++) {
            suite_names += strcmp(g_filters[j], g_suites[i].name) == 0;
        }
    }
    bool suites_only = suite_names == g_filter_count;
    for (int i = 0; i < g_suite_count && g_filter_count > 0; i++) {
        g_current_suite = g_suites[i].name;
        g_suite_selected = filter_match(g_current_suite);
        if (suites_only && !g_suite_selected) {
            continue; /* its setup would only cost time */
        }
        g_header_printed = false;
        g_suites[i].run();
    }
    for (int i = 0; i < g_filter_count; i++) {
        if (!g_filter_matched[i]) {
            printf("no suite or test is named '%s'\n", g_filters[i]);
            tf_fail_count++;
        }
    }
    free(g_filter_matched);
    printf("\n%d passed, %d failed, %d skipped\n", tf_pass_count, tf_fail_count, tf_skip_count);
    return tf_fail_count > 0 ? 1 : 0;
}
