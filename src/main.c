/*
 * main.c — Entry point for codebase-memory-mcp.
 *
 * Modes:
 *   (default)            Run as MCP server on stdin/stdout (JSON-RPC 2.0)
 *   cli <tool> [args]    Run a single tool call and print the result
 *   find_symbol <name>   Short for: cli find_symbol --name <name>
 *   symbols <files>      Print what the scanner finds in these files
 *   config <command>     Read or change persistent settings
 *   --version            Print version and exit
 *   --help               Print usage and exit
 *
 * `cli --index-worker …` is internal: the supervised indexing child process
 * (mcp/index_supervisor.h).
 */
#include "cbm.h" // cbm_alloc_init — bind 3rd-party allocators to mimalloc before any sqlite init
#include "cli/cli.h"
#include "cli/progress_sink.h"
#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/compat_thread.h"
#include "foundation/constants.h"
#include "foundation/log.h"
#include "foundation/mem.h"
#include "foundation/platform.h"
#include "foundation/profile.h"
#include "foundation/win_utf8.h" /* cbm_wide_to_utf8 — UTF-8 argv (#423/#20) */
#include "mcp/index_supervisor.h"
#include "mcp/mcp.h"
#include "names/name_source.h"
#include "store/store.h"
#include "watcher/watcher.h"

#include <fcntl.h>
#include <io.h>
#include <shellapi.h> /* CommandLineToArgvW — not pulled in by windows.h under WIN32_LEAN_AND_MEAN */
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <tlhelp32.h> /* CreateToolhelp32Snapshot — parent PID discovery for the watchdog */
#include <yyjson/yyjson.h>

#ifndef CBM_VERSION
#define CBM_VERSION "dev"
#endif

enum {
    MAIN_EXIT_USAGE = 2,
    MAIN_WATCH_INTERVAL_MS = 5000,
    MAIN_WATCHDOG_STACK_SIZE = 256 * CBM_SZ_1K,
};

/* ── UTF-8 argv ─────────────────────────────────────────────────── */

/* On Windows the CRT hands main() an argv encoded in the active ANSI code page, so a
 * non-ASCII CLI argument (e.g. a repo path like café_日本語_repo) is mangled before the
 * program ever sees it (#423/#20). Rebuild argv from the wide command line
 * (GetCommandLineW → CommandLineToArgvW) and convert each element to UTF-8. Returns a
 * NULL-terminated argv and sets *out_argc, or NULL on any failure (caller then keeps
 * the original narrow argv). The returned block lives for the whole process (argv must
 * stay valid until exit), so it is intentionally never freed. */
static char **cbm_win_utf8_argv(int *out_argc) {
    int wargc = 0;
    LPWSTR *wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (!wargv) {
        return NULL;
    }
    char **u8argv = wargc > 0 ? (char **)calloc((size_t)wargc + 1, sizeof(char *)) : NULL;
    for (int i = 0; u8argv && i < wargc; i++) {
        u8argv[i] = cbm_wide_to_utf8(wargv[i]);
        if (!u8argv[i]) {
            for (int j = 0; j < i; j++) {
                free(u8argv[j]);
            }
            free(u8argv);
            u8argv = NULL;
        }
    }
    LocalFree(wargv);
    *out_argc = wargc;
    return u8argv; /* NULL-terminated (calloc'd wargc+1) */
}

/* ── Parent-process watchdog ────────────────────────────────────── */
/* Fixes #406. A stdio MCP server is the CLIENT's child, and Windows never
 * propagates a parent's termination to its children, so a force-killed client
 * would leave the server lingering on stdin while pinning SQLite read locks.
 * We open a handle to the parent at startup and wait on it: the kernel signals a
 * process handle exactly once, when the process terminates, and the held handle
 * pins the process object, so PID reuse cannot fool the wait.
 *
 * Index workers need no watchdog: they run inside a kill-on-close job, so they
 * die with this process. */
static void *parent_watchdog_thread(void *parent_process) {
    if (WaitForSingleObject((HANDLE)parent_process, INFINITE) == WAIT_OBJECT_0) {
        static const char msg[] = "level=warn msg=parent.exited reason=handle_signaled\n";
        (void)_write(_fileno(stderr), msg, sizeof(msg) - 1);
        /* Deliberate hard stop: an orphan must release its file locks through
         * kernel handle reclamation, and no atexit cleanup is trustworthy after
         * the owning client is gone. */
        _exit(0);
    }
    return NULL;
}

