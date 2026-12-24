/*
 * test_exe.c — Checks of the built program itself, from the outside.
 *
 * Every test starts codebase-memory-mcp.exe with CreateProcess: the MCP server
 * over its stdin/stdout pipes, or one CLI call. They cover what the in-process
 * tests cannot: argument encoding, the pipes, the supervised index worker, the
 * lock between two processes, and the end of a server without a client.
 *
 * The program is searched next to the test runner; CBM_TEST_EXE overrides it.
 */
#include "../src/foundation/compat.h"
#include "../src/foundation/compat_fs.h"
#include "../src/foundation/constants.h"
#include "../src/foundation/platform.h"
#include "../src/foundation/subprocess.h"
#include "../src/foundation/win_utf8.h"
#include "test_framework.h"
#include "test_helpers.h"
#include <mcp/mcp.h>
#include <pipeline/pipeline.h>
#include <yyjson/yyjson.h>
#include <stdint.h>
#include <windows.h>

enum {
    EXE_CALL_TIMEOUT_MS = 120000, /* one tool call, a full index included */
    EXE_EXIT_TIMEOUT_MS = 20000,  /* from the last input to the end of the process */
    EXE_POLL_MS = 2,
};

/* ── Starting the program ──────────────────────────────────────── */

static const char *exe_path(void) {
    static char path[CBM_SZ_4K];
    if (path[0]) {
        return path;
    }
    if (!cbm_safe_getenv("CBM_TEST_EXE", path, sizeof(path), NULL) || !path[0]) {
        snprintf(path, sizeof(path), "%s", cbm_test_program_path);
        cbm_normalize_path_sep(path);
        char *slash = strrchr(path, '/');
        size_t used = slash ? (size_t)(slash - path) + 1U : 0U;
        snprintf(path + used, sizeof(path) - used, "codebase-memory-mcp.exe");
    }
    return path;
}

/* CreateProcessW with the three given standard handles (inheritable) and the
 * environment of this process. */
static HANDLE exe_spawn(const char *const *argv, const char *cwd, HANDLE in, HANDLE out,
                        HANDLE err) {
    char line[CBM_SZ_8K];
    if (!cbm_build_win_cmdline(line, sizeof(line), argv)) {
        return NULL;
    }
    wchar_t *wide_program = cbm_utf8_to_wide(argv[0]);
    wchar_t *wide_line = cbm_utf8_to_wide(line);
    wchar_t *wide_cwd = cwd ? cbm_utf8_to_wide(cwd) : NULL;
    STARTUPINFOW startup = {.cb = sizeof(startup),
                            .dwFlags = STARTF_USESTDHANDLES,
                            .hStdInput = in,
                            .hStdOutput = out,
                            .hStdError = err};
    PROCESS_INFORMATION child = {0};
    BOOL created = CreateProcessW(wide_program, wide_line, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL,
                                  wide_cwd, &startup, &child);
    free(wide_program);
    free(wide_line);
    free(wide_cwd);
    if (!created) {
        printf("\n  cannot start %s (error %lu)\n", argv[0], GetLastError());
        return NULL;
    }
    CloseHandle(child.hThread);
    return child.hProcess;
}

static HANDLE exe_open_inheritable(const char *path, DWORD access, DWORD disposition) {
    SECURITY_ATTRIBUTES inherit = {.nLength = sizeof(inherit), .bInheritHandle = TRUE};
    wchar_t *wide = cbm_utf8_to_wide(path);
    HANDLE file = CreateFileW(wide, access, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit,
                              disposition, FILE_ATTRIBUTE_NORMAL, NULL);
    free(wide);
    return file;
}

/* Wait for the end; a process that does not end in time is killed. Returns its
 * exit code, or -1. Closes the handle. */
static int exe_wait(HANDLE process, DWORD timeout_ms) {
    if (!process) {
        return -1;
    }
    DWORD code = (DWORD)-1;
    if (WaitForSingleObject(process, timeout_ms) == WAIT_OBJECT_0) {
        (void)GetExitCodeProcess(process, &code);
    } else {
        (void)TerminateProcess(process, 1);
        (void)WaitForSingleObject(process, EXE_EXIT_TIMEOUT_MS);
    }
    CloseHandle(process);
    return (int)code;
}

/* ── One CLI call ──────────────────────────────────────────────── */

typedef struct {
    HANDLE process;
    char output_path[CBM_SZ_1K];
} cli_run_t;

/* Start `exe <args...>` with stdout and stderr in `output_path`. */
static bool cli_start(cli_run_t *run, const char *output_path, const char *cwd,
                      const char *const *args) {
    const char *argv[24] = {exe_path()};
    for (size_t i = 0; args[i] && i + 2U < sizeof(argv) / sizeof(argv[0]); i++) {
        argv[i + 1U] = args[i];
    }
    snprintf(run->output_path, sizeof(run->output_path), "%s", output_path);
    HANDLE in = exe_open_inheritable("NUL", GENERIC_READ, OPEN_EXISTING);
    HANDLE out = exe_open_inheritable(output_path, GENERIC_WRITE, CREATE_ALWAYS);
    run->process = exe_spawn(argv, cwd, in, out, out);
    CloseHandle(in);
    CloseHandle(out);
    return run->process != NULL;
}

/* Exit code of the call; *output receives everything it printed (caller frees). */
static int cli_finish(cli_run_t *run, char **output) {
    int code = exe_wait(run->process, EXE_CALL_TIMEOUT_MS);
    int64_t size = cbm_file_size(run->output_path);
    FILE *file = cbm_fopen(run->output_path, "rb");
    char *text = calloc(size > 0 ? (size_t)size + 1U : 1U, 1U);
    if (file) {
        (void)fread(text, 1U, size > 0 ? (size_t)size : 0U, file);
        (void)fclose(file);
    }
    *output = text;
    return code;
}

/* ── One MCP session ───────────────────────────────────────────── */

typedef struct {
    HANDLE process;
    HANDLE to_server;
    HANDLE from_server;
    char *received; /* read but not yet returned */
    size_t length;
    size_t capacity;
    int next_id;
} mcp_session_t;