/* Toolhelp is the documented way to learn one's own parent PID on Windows;
 * the PEB value is not exposed through any public API. Returns 0 when the
 * lookup itself fails; callers treat that as "no parent signal available". */
static DWORD win_parent_pid_from_snapshot(void) {
    DWORD parent_pid = 0;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return 0;
    }
    PROCESSENTRY32W entry;
    ZeroMemory(&entry, sizeof(entry));
    entry.dwSize = sizeof(entry);
    DWORD self_pid = GetCurrentProcessId();
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (entry.th32ProcessID == self_pid) {
                parent_pid = entry.th32ParentProcessID;
                break;
            }
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return parent_pid;
}

static bool start_parent_watchdog(void) {
    /* When no trustworthy parent signal exists at startup — snapshot failed,
     * reserved PID, or the parent already exited so the handle cannot be opened —
     * keep running and rely on the stdin EOF path instead of dying on a false
     * alarm. A watchdog thread creation failure, by contrast, is fatal. */
    DWORD parent_pid = win_parent_pid_from_snapshot();
    HANDLE parent_process = parent_pid != 0 ? OpenProcess(SYNCHRONIZE, FALSE, parent_pid) : NULL;
    if (!parent_process) {
        return true;
    }
    cbm_thread_t watchdog;
    if (cbm_thread_create(&watchdog, MAIN_WATCHDOG_STACK_SIZE, parent_watchdog_thread,
                          parent_process) != 0) {
        CloseHandle(parent_process);
        return false;
    }
    (void)cbm_thread_detach(&watchdog);
    return true;
}

static void main_mem_init(void) {
    cbm_mem_init(cbm_mem_ram_fraction_for_total(cbm_system_info().total_ram));
}

/* ── Index worker ───────────────────────────────────────────────── */

/* argv after the program name, spelled exactly as index_supervisor.c spawns it:
 * cli --index-worker index_repository <args_json> --response-out <file> */
enum {
    WORKER_ARG_TOOL = 3,
    WORKER_ARG_JSON = 4,
    WORKER_ARG_RESPONSE_FLAG = 5,
    WORKER_ARG_RESPONSE = 6,
    WORKER_ARGC = 7,
};

/* Index in this process and hand the full result to the supervisor through the
 * response file. The supervisor classifies the PROCESS, not the tool result: a
 * tool error written to the file is a healthy worker outcome, so only a failed
 * write exits nonzero. Never returns: _Exit skips the teardown of a multi-GB
 * graph, which the OS reclaims at exit. */
static int run_index_worker(int argc, char **argv) {
    if (argc != WORKER_ARGC || strcmp(argv[WORKER_ARG_TOOL], "index_repository") != 0 ||
        strcmp(argv[WORKER_ARG_RESPONSE_FLAG], "--response-out") != 0) {
        (void)fprintf(stderr, "codebase-memory-mcp: invalid internal worker arguments\n");
        return EXIT_FAILURE;
    }
    const char *args_json = argv[WORKER_ARG_JSON];
    char *repo_path = cbm_mcp_get_string_arg(args_json, "repo_path");
    cbm_index_worker_log_begin(args_json, repo_path);
    cbm_index_worker_mark_files(argv[WORKER_ARG_RESPONSE]);
    free(repo_path);

    cbm_index_set_worker_role(true);
    /* The graph lives on this process's heaps: SQLite gets heaps of its own
     * here, and only here (cbm_sqlite_dedicated_heap). */
    cbm_sqlite_dedicated_heap(true);
    main_mem_init();
    /* A full index saturates every core; run it below normal priority so
     * interactive queries are not starved. Before any indexing thread exists, so
     * they all inherit it. Failure is harmless. */
    if (!cbm_lower_cpu_priority()) {
        cbm_log_info("index.worker.priority", "lowered", "false");
    }

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    cbm_mcp_server_set_background_tasks(srv, false);
    char *result = srv ? cbm_mcp_handle_tool(srv, "index_repository", args_json) : NULL;
    bool written = false;
    FILE *response = result ? cbm_fopen(argv[WORKER_ARG_RESPONSE], "wb") : NULL;
    if (response) {
        int write_rc = fputs(result, response);
        int close_rc = fclose(response);
        written = write_rc >= 0 && close_rc == 0;
    }
    cbm_log_info("index.worker.exit", "response_written", written ? "true" : "false");
    fflush(NULL);
    _Exit(written ? EXIT_SUCCESS : EXIT_FAILURE);
}

/* ── CLI mode ───────────────────────────────────────────────────── */

/* Extract text content from MCP tool result envelope and print it.
 * MCP results: {"content":[{"type":"text","text":"..."}],"isError":...}
 * Returns 1 if the result was an error, 0 otherwise. */
static int cli_print_mcp_result(const char *result) {
    yyjson_doc *doc = yyjson_read(result, strlen(result), 0);
    if (!doc) {
        printf("%s\n", result);
        return 0;
    }

    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *err_val = yyjson_obj_get(root, "isError");
    bool is_error = err_val && yyjson_get_bool(err_val);

    const char *text = NULL;
    yyjson_val *content = yyjson_obj_get(root, "content");
    if (yyjson_is_arr(content) && yyjson_arr_size(content) > 0) {
        yyjson_val *tv = yyjson_obj_get(yyjson_arr_get_first(content), "text");
        text = tv ? yyjson_get_str(tv) : NULL;
    }

    if (text) {
        (void)fprintf(is_error ? stderr : stdout, "%s\n", text);
    } else {
        printf("%s\n", result);
    }

    yyjson_doc_free(doc);
    return is_error ? SKIP_ONE : 0;
}

/* Strip a flag from argv, returning true if found. */
static bool cli_strip_flag(int *argc, char **argv, const char *flag) {
    for (int i = 0; i < *argc; i++) {
        if (strcmp(argv[i], flag) != 0) {
            continue;
        }
        for (int j = i; j < *argc - SKIP_ONE; j++) {
            argv[j] = argv[j + SKIP_ONE];
        }
        (*argc)--;
        return true;
    }
    return false;
}

enum { CLI_SLURP_CHUNK = 4096 };

/* Read an open stream fully into a heap, NUL-terminated string. Caller frees.
 * Returns NULL on allocation failure. Reads binary-clean (UTF-8 JSON, no shell
 * quoting needed). */
static char *cli_slurp_stream(FILE *f) {
    size_t cap = CLI_SLURP_CHUNK;
    size_t len = 0;
    char *buf = malloc(cap);
    if (!buf) {
        return NULL;
    }
    char tmp[CLI_SLURP_CHUNK];
    size_t n;
    while ((n = fread(tmp, 1, sizeof(tmp), f)) > 0) {
        if (len + n + 1 > cap) {
            while (len + n + 1 > cap) {
                cap *= 2;
            }
            char *nb = realloc(buf, cap);
            if (!nb) {
                free(buf);
                return NULL;
            }
            buf = nb;
        }
        memcpy(buf + len, tmp, n);
        len += n;
    }
    buf[len] = '\0';
    return buf;
}

/* Slurp a file path into a heap, NUL-terminated string. Caller frees. */
static char *cli_slurp_file(const char *path) {
    FILE *f = cbm_fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    char *s = cli_slurp_stream(f);
    (void)fclose(f);
    return s;
}

/* True if the first non-whitespace byte of s is '{' (raw-JSON detection). */
static bool cli_first_nonspace_is_brace(const char *s) {
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') {
        s++;
    }
    return *s == '{';
}

/* Resolve a tool's JSON arguments. Precedence: --args-file, then raw JSON
 * (back-compat), then --flags, then piped stdin, then empty {}. Returns the
 * JSON text, or NULL after printing the reason. *heap_args receives the block
 * the caller frees, if any. */