/* A pipe whose `mine` end the child does not inherit. */
static bool session_pipe(HANDLE *child_end, HANDLE *mine, bool child_reads) {
    SECURITY_ATTRIBUTES inherit = {.nLength = sizeof(inherit), .bInheritHandle = TRUE};
    HANDLE read_end;
    HANDLE write_end;
    if (!CreatePipe(&read_end, &write_end, &inherit, CBM_SZ_64K)) {
        return false;
    }
    *child_end = child_reads ? read_end : write_end;
    *mine = child_reads ? write_end : read_end;
    return SetHandleInformation(*mine, HANDLE_FLAG_INHERIT, 0) != 0;
}

/* Start `argv` with its stdin and stdout connected to the session. */
static bool session_start_program(mcp_session_t *session, const char *const *argv,
                                  const char *cwd) {
    memset(session, 0, sizeof(*session));
    session->next_id = 1;
    HANDLE child_in;
    HANDLE child_out;
    if (!session_pipe(&child_in, &session->to_server, true) ||
        !session_pipe(&child_out, &session->from_server, false)) {
        return false;
    }
    HANDLE null = exe_open_inheritable("NUL", GENERIC_WRITE, OPEN_EXISTING);
    session->process = exe_spawn(argv, cwd, child_in, child_out, null);
    CloseHandle(child_in);
    CloseHandle(child_out);
    CloseHandle(null);
    return session->process != NULL;
}

static bool session_start(mcp_session_t *session, const char *cwd) {
    const char *argv[] = {exe_path(), NULL};
    return session_start_program(session, argv, cwd);
}

static bool session_send(mcp_session_t *session, const char *text) {
    DWORD written = 0;
    size_t length = strlen(text);
    return WriteFile(session->to_server, text, (DWORD)length, &written, NULL) && written == length;
}

/* Take what the server has written. False when the pipe is closed: the last
 * process that held the write end is gone. */
static bool session_pump(mcp_session_t *session) {
    DWORD available = 0;
    if (!PeekNamedPipe(session->from_server, NULL, 0, NULL, &available, NULL)) {
        return false;
    }
    if (available == 0) {
        Sleep(EXE_POLL_MS);
        return true;
    }
    if (session->length + available + 1U > session->capacity) {
        session->capacity = (session->length + available + 1U) * 2U;
        session->received = realloc(session->received, session->capacity);
    }
    DWORD got = 0;
    if (!ReadFile(session->from_server, session->received + session->length, available, &got,
                  NULL)) {
        return false;
    }
    session->length += got;
    session->received[session->length] = '\0';
    return true;
}

/* The next line of the server's stdout without its end (caller frees); NULL
 * after the timeout or at the end of the output. */
static char *session_read_line(mcp_session_t *session, DWORD timeout_ms) {
    ULONGLONG deadline = GetTickCount64() + timeout_ms;
    for (;;) {
        char *end = session->length ? memchr(session->received, '\n', session->length) : NULL;
        if (end) {
            size_t line = (size_t)(end - session->received);
            char *text = malloc(line + 1U);
            memcpy(text, session->received, line);
            text[line > 0 && text[line - 1U] == '\r' ? line - 1U : line] = '\0';
            session->length -= line + 1U;
            memmove(session->received, end + 1, session->length + 1U);
            return text;
        }
        if (GetTickCount64() > deadline || !session_pump(session)) {
            return NULL;
        }
    }
}

/* The next message, which must be a JSON-RPC answer to `id`. Caller frees. */
static yyjson_doc *session_read_answer(mcp_session_t *session, int id) {
    char *line = session_read_line(session, EXE_CALL_TIMEOUT_MS);
    yyjson_doc *doc = line ? yyjson_read(line, strlen(line), 0) : NULL;
    if (!doc || yyjson_get_int(yyjson_obj_get(yyjson_doc_get_root(doc), "id")) != id) {
        printf("\n  no answer to request %d: %.300s\n", id, line ? line : "(nothing)");
        yyjson_doc_free(doc);
        doc = NULL;
    }
    free(line);
    return doc;
}

/* The text of a tools/call answer (caller frees), or NULL. */
static char *answer_text(yyjson_doc *doc, bool *is_error) {
    yyjson_val *result = yyjson_obj_get(yyjson_doc_get_root(doc), "result");
    *is_error = yyjson_get_bool(yyjson_obj_get(result, "isError"));
    const char *text = yyjson_get_str(
        yyjson_obj_get(yyjson_arr_get_first(yyjson_obj_get(result, "content")), "text"));
    return text ? cbm_strdup(text) : NULL;
}

/* Send one tools/call without waiting; returns its id. */
static int session_send_call(mcp_session_t *session, const char *tool, const char *args) {
    char request[CBM_SZ_4K];
    int id = session->next_id++;
    snprintf(request, sizeof(request),
             "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"tools/call\",\"params\":{\"name\":\"%s\","
             "\"arguments\":%s}}\n",
             id, tool, args);
    return session_send(session, request) ? id : -1;
}

static char *session_call(mcp_session_t *session, const char *tool, const char *args,
                          bool *is_error) {
    int id = session_send_call(session, tool, args);
    yyjson_doc *doc = id > 0 ? session_read_answer(session, id) : NULL;
    char *text = answer_text(doc, is_error);
    yyjson_doc_free(doc);
    return text;
}

/* A successful call whose answer contains `expected`. */
static bool session_expect(mcp_session_t *session, const char *tool, const char *args,
                           const char *expected) {
    bool is_error = true;
    char *text = session_call(session, tool, args, &is_error);
    bool ok = text && !is_error && strstr(text, expected) != NULL;
    if (!ok) {
        printf("\n  %s %s\n  wants: %s\n  got%s: %.600s\n", tool, args, expected,
               is_error ? " an error" : "", text ? text : "(nothing)");
    }
    free(text);
    return ok;
}

/* The handshake every client makes; returns the initialize answer. */
static yyjson_doc *session_initialize(mcp_session_t *session) {
    char request[CBM_SZ_512];
    int id = session->next_id++;
    snprintf(request, sizeof(request),
             "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"initialize\",\"params\":{"
             "\"protocolVersion\":\"2025-06-18\",\"capabilities\":{},"
             "\"clientInfo\":{\"name\":\"test\",\"version\":\"1\"}}}\n"
             "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\n",
             id);
    return session_send(session, request) ? session_read_answer(session, id) : NULL;
}