static const char *cli_resolve_args(const char *tool_name, int argc, char **argv, bool quiet,
                                    char **heap_args) {
    *heap_args = NULL;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--args-file") != 0) {
            continue;
        }
        if (i + SKIP_ONE >= argc) {
            (void)fprintf(stderr, "error: --args-file requires a path argument\n");
            return NULL;
        }
        *heap_args = cli_slurp_file(argv[i + SKIP_ONE]);
        if (!*heap_args) {
            (void)fprintf(stderr, "error: cannot read args file '%s'\n", argv[i + SKIP_ONE]);
        }
        return *heap_args;
    }
    if (argc >= SKIP_ONE && cli_first_nonspace_is_brace(argv[0])) {
        /* raw-JSON back-compat: cli <tool> '{"k":"v"}' (deprecated path). Warn on
         * STDERR only — stdout must stay clean JSON for piping. */
        if (!quiet) {
            (void)fprintf(stderr,
                          "warning: passing raw JSON to 'cli %s' is deprecated and "
                          "will be removed in a future release; use flags (run 'cli "
                          "%s --help'), --args-file <path>, or piped stdin.\n",
                          tool_name, tool_name);
        }
        return argv[0];
    }
    if (argc >= SKIP_ONE && strncmp(argv[0], "--", 2) == 0) {
        /* flag form: cli <tool> --flag value --bare-bool ... */
        char *err = NULL;
        *heap_args = cbm_cli_build_args_json(tool_name, argc, argv, &err);
        if (!*heap_args) {
            (void)fprintf(stderr, "error: %s\n", err ? err : "invalid arguments");
        }
        free(err);
        return *heap_args;
    }
    if (cbm_cli_args_from_stdin_allowed(tool_name, cbm_cli_stdin_kind(0))) {
        /* piped stdin (UTF-8 clean, no shell quoting): cli <tool> < args.json.
         * Gated (#1359): a call complete without arguments must not read a pipe
         * nobody is going to write to or close — see the WHY on the predicate. */
        *heap_args = cli_slurp_stream(stdin);
        if (*heap_args && (*heap_args)[0]) {
            return *heap_args;
        }
    }
    return "{}";
}

/* "find_symbol TaskGr --kind type": the name needs no flag. NULL when out of memory. */
static char **cli_name_the_name(int *argc, char **argv) {
    char **named = calloc((size_t)*argc + 2, sizeof(*named));
    if (named) {
        named[0] = "--name";
        memcpy(named + 1, argv, (size_t)*argc * sizeof(*named));
        (*argc)++;
    }
    return named;
}

static void cli_relay_worker_log(const char *line, void *context) {
    (void)context;
    cbm_progress_sink_fn(line);
}

static int run_cli(int argc, char **argv) {
    cbm_cli_output_flags_t output_flags;
    char output_error[CBM_SZ_512] = {0};
    if (!cbm_cli_output_flags_parse(&argc, argv, &output_flags, output_error,
                                    sizeof(output_error))) {
        (void)fprintf(stderr, "error: %s\n",
                      output_error[0] ? output_error : "invalid output mode");
        (void)fprintf(stderr, CBM_CLI_USAGE);
        return SKIP_ONE;
    }
    cbm_cli_diagnostics_configure(output_flags.quiet_requested, output_flags.verbose_requested);
    if (argc == 1 && (strcmp(argv[0], "--help") == 0 || strcmp(argv[0], "-h") == 0)) {
        (void)fputs(CBM_CLI_USAGE, stdout);
        return 0;
    }
    bool raw_json = cli_strip_flag(&argc, argv, "--json");
    if (argc < SKIP_ONE) {
        (void)fprintf(stderr, CBM_CLI_USAGE);
        return SKIP_ONE;
    }

    const char *tool_name = argv[0];
    int rem_argc = argc - SKIP_ONE; /* args following the tool name */
    char **rem_argv = argv + SKIP_ONE;

    /* --help / -h : print per-tool help (from the tool's input_schema) and exit
     * before any server work. */
    for (int i = 0; i < rem_argc; i++) {
        if (strcmp(rem_argv[i], "--help") == 0 || strcmp(rem_argv[i], "-h") == 0) {
            if (cbm_cli_print_tool_help(tool_name) != 0) {
                (void)fprintf(stderr, "error: unknown tool '%s'\n", tool_name);
                return SKIP_ONE;
            }
            return 0;
        }
    }

    char *heap_args = NULL;
    char **named_argv = NULL;
    if (strcmp(tool_name, "find_symbol") == 0 && rem_argc > 0 && rem_argv[0][0] != '-' &&
        !cli_first_nonspace_is_brace(rem_argv[0])) {
        named_argv = cli_name_the_name(&rem_argc, rem_argv);
        rem_argv = named_argv ? named_argv : rem_argv;
    }
    const char *args_json =
        cli_resolve_args(tool_name, rem_argc, rem_argv, output_flags.quiet_requested, &heap_args);
    free(named_argv);
    if (!args_json) {
        return SKIP_ONE;
    }

    main_mem_init();
    bool progress = cbm_cli_progress_enabled(output_flags.progress_requested,
                                             output_flags.quiet_requested, _isatty(2) != 0);
    uint64_t progress_started_ms = cbm_now_ms();
    if (progress) {
        cbm_progress_sink_init(stderr);
        cbm_cli_progress_start(stderr, tool_name);
    }

    cbm_config_t *config = cbm_config_open(cbm_resolve_cache_dir());
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    char *result = NULL;
    if (srv) {
        cbm_mcp_server_set_background_tasks(srv, false);
        cbm_mcp_server_set_config(srv, config);
        if (progress) {
            cbm_mcp_server_set_index_log_callback(srv, cli_relay_worker_log, NULL);
        }
        result = cbm_mcp_handle_tool(srv, tool_name, args_json);
    }
    int exit_code = SKIP_ONE;
    if (!result) {
        (void)fprintf(stderr, "error: failed to run the tool\n");
    } else {
        if (raw_json) {
            printf("%s\n", result);
            /* Raw JSON changes presentation only: a tool error keeps its failing
             * process status. */
            exit_code = cbm_cli_mcp_result_is_error(result) ? SKIP_ONE : 0;
        } else {
            exit_code = cli_print_mcp_result(result);
        }
        /* One place for both presentations: a gate reading the status must get
         * the same verdict whether or not the caller asked for --json. */
        if (strcmp(tool_name, "index_repository") == 0) {
            exit_code = cbm_cli_index_exit_status(result, exit_code);
        }
    }
    free(result);
    cbm_mcp_server_free(srv);
    cbm_config_close(config);
    if (progress) {
        cbm_progress_sink_fini();
        cbm_cli_progress_finish(stderr, tool_name, exit_code == 0,
                                cbm_now_ms() - progress_started_ms);
    }
    free(heap_args);
    return exit_code;
}

/* ── symbols: what the scanner finds, as TSV ────────────────────── */

typedef struct {
    cbm_source_t source;
    cbm_sym_sink_t sink;
    bool failed;
} symbols_run_t;

static void symbols_of_file(symbols_run_t *run, const char *path) {
    wchar_t *wide = cbm_path_to_wide(path);
    int64_t size = cbm_file_size(path);
    cbm_source_status_t status =
        wide ? cbm_source_read(&run->source, wide, size > 0 ? (uint64_t)size : 0)
             : CBM_SOURCE_NO_MEMORY;
    free(wide);
    const char *problem = cbm_source_status_text(status);
    if (status == CBM_SOURCE_OK) {
        const cbm_lang_module_t *lang = cbm_source_lang(path, &run->source);
        if (!lang) {
            problem = "no scanner for this kind of file";
        } else if (!cbm_source_scan(lang, path, &run->source, &run->sink)) {
            problem = "crashed the scanner";
        } else {
            cbm_sym_print_tsv(stdout, path, lang, &run->sink);
            return;
        }
    }
    (void)fprintf(stderr, "%s: %s\n", path, problem);
    run->failed = true;
}

/* One path per line. */
static void symbols_of_list(symbols_run_t *run, const char *list_path) {
    char *list = strcmp(list_path, "-") == 0 ? cli_slurp_stream(stdin) : cli_slurp_file(list_path);
    if (!list) {
        (void)fprintf(stderr, "%s: cannot be read\n", list_path);
        run->failed = true;
        return;
    }
    char *rest = NULL;
    for (char *path = strtok_s(list, "\r\n", &rest); path; path = strtok_s(NULL, "\r\n", &rest)) {
        symbols_of_file(run, path);
    }
    free(list);
}