/* Close the input, as a client that leaves does. Returns the exit code; *clean
 * is false when the server printed anything more. */
static int session_end(mcp_session_t *session, bool *clean) {
    CloseHandle(session->to_server);
    char *extra = session_read_line(session, EXE_EXIT_TIMEOUT_MS);
    *clean = !extra && session->length == 0;
    free(extra);
    int code = exe_wait(session->process, EXE_EXIT_TIMEOUT_MS);
    CloseHandle(session->from_server);
    free(session->received);
    memset(session, 0, sizeof(*session));
    return code;
}

/* ── A project and a cache with Cyrillic names ─────────────────── */

typedef struct {
    char base[CBM_SZ_512];
    char project[CBM_SZ_1K];
    char cache[CBM_SZ_1K];
    char output[CBM_SZ_1K]; /* of a CLI call */
    char *saved_cache;
} exe_fixture_t;

static bool exe_fixture_open(exe_fixture_t *fx) {
    memset(fx, 0, sizeof(*fx));
    if (!cbm_file_exists(exe_path())) {
        printf("\n  the program is missing: %s\n  build it, or name it in CBM_TEST_EXE\n",
               exe_path());
        return false;
    }
    snprintf(fx->base, sizeof(fx->base), "%s/cbm-exe-XXXXXX", cbm_tmpdir());
    if (!cbm_mkdtemp(fx->base)) {
        return false;
    }
    cbm_normalize_path_sep(fx->base);
    snprintf(fx->project, sizeof(fx->project), "%s/Мой проект", fx->base);
    snprintf(fx->cache, sizeof(fx->cache), "%s/Кэш индекса", fx->base);
    snprintf(fx->output, sizeof(fx->output), "%s/output.txt", fx->base);
    char saved[CBM_SZ_4K];
    const char *cache = cbm_safe_getenv("CBM_CACHE_DIR", saved, sizeof(saved), NULL);
    fx->saved_cache = cache ? cbm_strdup(cache) : NULL;
    static const struct {
        const char *path;
        const char *source;
    } files[] = {
        {"Исходники/Движок.cpp", "#include \"Двигатель.h\"\n"
                                 "// Запускает двигатель\n"
                                 "int StartEngine(int speed) { return ReadGauge() + speed; }\n"
                                 "int ЗапуститьДвигатель() { return StartEngine(1); }\n"},
        {"Исходники/Двигатель.h", "#pragma once\n#define ENGINE_LIMIT 7\n"
                                  "inline int ReadGauge() { return ENGINE_LIMIT; }\n"},
        {"Скрипты/Класс.cs", "class Gear { public int Turn(int x) { return x; } }\n"},
        {"crate/src/lib.rs", "pub fn spin(x: i32) -> i32 { x + 1 }\n"},
        {"Заметки.txt", "Not source code.\n"},
    };
    bool ok = th_mkdir_p(fx->cache) == 0 && cbm_setenv("CBM_CACHE_DIR", fx->cache, 1) == 0;
    for (size_t i = 0; ok && i < sizeof(files) / sizeof(files[0]); i++) {
        ok = th_write_file(TH_PATH(fx->project, files[i].path), files[i].source) == 0;
    }
    return ok;
}

static void exe_fixture_close(exe_fixture_t *fx) {
    if (fx->saved_cache) {
        (void)cbm_setenv("CBM_CACHE_DIR", fx->saved_cache, 1);
    } else {
        (void)cbm_unsetenv("CBM_CACHE_DIR");
    }
    free(fx->saved_cache);
    if (fx->base[0]) {
        (void)th_rmtree(fx->base);
    }
}

/* More files, so that an index takes long enough to be met while it runs. */
static bool exe_fixture_grow(const exe_fixture_t *fx, int files) {
    for (int i = 0; i < files; i++) {
        char name[64];
        char source[CBM_SZ_512];
        snprintf(name, sizeof(name), "many/f%03d.cpp", i);
        snprintf(source, sizeof(source),
                 "struct S%d { int value; int get() const { return value; } };\n"
                 "int make%d(int x) { S%d s{x}; return s.get(); }\n"
                 "int chain%d(int x) { return make%d(x) + make%d(x + 1); }\n",
                 i, i, i, i, i, i > 0 ? i - 1 : 0);
        if (th_write_file(TH_PATH(fx->project, name), source) != 0) {
            return false;
        }
    }
    return true;
}

/* Every file and folder below `path` with its size and time, one per line. */
static void exe_snapshot(const char *path, char *out, size_t size) {
    cbm_dir_t *dir = cbm_opendir(path);
    cbm_dirent_t *entry;
    while (dir && (entry = cbm_readdir(dir)) != NULL) {
        char child[CBM_SZ_2K];
        cbm_path_info_t info = {0};
        snprintf(child, sizeof(child), "%s/%s", path, entry->name);
        (void)cbm_path_info_utf8(child, &info);
        size_t used = strlen(out);
        snprintf(out + used, size - used, "%s %lld %lld\n", child, (long long)info.size,
                 (long long)(info.is_directory ? 0 : info.mtime_ns));
        if (info.is_directory) {
            exe_snapshot(child, out, size);
        }
    }
    cbm_closedir(dir);
}

/* The graph of C# and Rust is built behind the answer of index_repository. */
static bool session_wait_for_graph(mcp_session_t *session, const char *root, const char *name) {
    char args[CBM_SZ_2K];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\"%s%s%s,\"status\":true}", root,
             name ? ",\"name\":\"" : "", name ? name : "", name ? "\"" : "");
    ULONGLONG deadline = GetTickCount64() + EXE_EXIT_TIMEOUT_MS;
    while (GetTickCount64() < deadline) {
        bool is_error = false;
        char *text = session_call(session, "index_repository", args, &is_error);
        bool done = text && strstr(text, "\"state\":\"succeeded\"");
        bool goes_on = text && strstr(text, "\"state\":\"running\"");
        free(text);
        if (done || !goes_on) {
            return done;
        }
        Sleep(20);
    }
    return false;
}