static int run_symbols(int argc, char **argv) {
    if (argc < 1 || strcmp(argv[0], "--help") == 0) {
        (void)fprintf(stderr, "usage: codebase-memory-mcp symbols <file|@list|@-> ...\n"
                              "Prints path, line, kind, scope and name, separated by tabs.\n");
        return argc < 1 ? MAIN_EXIT_USAGE : EXIT_SUCCESS;
    }
    (void)_setmode(_fileno(stdout), _O_BINARY);
    (void)setvbuf(stdout, NULL, _IOFBF, CBM_SZ_64K);
    symbols_run_t run = {0};
    cbm_sym_sink_init(&run.sink);
    for (int i = 0; i < argc; i++) {
        if (argv[i][0] == '@') {
            symbols_of_list(&run, argv[i] + 1);
        } else {
            symbols_of_file(&run, argv[i]);
        }
    }
    cbm_sym_sink_free(&run.sink);
    cbm_source_free(&run.source);
    return fflush(stdout) == 0 && !run.failed ? EXIT_SUCCESS : EXIT_FAILURE;
}

/* ── MCP server ─────────────────────────────────────────────────── */

/* The optional background watcher (config auto_watch, off by default). */
typedef struct {
    cbm_store_t *store;
    cbm_watcher_t *watcher;
    cbm_thread_t thread;
    bool started;
    atomic_int cancel_requested; /* stops a running refresh at shutdown */
    void *prune_lock;            /* project write lock held while pruning */
} main_watcher_t;

static void *main_watcher_thread(void *watcher) {
    (void)cbm_watcher_run(watcher, MAIN_WATCH_INTERVAL_MS);
    return NULL;
}

static void main_watcher_start(main_watcher_t *w, cbm_config_t *config) {
    if (!cbm_config_get_bool(config, CBM_CONFIG_AUTO_WATCH, false)) {
        return;
    }
    w->store = cbm_store_open_memory();
    w->watcher =
        w->store ? cbm_watcher_new(w->store, cbm_mcp_watcher_index, &w->cancel_requested) : NULL;
    if (w->watcher) {
        cbm_watcher_set_project_mutation_guard(w->watcher, cbm_mcp_watcher_lock_project,
                                               cbm_mcp_watcher_unlock_project, NULL,
                                               &w->prune_lock);
    }
    if (w->watcher && cbm_config_get_bool(config, CBM_CONFIG_WATCH_NON_GIT, false)) {
        cbm_watcher_set_poll_non_git(w->watcher, true);
    }
    w->started =
        w->watcher && cbm_thread_create(&w->thread, 0, main_watcher_thread, w->watcher) == 0;
    if (!w->started) {
        cbm_log_warn("watcher.unavailable", "action", "continue_without_auto_watch");
        cbm_watcher_free(w->watcher);
        w->watcher = NULL;
    }
}

static void main_watcher_stop(main_watcher_t *w) {
    if (w->started) {
        atomic_store_explicit(&w->cancel_requested, 1, memory_order_release);
        cbm_watcher_stop(w->watcher);
        (void)cbm_thread_join(&w->thread);
    }
}

static void main_watcher_free(main_watcher_t *w) {
    cbm_watcher_free(w->watcher);
    if (w->store) {
        cbm_store_close(w->store);
    }
}

static int run_server(void) {
    if (!start_parent_watchdog()) {
        (void)fprintf(stderr, "codebase-memory-mcp: parent-death watchdog could not start\n");
        return EXIT_FAILURE;
    }
    main_mem_init();
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    if (!srv) {
        (void)fprintf(stderr, "codebase-memory-mcp: the MCP server could not start\n");
        return EXIT_FAILURE;
    }
    cbm_config_t *config = cbm_config_open(cbm_resolve_cache_dir());
    if (!config) {
        cbm_log_warn("config.unavailable", "action", "using_defaults");
    }
    static main_watcher_t watcher;
    main_watcher_start(&watcher, config);
    cbm_mcp_server_set_config(srv, config);
    cbm_mcp_server_set_watcher(srv, watcher.watcher);

    int rc = cbm_mcp_server_run(srv, stdin, stdout);

    /* The server's background jobs may still register watches, so they end
     * before the watcher they use is freed. */
    main_watcher_stop(&watcher);
    cbm_mcp_server_free(srv);
    main_watcher_free(&watcher);
    cbm_config_close(config);
    return rc == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}

/* ── Help ───────────────────────────────────────────────────────── */

static void print_help(void) {
    printf("codebase-memory-mcp %s\n\n", CBM_VERSION);
    printf("Usage:\n");
    printf("  codebase-memory-mcp              Run MCP server on stdio\n");
    printf("  codebase-memory-mcp cli [--quiet] [--progress] [--verbose] [--json] <tool> "
           "[args]\n");
    printf("                                      Run one tool, then exit\n");
    printf("  codebase-memory-mcp find_symbol <name> [--kind K] [--path P] [--limit N] "
           "[--project P]\n");
    printf("  codebase-memory-mcp symbols <file|@list> ...\n");
    printf(
        "                                      Print the symbols of files as TSV, without index\n");
    printf("  codebase-memory-mcp config <list|get|set|reset>\n");
    printf("  codebase-memory-mcp --version    Print version\n");
    printf("  codebase-memory-mcp --help       Print this help\n");
    printf("\nCLI output options:\n");
    printf("  --quiet       Show errors only; disable automatic terminal progress\n");
    printf("  --progress    Show lifecycle progress even with redirected stderr\n");
    printf("  --verbose     Include informational diagnostics\n");
    printf("  --json        Print the raw MCP result envelope\n");
    printf("  --quiet cannot be combined with --progress or outer --verbose.\n");
    printf("\nGlobal options:\n");
    printf("  --profile     Log phase timings\n");
    /* Rendered from the MCP tool registry (#1361). */
    char *tools_help = cbm_mcp_tools_help_list();
    if (tools_help) {
        printf("\n%s", tools_help);
        free(tools_help);
    }
}

/* ── Main ───────────────────────────────────────────────────────── */

int main(int argc, char **argv) {
    /* Must remain the first statement: it binds the allocators of SQLite and
     * tree-sitter, which must not have allocated anything yet. */
    cbm_alloc_init();
    int utf8_argc = 0;
    char **utf8_argv = cbm_win_utf8_argv(&utf8_argc);
    if (utf8_argv) {
        argc = utf8_argc;
        argv = utf8_argv;
    }
    cbm_cli_set_version(CBM_VERSION);
    cbm_index_supervisor_mark_host();

    /* --profile precedes the mode; everything after the mode is that mode's own
     * input (a search query may well contain "--profile"). */
    cbm_profile_init();
    while (argc > 1 && strcmp(argv[1], "--profile") == 0) {
        cbm_profile_enable();
        argv[1] = argv[0];
        argv++;
        argc--;
    }
    const char *mode = argc > 1 ? argv[1] : NULL;
    bool cli = mode && strcmp(mode, "cli") == 0;
    bool index_worker = cli && argc > 2 && strcmp(argv[2], "--index-worker") == 0;
    if (index_worker) {
        /* Before this process writes ANYTHING: its stderr is a file the
         * supervisor keeps for post-mortem, and setvbuf only binds before a
         * stream's first operation. */
        cbm_log_set_crash_durable(true);
    }
    /* Quiet by default: a client that never drains the server's stderr pipe must
     * not be able to block it with INFO records. A worker must log INFO, because
     * those records are its supervisor's quiet-timeout heartbeat. */
    cbm_log_init_for_process(!index_worker, index_worker);

    if (index_worker) {
        return run_index_worker(argc, argv);
    }
    if (cli) {
        return run_cli(argc - 2, argv + 2);
    }
    if (!mode) {
        return run_server();
    }
    if (strcmp(mode, "find_symbol") == 0) {
        return run_cli(argc - 1, argv + 1);
    }
    if (strcmp(mode, "symbols") == 0) {
        return run_symbols(argc - 2, argv + 2);
    }
    if (strcmp(mode, "config") == 0) {
        return cbm_cmd_config(argc - 2, argv + 2);
    }
    if (strcmp(mode, "--version") == 0) {
        printf("codebase-memory-mcp %s\n", CBM_VERSION);
        return EXIT_SUCCESS;
    }
    if (strcmp(mode, "--help") == 0 || strcmp(mode, "-h") == 0) {
        print_help();
        return EXIT_SUCCESS;
    }
    (void)fprintf(stderr, "codebase-memory-mcp: unknown argument '%s' (see --help)\n", mode);
    return MAIN_EXIT_USAGE;
}