/* ── Tests ─────────────────────────────────────────────────────── */

TEST(exe_mcp_session_over_stdio) {
    exe_fixture_t fx;
    ASSERT_TRUE(exe_fixture_open(&fx));
    mcp_session_t session;
    ASSERT_TRUE(session_start(&session, NULL));

    yyjson_doc *doc = session_initialize(&session);
    ASSERT_NOT_NULL(doc);
    yyjson_val *result = yyjson_obj_get(yyjson_doc_get_root(doc), "result");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(result, "protocolVersion")), "2025-06-18");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(yyjson_obj_get(result, "serverInfo"), "name")),
                  "codebase-memory-mcp");
    yyjson_doc_free(doc);

    static const char *const tools[] = {
        "index_repository",     "find_symbol",      "find_references", "search_graph",
        "trace_path",           "get_code_snippet", "get_file_outline", "list_projects",
        "delete_project",       "index_status",     "check_index_coverage"};
    const size_t tool_count = sizeof(tools) / sizeof(tools[0]);
    ASSERT_TRUE(
        session_send(&session, "{\"jsonrpc\":\"2.0\",\"id\":900,\"method\":\"tools/list\"}\n"));
    doc = session_read_answer(&session, 900);
    ASSERT_NOT_NULL(doc);
    yyjson_val *listed =
        yyjson_obj_get(yyjson_obj_get(yyjson_doc_get_root(doc), "result"), "tools");
    ASSERT_EQ(yyjson_arr_size(listed), tool_count);
    for (size_t i = 0; i < tool_count; i++) {
        bool found = false;
        size_t index;
        size_t max;
        yyjson_val *tool;
        yyjson_arr_foreach(listed, index, max, tool) {
            found = found || yyjson_equals_str(yyjson_obj_get(tool, "name"), tools[i]);
        }
        ASSERT_TRUE(found);
    }
    yyjson_doc_free(doc);

    /* A client may write many messages at once; each gets its own answer. */
    ASSERT_TRUE(session_send(&session, "{\"jsonrpc\":\"2.0\",\"id\":901,\"method\":\"ping\"}\n"
                                       "{\"jsonrpc\":\"2.0\",\"id\":902,\"method\":\"no/such\"}\n"
                                       "{\"jsonrpc\":\"2.0\",\"id\":903,\"method\":\"ping\"}\n"));
    for (int id = 901; id <= 903; id++) {
        doc = session_read_answer(&session, id);
        ASSERT_NOT_NULL(doc);
        ASSERT_EQ(yyjson_obj_get(yyjson_doc_get_root(doc), "error") != NULL, id == 902);
        yyjson_doc_free(doc);
    }

    char args[CBM_SZ_2K];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\",\"name\":\"session\"}", fx.project);
    ASSERT_TRUE(session_expect(&session, "index_repository", args, "\"status\":\"indexed\""));
    ASSERT_TRUE(session_expect(&session, "search_graph",
                               "{\"project\":\"session\",\"name_pattern\":\"^StartEngine$\"}",
                               "StartEngine"));
    ASSERT_TRUE(session_expect(&session, "trace_path",
                               "{\"project\":\"session\",\"function_name\":\"StartEngine\","
                               "\"direction\":\"outbound\"}",
                               "ReadGauge"));
    ASSERT_TRUE(session_expect(&session, "find_references",
                               "{\"name\":\"ReadGauge\",\"relation\":\"callers\"}", "StartEngine"));
    /* Without auto_watch, which is off by default, nothing watches the project. */
    ASSERT_TRUE(session_expect(&session, "index_status",
                               "{\"project\":\"session\",\"format\":\"json\"}", "\"no_watcher\""));

    bool clean = false;
    ASSERT_EQ(session_end(&session, &clean), 0);
    ASSERT_TRUE(clean);
    exe_fixture_close(&fx);
    PASS();
}

/* A project whose folders, files, cache folder and even functions have Cyrillic
 * names: indexed, searched, read, and still there for the next process. */
TEST(exe_indexes_project_with_cyrillic_names) {
    exe_fixture_t fx;
    ASSERT_TRUE(exe_fixture_open(&fx));
    char args[CBM_SZ_2K];
    for (int run = 0; run < 2; run++) {
        mcp_session_t session;
        ASSERT_TRUE(session_start(&session, NULL));
        yyjson_doc_free(session_initialize(&session));
        if (run == 0) {
            snprintf(args, sizeof(args), "{\"repo_path\":\"%s\"}", fx.project);
            ASSERT_TRUE(
                session_expect(&session, "index_repository", args, "\"status\":\"indexed\""));
            ASSERT_TRUE(session_wait_for_graph(&session, fx.project, NULL));
        }
        /* The project answers to its real path. */
        ASSERT_TRUE(session_expect(&session, "list_projects", "{\"format\":\"json\"}", fx.project));
        static const struct {
            const char *tool;
            const char *rest;
            const char *expected;
        } calls[] = {
            {"search_graph", "\"name_pattern\":\"^StartEngine$\"", "Исходники/Движок.cpp"},
            {"search_graph", "\"name_pattern\":\"^ЗапуститьДвигатель$\"", "ЗапуститьДвигатель"},
            {"search_graph", "\"file_pattern\":\"Скрипты/*\",\"label\":\"Class\"", "Gear"},
            {"search_graph", "\"query\":\"ENGINE_LIMIT\"", "Исходники/Двигатель.h"},
            {"get_code_snippet", "\"qualified_name\":\"StartEngine\"", "ReadGauge() + speed"},
            {"get_file_outline", "\"file_path\":\"Исходники/Движок.cpp\"", "StartEngine"},
            {"find_references", "\"name\":\"StartEngine\"", "ЗапуститьДвигатель"},
            {"trace_path", "\"function_name\":\"StartEngine\",\"direction\":\"inbound\"",
             "ЗапуститьДвигатель"},
            {"check_index_coverage", "\"paths\":[\"Исходники/Движок.cpp\"]", "current"},
        };
        for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
            snprintf(args, sizeof(args), "{\"project\":\"%s\",%s}", fx.project, calls[i].rest);
            ASSERT_TRUE(session_expect(&session, calls[i].tool, args, calls[i].expected));
        }
        bool clean = false;
        ASSERT_EQ(session_end(&session, &clean), 0);
        ASSERT_TRUE(clean);
    }
    /* The database went into the named cache, not into a mangled one beside it. */
    char *project = cbm_project_name_from_path(fx.project);
    ASSERT_NOT_NULL(project);
    char db[CBM_SZ_2K];
    snprintf(db, sizeof(db), "%s/%s.db", fx.cache, project);
    ASSERT_GT(cbm_file_size(db), 0);
    free(project);
    exe_fixture_close(&fx);
    PASS();
}

/* The CLI takes its arguments from the wide command line: paths, names and
 * patterns in any script arrive as they were typed. */
TEST(exe_cli_accepts_cyrillic_arguments) {
    exe_fixture_t fx;
    ASSERT_TRUE(exe_fixture_open(&fx));
    char args_file[CBM_SZ_2K];
    snprintf(args_file, sizeof(args_file), "%s/Аргументы.json", fx.base);
    ASSERT_EQ(th_write_file(args_file, "{\"project\":\"cli\",\"name_pattern\":\"^StartEngine$\"}"),
              0);
    char header[CBM_SZ_2K];
    char list_file[CBM_SZ_2K];
    char list_arg[CBM_SZ_2K];
    snprintf(header, sizeof(header), "%s/Исходники/Двигатель.h", fx.project);
    snprintf(list_file, sizeof(list_file), "%s/список.txt", fx.base);
    snprintf(list_arg, sizeof(list_arg), "@%s", list_file);
    ASSERT_EQ(th_write_file(list_file, header), 0);
    const struct {
        const char *args[12];
        const char *cwd;
        int code;
        const char *expected;
    } calls[] = {
        {{"cli", "index_repository", "--repo-path", fx.project, "--name", "cli"},
         NULL,
         0,
         "indexed"},
        /* "." is the working directory, and an unnamed second index of the same
         * folder updates the project it already has. */
        {{"cli", "index_repository", "--repo-path", "."}, fx.project, 0, "\"project\":\"cli\""},
        {{"cli", "search_graph", "--project", "cli", "--name-pattern", "^ЗапуститьДвигатель$"},
         NULL,
         0,
         "Исходники/Движок.cpp"},
        {{"cli", "search_graph", "--project", fx.project, "--file-pattern=Скрипты/*"},
         NULL,
         0,
         "Gear"},
        {{"cli", "get_file_outline", "--project", "cli", "--file-path", "Исходники/Двигатель.h"},
         NULL,
         0,
         "ENGINE_LIMIT"},
        {{"cli", "search_graph", "--args-file", args_file}, NULL, 0, "StartEngine"},
        {{"cli", "find_symbol", "Двигатель"}, fx.project, 0, "Исходники/"},
        {{"find_symbol", "engine_lim", "--project", "cli"}, NULL, 0, "Исходники/Двигатель.h:"},
        {{"cli", "find_symbol", "--name", "gine_lim", "--kind", "macro"}, NULL, 0, "ENGINE_LIMIT"},
        {{"find_symbol", "engine", "--kind", "nonsense"}, NULL, 1, "unknown kind"},
        {{"symbols", header}, NULL, 0, "\tmacro\t\tENGINE_LIMIT"},
        {{"symbols", list_arg}, NULL, 0, "\tmacro\t\tENGINE_LIMIT"},
        {{"symbols", "no/such/file.h"}, NULL, 1, "cannot be read"},
        {{"symbols"}, NULL, 2, "usage"},
        {{"cli", "search_graph", "--project", "нет такого", "--query", "x"},
         NULL,
         1,
         "project not found"},
        {{"cli", "delete_project", "--project", "cli"}, NULL, 0, "deleted"},
        {{"--version"}, NULL, 0, "codebase-memory-mcp"},
        {{"--help"}, NULL, 0, "check_index_coverage"},
        {{"--нет-такого"}, NULL, 2, "unknown argument '--нет-такого'"},
    };
    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
        cli_run_t run;
        char *output = NULL;
        ASSERT_TRUE(cli_start(&run, fx.output, calls[i].cwd, calls[i].args));
        int code = cli_finish(&run, &output);
        bool ok = code == calls[i].code && strstr(output, calls[i].expected);
        if (!ok) {
            printf("\n  call %d: exit code %d (wants %d), wants \"%s\" in:\n%.800s\n", (int)i, code,
                   calls[i].code, calls[i].expected, output);
        }
        free(output);
        ASSERT_TRUE(ok);
    }
    exe_fixture_close(&fx);
    PASS();
}

/* One process at a time writes a project. This process holds the lock, so the
 * program must refuse at once, say why, and leave the database alone; reading
 * goes on. */
TEST(exe_refuses_project_that_another_process_indexes) {
    exe_fixture_t fx;
    ASSERT_TRUE(exe_fixture_open(&fx));
    const char *const index[] = {"cli",    "index_repository", "--repo-path", fx.project,
                                 "--name", "shared",           NULL};
    const char *const drop[] = {"cli", "delete_project", "--project", "shared", NULL};
    const char *const search[] = {
        "cli", "search_graph", "--project", "shared", "--name-pattern", "^StartEngine$", NULL};
    cli_run_t run;
    char *output = NULL;
    ASSERT_TRUE(cli_start(&run, fx.output, NULL, index));
    ASSERT_EQ(cli_finish(&run, &output), 0);
    free(output);

    void *lock = NULL;
    ASSERT_TRUE(cbm_mcp_watcher_lock_project(&lock, "shared"));
    const char *const *const refused[] = {index, drop};
    for (int i = 0; i < 2; i++) {
        ASSERT_TRUE(cli_start(&run, fx.output, NULL, refused[i]));
        ASSERT_EQ(cli_finish(&run, &output), 1);
        ASSERT_NOT_NULL(strstr(output, "already_indexing"));
        ASSERT_NOT_NULL(strstr(output, "already being indexed"));
        free(output);
    }
    ASSERT_TRUE(cli_start(&run, fx.output, NULL, search));
    ASSERT_EQ(cli_finish(&run, &output), 0);
    ASSERT_NOT_NULL(strstr(output, "StartEngine"));
    free(output);
    cbm_mcp_watcher_unlock_project(&lock, "shared");

    ASSERT_TRUE(cli_start(&run, fx.output, NULL, index));
    ASSERT_EQ(cli_finish(&run, &output), 0);
    free(output);
    exe_fixture_close(&fx);
    PASS();
}

/* Two real indexers of one new project at the same time: each either indexes or
 * is told that the other one does, and the published index is whole. */
TEST(exe_two_processes_index_one_project) {
    enum { RUNS = 2 };
    exe_fixture_t fx;
    ASSERT_TRUE(exe_fixture_open(&fx));
    ASSERT_TRUE(exe_fixture_grow(&fx, 200));
    const char *const index[] = {
        "cli", "index_repository", "--repo-path", fx.project, "--name", "raced", NULL};
    cli_run_t runs[RUNS];
    for (int i = 0; i < RUNS; i++) {
        char output_path[CBM_SZ_1K];
        snprintf(output_path, sizeof(output_path), "%s/output-%d.txt", fx.base, i);
        ASSERT_TRUE(cli_start(&runs[i], output_path, NULL, index));
    }
    int indexed = 0;
    for (int i = 0; i < RUNS; i++) {
        char *output = NULL;
        int code = cli_finish(&runs[i], &output);
        if (code == 0) {
            ASSERT_NOT_NULL(strstr(output, "indexed"));
            indexed++;
        } else {
            ASSERT_EQ(code, 1);
            ASSERT_NOT_NULL(strstr(output, "already_indexing"));
        }
        free(output);
    }
    ASSERT_GTE(indexed, 1);

    const char *const search[] = {
        "cli", "search_graph", "--project", "raced", "--name-pattern", "^chain199$", NULL};
    cli_run_t run;
    char *output = NULL;
    ASSERT_TRUE(cli_start(&run, fx.output, NULL, search));
    ASSERT_EQ(cli_finish(&run, &output), 0);
    ASSERT_NOT_NULL(strstr(output, "many/f199.cpp"));
    free(output);
    exe_fixture_close(&fx);
    PASS();
}

/* Indexing reads the project and writes only into the cache: the same files with
 * the same sizes and times, and nothing new, after a first and a second run. */
TEST(exe_indexing_leaves_project_unchanged) {
    enum { SNAPSHOT_SIZE = CBM_SZ_64K };
    exe_fixture_t fx;
    ASSERT_TRUE(exe_fixture_open(&fx));
    char *before = calloc(SNAPSHOT_SIZE, 1);
    char *after = calloc(SNAPSHOT_SIZE, 1);
    ASSERT_NOT_NULL(before);
    ASSERT_NOT_NULL(after);
    exe_snapshot(fx.project, before, SNAPSHOT_SIZE);
    ASSERT_NOT_NULL(strstr(before, "Исходники/Движок.cpp"));

    const char *const modes[] = {"full", "full", "fast"};
    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        const char *const index[] = {"cli",      "index_repository", "--repo-path",
                                     fx.project, "--name",           "unchanged",
                                     "--mode",   modes[i],           NULL};
        cli_run_t run;
        char *output = NULL;
        ASSERT_TRUE(cli_start(&run, fx.output, fx.project, index));
        ASSERT_EQ(cli_finish(&run, &output), 0);
        free(output);
        after[0] = '\0';
        exe_snapshot(fx.project, after, SNAPSHOT_SIZE);
        ASSERT_STR_EQ(after, before);
    }
    free(before);
    free(after);
    exe_fixture_close(&fx);
    PASS();
}

/* index_repository(async): the call returns at once, a second one joins the job,
 * a read meanwhile says that the index is not ready, status follows the job to
 * its end (#2144, #3132). A client that leaves during a job stops it. */
TEST(exe_async_index_job) {
    exe_fixture_t fx;
    ASSERT_TRUE(exe_fixture_open(&fx));
    ASSERT_TRUE(exe_fixture_grow(&fx, 200));
    mcp_session_t session;
    ASSERT_TRUE(session_start(&session, NULL));
    yyjson_doc_free(session_initialize(&session));

    char start[CBM_SZ_2K];
    char poll[CBM_SZ_2K];
    snprintf(start, sizeof(start), "{\"repo_path\":\"%s\",\"name\":\"job\",\"async\":true}",
             fx.project);
    snprintf(poll, sizeof(poll), "{\"repo_path\":\"%s\",\"name\":\"job\",\"status\":true}",
             fx.project);
    /* All three at once: the job cannot end before the last one is served. */
    int ids[] = {session_send_call(&session, "index_repository", start),
                 session_send_call(&session, "index_repository", start),
                 session_send_call(&session, "search_graph",
                                   "{\"project\":\"job\",\"query\":\"StartEngine\"}")};
    static const char *const expected[] = {"\"joined\":false", "\"joined\":true",
                                           "project is still being indexed"};
    for (int i = 0; i < 3; i++) {
        yyjson_doc *doc = session_read_answer(&session, ids[i]);
        ASSERT_NOT_NULL(doc);
        bool is_error = false;
        char *text = answer_text(doc, &is_error);
        ASSERT_NOT_NULL(text);
        ASSERT_NOT_NULL(strstr(text, expected[i]));
        ASSERT_EQ(is_error, i == 2);
        free(text);
        yyjson_doc_free(doc);
    }

    ULONGLONG deadline = GetTickCount64() + EXE_CALL_TIMEOUT_MS;
    bool succeeded = false;
    while (!succeeded && GetTickCount64() < deadline) {
        bool is_error = false;
        char *text = session_call(&session, "index_repository", poll, &is_error);
        ASSERT_NOT_NULL(text);
        ASSERT_FALSE(is_error);
        succeeded = strstr(text, "\"state\":\"succeeded\"") != NULL;
        ASSERT_TRUE(succeeded || strstr(text, "\"state\":\"running\""));
        free(text);
        Sleep(20);
    }
    ASSERT_TRUE(succeeded);
    ASSERT_TRUE(session_expect(&session, "search_graph",
                               "{\"project\":\"job\",\"name_pattern\":\"^chain199$\"}",
                               "many/f199.cpp"));

    /* Leave during a job of a new project: the server ends soon and cleanly. The
     * job may still have published its index, but then a whole one. */
    snprintf(start, sizeof(start), "{\"repo_path\":\"%s\",\"name\":\"left\",\"async\":true}",
             fx.project);
    ASSERT_TRUE(session_expect(&session, "index_repository", start, "\"state\":\"running\""));
    bool clean = false;
    ASSERT_EQ(session_end(&session, &clean), 0);
    ASSERT_TRUE(clean);
    if (cbm_file_exists(TH_PATH(fx.cache, "left.db"))) {
        const char *const search[] = {
            "cli", "search_graph", "--project", "left", "--name-pattern", "^chain199$", NULL};
        cli_run_t run;
        char *output = NULL;
        ASSERT_TRUE(cli_start(&run, fx.output, NULL, search));
        ASSERT_EQ(cli_finish(&run, &output), 0);
        ASSERT_NOT_NULL(strstr(output, "many/f199.cpp"));
        free(output);
    }
    exe_fixture_close(&fx);
    PASS();
}

/* One request of an editor; true if the answer has `expected`. */
static bool session_ask(mcp_session_t *session, const char *method, const char *params, const char *expected) {
    char request[CBM_SZ_4K];
    int id = session->next_id++;
    snprintf(request, sizeof(request), "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"%s\",\"params\":%s}\n", id,
             method, params);
    yyjson_doc *doc = session_send(session, request) ? session_read_answer(session, id) : NULL;
    char *text = yyjson_write(doc, 0, NULL);
    bool found = text && strstr(text, expected);
    free(text);
    yyjson_doc_free(doc);
    return found;
}

/* An editor lets a new project be indexed and asks meanwhile */
TEST(exe_editor_indexes_in_the_background) {
    exe_fixture_t fx;
    ASSERT_TRUE(exe_fixture_open(&fx));
    ASSERT_TRUE(exe_fixture_grow(&fx, 200));
    mcp_session_t session;
    ASSERT_TRUE(session_start(&session, NULL));
    yyjson_doc_free(session_initialize(&session));
    char params[CBM_SZ_2K];
    snprintf(params, sizeof(params), "{\"path\":\"%s/a.sln\"}", fx.project);
    ASSERT_TRUE(session_ask(&session, "editor/open", params, "\"state\":\"missing\""));
    ASSERT_TRUE(session_ask(&session, "editor/symbols", "{\"query\":\"chain\"}", "-32001"));
    ASSERT_TRUE(session_ask(&session, "editor/index", "{}", "-32602"));
    snprintf(params, sizeof(params), "{\"root\":\"%s\"}", fx.project);
    for (int round = 0; round < 2; round++) { /* a new one, and again */
        ASSERT_TRUE(session_ask(&session, "editor/index", round ? "{\"rescan\":true}" : params,
                                "\"state\":\"indexing\""));
        if (round) { /* the old index answers until then */
            ASSERT_TRUE(session_ask(&session, "editor/symbols", "{\"query\":\"chain199\"}", "many/f199.cpp"));
        }
        ULONGLONG deadline = GetTickCount64() + EXE_CALL_TIMEOUT_MS;
        while (!session_ask(&session, "editor/state", "{}", "\"state\":\"ready\"")) {
            ASSERT_TRUE(GetTickCount64() < deadline);
            Sleep(20);
        }
        ASSERT_TRUE(session_ask(&session, "editor/symbols", "{\"query\":\"chain199\"}", "many/f199.cpp"));
        ASSERT_FALSE(session_ask(&session, "editor/state", "{}", "problem"));
    }
    bool clean = false;
    ASSERT_EQ(session_end(&session, &clean), 0);
    ASSERT_TRUE(clean);
    exe_fixture_close(&fx);
    PASS();
}

/* A request that takes long: the client can cancel it and those that wait behind it, a ping is answered meanwhile, and
 * the end of the input ends the work. */
TEST(exe_cancels_what_nobody_waits_for) {
    exe_fixture_t fx;
    ASSERT_TRUE(exe_fixture_open(&fx));
    ASSERT_TRUE(exe_fixture_grow(&fx, 3000));
    mcp_session_t session;
    ASSERT_TRUE(session_start(&session, NULL));
    yyjson_doc_free(session_initialize(&session));
    char args[CBM_SZ_2K], cancel[CBM_SZ_256];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\",\"name\":\"long\",\"mode\":\"symbols\",\"rescan\":true}", fx.project);
    static const char format[] =
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/cancelled\",\"params\":{\"requestId\":%d}}\n";
    int running = session_send_call(&session, "index_repository", args);
    int waiting = session_send_call(&session, "index_repository", args);
    int last = session_send_call(&session, "list_projects", "{}");
    snprintf(cancel, sizeof(cancel), format, waiting);
    ASSERT_TRUE(session_send(&session, cancel));
    snprintf(cancel, sizeof(cancel), format, running);
    ASSERT_TRUE(session_send(&session, cancel));
    ULONGLONG start = GetTickCount64();
    yyjson_doc *doc = session_read_answer(&session, last); /* none for the cancelled ones */
    ASSERT_NOT_NULL(doc);
    yyjson_doc_free(doc);
    ASSERT_LT(GetTickCount64() - start, 5000);

    ASSERT_GT(session_send_call(&session, "index_repository", args), 0);
    ASSERT_GT(session_send_call(&session, "index_repository", args), 0);
    start = GetTickCount64();
    CloseHandle(session.to_server);
    ASSERT_EQ(exe_wait(session.process, EXE_EXIT_TIMEOUT_MS), 0);
    ASSERT_LT(GetTickCount64() - start, 6000);
    CloseHandle(session.from_server);
    free(session.received);

    /* A client that asks and closes its input still gets what is quick. */
    ASSERT_TRUE(session_start(&session, NULL));
    yyjson_doc_free(session_initialize(&session));
    last = session_send_call(&session, "list_projects", "{}");
    CloseHandle(session.to_server);
    doc = session_read_answer(&session, last);
    ASSERT_NOT_NULL(doc);
    yyjson_doc_free(doc);
    ASSERT_EQ(exe_wait(session.process, EXE_EXIT_TIMEOUT_MS), 0);
    CloseHandle(session.from_server);
    free(session.received);
    exe_fixture_close(&fx);
    PASS();
}

/* A small edit leaves a version in the memory of the server, a large change after it is written by another process: then
 * the file counts, not what is in memory. */
TEST(exe_large_change_after_a_small_one) {
    exe_fixture_t fx;
    ASSERT_TRUE(exe_fixture_open(&fx));
    ASSERT_TRUE(exe_fixture_grow(&fx, 300));
    mcp_session_t session;
    ASSERT_TRUE(session_start(&session, NULL));
    yyjson_doc_free(session_initialize(&session));
    char args[CBM_SZ_2K];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\",\"name\":\"steps\",\"mode\":\"symbols\"}", fx.project);
    ASSERT_TRUE(session_expect(&session, "index_repository", args, "\"ready\""));
    static const char callers[] = "{\"name\":\"make7\",\"relation\":\"callers\"}";
    ASSERT_TRUE(session_expect(&session, "find_references", callers, "total: 2"));

    ASSERT_EQ(th_write_file(TH_PATH(fx.project, "one.cpp"), "int one() { return make7(1); }\n"), 0);
    ASSERT_TRUE(session_expect(&session, "find_references", callers, "total: 3"));
    ASSERT_TRUE(session_expect(&session, "index_status", "{\"project\":\"steps\"}", "in the memory of this server"));

    ASSERT_EQ(th_rmtree(TH_PATH(fx.project, "many")), 0);
    ASSERT_TRUE(session_expect(&session, "find_references", "{\"name\":\"one\",\"relation\":\"callees\"}",
                               "unresolved: 1"));
    bool is_error = false, clean = false;
    char *text = session_call(&session, "find_references", callers, &is_error);
    ASSERT_NOT_NULL(text);
    ASSERT_FALSE(is_error);
    ASSERT_NOT_NULL(strstr(text, "undeclared: \"no declaration of make7 found, but the name is written 1 times"));
    free(text);
    ASSERT_EQ(session_end(&session, &clean), 0);
    ASSERT_TRUE(clean);
    exe_fixture_close(&fx);
    PASS();
}

/* `config set auto_watch true` is what turns the watcher on for later servers. */
TEST(exe_config_turns_auto_watch_on) {
    exe_fixture_t fx;
    ASSERT_TRUE(exe_fixture_open(&fx));
    const char *const set[] = {"config", "set", "auto_watch", "true", NULL};
    cli_run_t run;
    char *output = NULL;
    ASSERT_TRUE(cli_start(&run, fx.output, NULL, set));
    ASSERT_EQ(cli_finish(&run, &output), 0);
    free(output);

    mcp_session_t session;
    ASSERT_TRUE(session_start(&session, NULL));
    yyjson_doc_free(session_initialize(&session));
    char args[CBM_SZ_2K];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\",\"name\":\"watched\"}", fx.project);
    ASSERT_TRUE(session_expect(&session, "index_repository", args, "\"status\":\"indexed\""));
    ASSERT_TRUE(session_expect(&session, "index_status",
                               "{\"project\":\"watched\",\"format\":\"json\"}",
                               "\"watched\":true"));
    bool clean = false;
    ASSERT_EQ(session_end(&session, &clean), 0);
    ASSERT_TRUE(clean);
    exe_fixture_close(&fx);
    PASS();
}

/* The client of the test below: starts the server on its own pipes and waits to
 * be killed. */
TEST_ROLE(exe_orphan_client) {
    if (argc != 3) {
        return 2;
    }
    const char *server[] = {argv[2], NULL};
    HANDLE process = exe_spawn(server, NULL, GetStdHandle(STD_INPUT_HANDLE),
                               GetStdHandle(STD_OUTPUT_HANDLE), GetStdHandle(STD_ERROR_HANDLE));
    return exe_wait(process, INFINITE);
}

/* #406: a client that is killed cannot close anything, and here its stdin pipe
 * even stays open in another process. The server notices the death of its parent
 * and ends. */
TEST(exe_server_ends_when_client_is_killed) {
    exe_fixture_t fx;
    ASSERT_TRUE(exe_fixture_open(&fx));
    const char *const client[] = {cbm_test_program_path, "exe_orphan_client", exe_path(), NULL};
    mcp_session_t session;
    ASSERT_TRUE(session_start_program(&session, client, NULL));
    yyjson_doc *doc = session_initialize(&session); /* the server is up */
    ASSERT_NOT_NULL(doc);
    yyjson_doc_free(doc);

    ASSERT_TRUE(TerminateProcess(session.process, 1));
    /* Only the server still holds the write end of its stdout. */
    ULONGLONG deadline = GetTickCount64() + EXE_EXIT_TIMEOUT_MS;
    bool ended = false;
    while (!ended && GetTickCount64() < deadline) {
        ended = !session_pump(&session);
    }
    bool clean = false;
    (void)session_end(&session, &clean);
    ASSERT_TRUE(ended);
    exe_fixture_close(&fx);
    PASS();
}

SUITE(exe) {
    (void)cbm_unsetenv("CBM_OLD_C_GRAPH"); /* the program as people run it */
    RUN_TEST(exe_mcp_session_over_stdio);
    RUN_TEST(exe_indexes_project_with_cyrillic_names);
    RUN_TEST(exe_cli_accepts_cyrillic_arguments);
    RUN_TEST(exe_refuses_project_that_another_process_indexes);
    RUN_TEST(exe_two_processes_index_one_project);
    RUN_TEST(exe_indexing_leaves_project_unchanged);
    RUN_TEST(exe_async_index_job);
    RUN_TEST(exe_editor_indexes_in_the_background);
    RUN_TEST(exe_cancels_what_nobody_waits_for);
    RUN_TEST(exe_large_change_after_a_small_one);
    RUN_TEST(exe_config_turns_auto_watch_on);
    RUN_TEST(exe_server_ends_when_client_is_killed);
    (void)cbm_setenv("CBM_OLD_C_GRAPH", "1", 1); /* see test_main.c */
}
