/*
 * test_mcp.c — Tests for the MCP server module.
 *
 * Covers: JSON-RPC parsing, MCP protocol, tool dispatch, tool handlers.
 */
#include "../src/foundation/compat.h"
#include <sqlite3.h>
#include "../src/foundation/compat_fs.h" /* cbm_unlink / cbm_rmdir */
#include "../src/foundation/constants.h"
#include "../src/foundation/log.h"
#include "../src/foundation/platform.h" /* cbm_file_size */
#include "../src/foundation/mem.h"      /* cbm_mem_set_budget_for_tests — over-budget seam */
#include "../src/foundation/sha256.h"
#include "../src/foundation/str_util.h"
#include "../src/foundation/subprocess.h"
#include "../src/foundation/workspace.h"
#include "../src/mcp/compact_out.h"
#include "test_framework.h"
#include "test_helpers.h"
#include <cli/cli.h>
#include <git/git_context.h>
#include <mcp/index_supervisor.h>
#include <mcp/mcp.h>
#include <mcp/mcp_internal.h>
#include <pipeline/pipeline.h>
#include <store/store.h>
#include <watcher/watcher.h>
#include <yyjson/yyjson.h>
#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#define cbm_chdir _chdir
#define cbm_getcwd _getcwd

static size_t mcp_response_tool_count(const char *response) {
    yyjson_doc *doc = response ? yyjson_read(response, strlen(response), 0) : NULL;
    yyjson_val *root = doc ? yyjson_doc_get_root(doc) : NULL;
    yyjson_val *result = root ? yyjson_obj_get(root, "result") : NULL;
    yyjson_val *tools = result ? yyjson_obj_get(result, "tools") : NULL;
    size_t count = tools && yyjson_is_arr(tools) ? yyjson_arr_size(tools) : 0U;
    yyjson_doc_free(doc);
    return count;
}

static char mcp_log_buf[4096];
static bool mcp_saw_autoindex_log;

static void mcp_capture_log(const char *line) {
    snprintf(mcp_log_buf, sizeof(mcp_log_buf), "%s", line ? line : "");
    if (line && strstr(line, "msg=autoindex.")) {
        mcp_saw_autoindex_log = true;
    }
}

static bool response_contains_json_fragment(const char *response, const char *fragment) {
    if (!response || !fragment) {
        return false;
    }
    if (strstr(response, fragment)) {
        return true;
    }

    char escaped[512];
    size_t out = 0;
    for (size_t i = 0; fragment[i] && out + 2 < sizeof(escaped); i++) {
        if (fragment[i] == '"') {
            escaped[out++] = '\\';
        }
        escaped[out++] = fragment[i];
    }
    escaped[out] = '\0';
    return strstr(response, escaped) != NULL;
}

static void restore_cache_dir(const char *saved_copy) {
    if (saved_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_copy, 1);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
}

static void cleanup_project_db(const char *cache, const char *project) {
    if (!cache || !project) {
        return;
    }

    char path[CBM_SZ_4K];
    snprintf(path, sizeof(path), "%s/%s.db", cache, project);
    cbm_unlink(path);
    snprintf(path, sizeof(path), "%s/%s.db-wal", cache, project);
    cbm_unlink(path);
    snprintf(path, sizeof(path), "%s/%s.db-shm", cache, project);
    cbm_unlink(path);
}

static int mcp_count_directory_entries_with_prefix(const char *directory, const char *prefix);

typedef struct {
    char path[512];
    char *saved_cache;
} mcp_search_cache_t;

static bool mcp_search_cache_open(mcp_search_cache_t *cache, const char *prefix) {
    memset(cache, 0, sizeof(*cache));
    snprintf(cache->path, sizeof(cache->path), "%s/%s-XXXXXX", cbm_tmpdir(), prefix);
    if (!cbm_mkdtemp(cache->path)) {
        return false;
    }
    const char *saved_cache = getenv("CBM_CACHE_DIR");
    cache->saved_cache = saved_cache ? strdup(saved_cache) : NULL;
    if ((saved_cache && !cache->saved_cache) || cbm_setenv("CBM_CACHE_DIR", cache->path, 1) != 0) {
        free(cache->saved_cache);
        cache->saved_cache = NULL;
        (void)th_rmtree(cache->path);
        return false;
    }
    return true;
}

static bool mcp_search_cache_close(mcp_search_cache_t *cache) {
    restore_cache_dir(cache->saved_cache);
    free(cache->saved_cache);
    cache->saved_cache = NULL;
    return th_rmtree(cache->path) == 0;
}

typedef struct {
    const char *name;
    char *value;
    bool present;
} mcp_test_env_backup_t;

static void mcp_test_restore_env(mcp_test_env_backup_t *backups, size_t count) {
    for (size_t index = 0; index < count; index++) {
        if (backups[index].present) {
            (void)cbm_setenv(backups[index].name, backups[index].value, 1);
        } else {
            (void)cbm_unsetenv(backups[index].name);
        }
        free(backups[index].value);
    }
}

/* Full path of a program on PATH: cbm_subprocess_run searches none. */
static bool mcp_test_find_program(const char *name, char *out, size_t size) {
    DWORD length = SearchPathA(NULL, name, NULL, (DWORD)size, out, NULL);
    return length > 0 && length < size;
}

/* Set `name` to `value` (NULL unsets it) and return the previous value for
 * mcp_test_env_restore. Wide reads: a value may be any Unicode text. */
static char *mcp_test_env_swap(const char *name, const char *value) {
    char *saved = cbm_env_dup(name);
    char *copy = saved ? strdup(saved) : NULL;
    if (saved) {
        cbm_free(CBM_MEM_CLASS_OTHER, saved);
    }
    (void)(value ? cbm_setenv(name, value, 1) : cbm_unsetenv(name));
    return copy;
}

static void mcp_test_env_restore(const char *name, char *saved) {
    (void)(saved ? cbm_setenv(name, saved, 1) : cbm_unsetenv(name));
    free(saved);
}

static int mcp_test_git(const char *root, const char *const *arguments) {
    char empty_config[CBM_SZ_4K];
    int config_length =
        snprintf(empty_config, sizeof(empty_config), "%s/.cbm-empty-gitconfig", root);
    if (config_length <= 0 || (size_t)config_length >= sizeof(empty_config)) {
        return -1;
    }
    FILE *config = cbm_fopen(empty_config, "wb");
    if (!config) {
        return -1;
    }
    if (fclose(config) != 0) {
        return -1;
    }

    mcp_test_env_backup_t backups[] = {
        {.name = "GIT_CONFIG_GLOBAL"},     {.name = "GIT_CONFIG_SYSTEM"},
        {.name = "GIT_CONFIG_NOSYSTEM"},   {.name = "GIT_CONFIG_COUNT"},
        {.name = "GIT_CONFIG_PARAMETERS"},
    };
    bool snapshot_ok = true;
    for (size_t index = 0; index < sizeof(backups) / sizeof(backups[0]); index++) {
        const char *value = getenv(backups[index].name);
        backups[index].present = value != NULL;
        backups[index].value = value ? strdup(value) : NULL;
        snapshot_ok = snapshot_ok && (!value || backups[index].value);
    }
    if (!snapshot_ok) {
        for (size_t index = 0; index < sizeof(backups) / sizeof(backups[0]); index++) {
            free(backups[index].value);
        }
        return -1;
    }
    bool environment_ok = cbm_setenv("GIT_CONFIG_GLOBAL", empty_config, 1) == 0 &&
                          cbm_setenv("GIT_CONFIG_SYSTEM", empty_config, 1) == 0 &&
                          cbm_setenv("GIT_CONFIG_NOSYSTEM", "1", 1) == 0 &&
                          cbm_setenv("GIT_CONFIG_COUNT", "0", 1) == 0 &&
                          cbm_unsetenv("GIT_CONFIG_PARAMETERS") == 0;
    if (!environment_ok) {
        mcp_test_restore_env(backups, sizeof(backups) / sizeof(backups[0]));
        return -1;
    }

    char git[CBM_SZ_4K];
    if (!mcp_test_find_program("git.exe", git, sizeof(git))) {
        mcp_test_restore_env(backups, sizeof(backups) / sizeof(backups[0]));
        return -1;
    }
    const char *argv[24] = {git, "-C", root};
    size_t index = 3;
    while (arguments && *arguments && index + 1 < sizeof(argv) / sizeof(argv[0])) {
        argv[index++] = *arguments++;
    }
    if ((arguments && *arguments) || index >= sizeof(argv) / sizeof(argv[0])) {
        mcp_test_restore_env(backups, sizeof(backups) / sizeof(backups[0]));
        return -1;
    }
    argv[index] = NULL;

    cbm_proc_opts_t options = {
        .bin = git,
        .argv = argv,
        .quiet_timeout_ms = 10000,
        .strip_git_repo_env = true,
    };
    cbm_proc_result_t result = {0};
    int run_result =
        cbm_subprocess_run(&options, &result) == 0 && result.outcome == CBM_PROC_CLEAN ? 0 : -1;
    mcp_test_restore_env(backups, sizeof(backups) / sizeof(backups[0]));
    return run_result;
}

/* ── Holding a project's write lock from another thread ───────────
 *
 * The lock is a named mutex, owned by a thread and re-entrant for it, so only a
 * holder on another thread (or in another process) makes it busy. */
typedef struct {
    const char *project;
    HANDLE held;
    HANDLE release;
    HANDLE thread;
    bool locked;
} mcp_lock_holder_t;

static DWORD WINAPI mcp_lock_holder_main(LPVOID context) {
    mcp_lock_holder_t *holder = context;
    void *slot = NULL;
    holder->locked = cbm_mcp_watcher_lock_project(&slot, holder->project);
    SetEvent(holder->held);
    WaitForSingleObject(holder->release, INFINITE);
    if (holder->locked) {
        cbm_mcp_watcher_unlock_project(&slot, holder->project);
    }
    return 0;
}

/* Returns true once another thread owns the write lock of `project`. */
static bool mcp_lock_hold(mcp_lock_holder_t *holder, const char *project) {
    memset(holder, 0, sizeof(*holder));
    holder->project = project;
    holder->held = CreateEventW(NULL, TRUE, FALSE, NULL);
    holder->release = CreateEventW(NULL, TRUE, FALSE, NULL);
    holder->thread = CreateThread(NULL, 0, mcp_lock_holder_main, holder, 0, NULL);
    return holder->thread && WaitForSingleObject(holder->held, 10000) == WAIT_OBJECT_0 &&
           holder->locked;
}

static void mcp_lock_release(mcp_lock_holder_t *holder) {
    SetEvent(holder->release);
    if (holder->thread) {
        WaitForSingleObject(holder->thread, INFINITE);
        CloseHandle(holder->thread);
    }
    CloseHandle(holder->held);
    CloseHandle(holder->release);
}

/* A database with a numeric root path, which cbm_store_check_integrity() takes
 * for corruption. The writer stays open, so the fixture has a real, committed
 * WAL. The caller owns the returned store. */
static cbm_store_t *mcp_open_corrupt_project_store_with_wal(const char *cache,
                                                            const char *project) {
    char db_path[CBM_SZ_1K];
    snprintf(db_path, sizeof(db_path), "%s/%s.db", cache, project);
    cbm_store_t *store = cbm_store_open_path(db_path);
    if (!store) {
        return NULL;
    }

    bool ready =
        cbm_store_exec(store, "PRAGMA wal_autocheckpoint=0;") == CBM_STORE_OK &&
        cbm_store_upsert_project(store, project, "826") == CBM_STORE_OK &&
        cbm_store_exec(store, "CREATE TABLE IF NOT EXISTS guard_wal_sentinel(value TEXT);"
                              "INSERT INTO guard_wal_sentinel(value) VALUES('committed');") ==
            CBM_STORE_OK;
    if (!ready) {
        cbm_store_close(store);
        return NULL;
    }
    return store;
}

static bool mcp_make_valid_project_store_at(const char *path, const char *project,
                                            const char *root_path) {
    cbm_store_t *store = cbm_store_open_path(path);
    if (!store) {
        return false;
    }
    bool ready = cbm_store_upsert_project(store, project, root_path) == CBM_STORE_OK &&
                 cbm_store_prepare_for_publish(store) == CBM_STORE_OK;
    cbm_store_close(store);
    return ready;
}

static unsigned char *mcp_read_file_bytes(const char *path, long *out_len) {
    if (!out_len) {
        return NULL;
    }
    *out_len = 0;
    FILE *fp = cbm_fopen(path, "rb");
    if (!fp) {
        return NULL;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return NULL;
    }
    long size = ftell(fp);
    if (size < 0 || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return NULL;
    }
    unsigned char *bytes = malloc(size > 0 ? (size_t)size : 1);
    if (!bytes) {
        fclose(fp);
        return NULL;
    }
    size_t read_count = fread(bytes, 1, (size_t)size, fp);
    fclose(fp);
    if (read_count != (size_t)size) {
        free(bytes);
        return NULL;
    }
    *out_len = size;
    return bytes;
}

static bool mcp_file_matches_snapshot(const char *path, const unsigned char *expected,
                                      long expected_len) {
    long actual_len = 0;
    unsigned char *actual = mcp_read_file_bytes(path, &actual_len);
    bool matches = actual && expected && actual_len == expected_len &&
                   memcmp(actual, expected, (size_t)actual_len) == 0;
    free(actual);
    return matches;
}

static int mcp_count_directory_entries_with_prefix(const char *directory, const char *prefix) {
    cbm_dir_t *dir = cbm_opendir(directory);
    if (!dir) {
        return 0;
    }
    size_t prefix_length = strlen(prefix);
    int count = 0;
    cbm_dirent_t *entry;
    while ((entry = cbm_readdir(dir)) != NULL) {
        if (strncmp(entry->name, prefix, prefix_length) == 0) {
            count++;
        }
    }
    cbm_closedir(dir);
    return count;
}

static void mcp_cleanup_corrupt_backups(const char *cache, const char *project) {
    char prefix[CBM_DIRENT_NAME_MAX];
    snprintf(prefix, sizeof(prefix), "%s.db.corrupt", project);
    size_t prefix_len = strlen(prefix);
    cbm_dir_t *dir = cbm_opendir(cache);
    if (!dir) {
        return;
    }
    cbm_dirent_t *entry;
    while ((entry = cbm_readdir(dir)) != NULL) {
        if (strncmp(entry->name, prefix, prefix_len) == 0) {
            char path[CBM_SZ_1K];
            snprintf(path, sizeof(path), "%s/%s", cache, entry->name);
            cbm_unlink(path);
        }
    }
    cbm_closedir(dir);
}

TEST(tree_cell_reversibly_encodes_invalid_utf8) {
    /* One raw control or invalid-UTF8 byte in a cell poisons LINE-ORIENTED
     * consumers of the ENTIRE output (grep treats all of it as binary), so
     * cell emission guarantees valid UTF-8 without losing identity: an
     * invalid string is encoded in full as @bytes:<lowercase hex>. A valid
     * string beginning with that reserved prefix is escaped as @utf8:<text>,
     * so a consumer can always distinguish data from an encoded byte string. */
    cbm_sb_t sb;
    cbm_sb_init(&sb);
    cbm_tree_cell_str(&sb,
                      "evil\x01name\xff"
                      "end",
                      true);
    char *out = cbm_sb_finish(&sb);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ(out, "@bytes:6576696c016e616d65ff656e64");
    free(out);

    cbm_sb_init(&sb);
    cbm_tree_cell_str(&sb, "@bytes:ff", true);
    out = cbm_sb_finish(&sb);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ(out, "@utf8:@bytes:ff");
    free(out);

    cbm_sb_init(&sb);
    cbm_tree_cell_str(&sb, "b\xC3\xA4r_ok", true);
    out = cbm_sb_finish(&sb);
    ASSERT_NOT_NULL(out);
    ASSERT_STR_EQ(out, "b\xC3\xA4r_ok"); /* valid UTF-8 stays raw + unquoted */
    free(out);
    PASS();
}

TEST(output_text_accepts_embedded_nul_as_valid_utf8) {
    const char raw[] = {'a', '\0', 'b'};
    char *encoded = NULL;
    size_t encoded_len = 0;
    ASSERT_TRUE(cbm_output_encode_text(raw, sizeof(raw), &encoded, &encoded_len));
    ASSERT_NULL(encoded); /* U+0000 is valid UTF-8; the length-aware renderer escapes it. */
    ASSERT_EQ(encoded_len, sizeof(raw));
    free(encoded);
    PASS();
}

TEST(json_to_tree_uses_header_once_rows_without_losing_metadata) {
    const char *json =
        "{\"projects\":[{\"name\":\"alpha\",\"nodes\":10},{\"name\":\"beta\",\"nodes\":20}],"
        "\"total\":2,\"has_more\":false,\"nested\":{\"warning\":\"keep me\"}}";
    char *tree = cbm_json_to_tree(json);
    ASSERT_NOT_NULL(tree);
    ASSERT_STR_EQ(tree, "projects: 2  (cols: name nodes)\n"
                        "  alpha 10\n"
                        "  beta 20\n"
                        "total: 2\n"
                        "has_more: false\n"
                        "nested:\n"
                        "  warning: \"keep me\"\n");
    free(tree);
    PASS();
}

TEST(json_to_tree_keeps_multiline_source_readable) {
    const char *json = "{\"source\":\"int main(void) {\\n\\treturn 0;\\n}\","
                       "\"content\":\"# Decision\\n\\nKeep graph answers compact.\\n\"}";
    char *tree = cbm_json_to_tree(json);
    ASSERT_NOT_NULL(tree);
    ASSERT_STR_EQ(tree, "source: |-\n"
                        "  int main(void) {\n"
                        "  \treturn 0;\n"
                        "  }\n"
                        "content: |\n"
                        "  # Decision\n"
                        "  \n"
                        "  Keep graph answers compact.\n");
    ASSERT_NULL(strstr(tree, "\\n"));
    free(tree);
    PASS();
}

TEST(json_to_tree_quotes_dynamic_keys_without_line_injection) {
    const char *json = "{\"bad\\nkey\":{\"colon:key\":1,\"\":2},"
                       "\"rows\":[{\"col\\tname\":\"x\",\"close)\":\"y\"}]}";
    char *tree = cbm_json_to_tree(json);
    ASSERT_NOT_NULL(tree);
    ASSERT_STR_EQ(tree, "\"bad\\nkey\":\n"
                        "  \"colon:key\": 1\n"
                        "  \"\": 2\n"
                        "rows: 1  (cols: \"col\\u0009name\" \"close)\")\n"
                        "  x y\n");
    free(tree);
    PASS();
}

TEST(json_to_tree_preserves_embedded_nul_keys_values_and_table_cells) {
    const char *json = "{\"a\\u0000b\":\"x\\u0000y\",\"multiline\":\"x\\u0000\\ny\","
                       "\"reserved\":\"@bytes:x\\u0000y\","
                       "\"rows\":[{\"k\\u0000x\":\"v\\u0000one\",\"k\\u0000y\":\"left\"},"
                       "{\"k\\u0000x\":\"two\",\"k\\u0000y\":\"q\\u0000right\"}]}";
    char *tree = cbm_json_to_tree(json);
    ASSERT_NOT_NULL(tree);
    ASSERT_STR_EQ(tree, "\"a\\u0000b\": \"x\\u0000y\"\n"
                        "multiline: \"x\\u0000\\ny\"\n"
                        "reserved: \"@utf8:@bytes:x\\u0000y\"\n"
                        "rows: 2  (cols: \"k\\u0000x\" \"k\\u0000y\")\n"
                        "  \"v\\u0000one\" left\n"
                        "  two \"q\\u0000right\"\n");
    free(tree);
    PASS();
}

/* Decode the intentionally tiny one-column subset used by the prefix-directory
 * round-trip test. Its values need no tree quoting, so any mismatch is an
 * encoder/reference bug rather than a second parser implementation. */
static bool profiled_single_column_round_trips(const char *output, const char *key,
                                               const char *const *expected, int expected_count) {
    char refs_header[128];
    char rows_header[128];
    snprintf(refs_header, sizeof(refs_header), "%s_refs:", key);
    snprintf(rows_header, sizeof(rows_header), "\n%s:", key);
    const char *refs = strstr(output, refs_header);
    const char *rows = refs ? strstr(refs, rows_header) : NULL;
    if (!refs || !rows) {
        return false;
    }
    const char *line = strchr(refs, '\n');
    if (!line) {
        return false;
    }
    line++;
    char *prefixes[16] = {0};
    while (line < rows && line[0] == ' ' && line[1] == ' ') {
        char *end = NULL;
        long id = strtol(line + 2, &end, 10);
        if (id < 0 || id >= 16 || !end || *end != ' ') {
            goto fail;
        }
        const char *prefix = end + 1;
        const char *newline = strchr(prefix, '\n');
        if (!newline || newline > rows) {
            goto fail;
        }
        prefixes[id] = cbm_strndup(prefix, (size_t)(newline - prefix));
        if (!prefixes[id]) {
            goto fail;
        }
        line = newline + 1;
    }
    line = strchr(rows + 1, '\n');
    if (!line) {
        goto fail;
    }
    line++;
    for (int row = 0; row < expected_count; row++) {
        if (line[0] != ' ' || line[1] != ' ') {
            goto fail;
        }
        const char *value = line + 2;
        const char *newline = strchr(value, '\n');
        if (!newline) {
            goto fail;
        }
        char *decoded = NULL;
        if (value[0] == '@' && isdigit((unsigned char)value[1])) {
            char *ref_end = NULL;
            long id = strtol(value + 1, &ref_end, 10);
            if (id < 0 || id >= 16 || !ref_end || *ref_end != '+' || !prefixes[id]) {
                goto fail;
            }
            size_t prefix_len = strlen(prefixes[id]);
            size_t suffix_len = (size_t)(newline - (ref_end + 1));
            decoded = malloc(prefix_len + suffix_len + 1U);
            if (!decoded) {
                goto fail;
            }
            memcpy(decoded, prefixes[id], prefix_len);
            memcpy(decoded + prefix_len, ref_end + 1, suffix_len);
            decoded[prefix_len + suffix_len] = '\0';
        } else {
            decoded = cbm_strndup(value, (size_t)(newline - value));
        }
        bool equal = decoded && strcmp(decoded, expected[row]) == 0;
        free(decoded);
        if (!equal) {
            goto fail;
        }
        line = newline + 1;
    }
    for (int i = 0; i < 16; i++) {
        free(prefixes[i]);
    }
    return true;

fail:
    for (int i = 0; i < 16; i++) {
        free(prefixes[i]);
    }
    return false;
}

TEST(tree_table_uses_prefix_dictionary_only_when_it_materially_wins) {
    enum { ROWS = 20, COLS = 3 };
    const char *cols[COLS] = {"qn", "file", "literal"};
    const char *cells[ROWS * COLS];
    char qns[ROWS][128];
    char literals[ROWS][64];
    for (int i = 0; i < ROWS; i++) {
        snprintf(qns[i], sizeof(qns[i]), "cbm-lean-output.tests.test_c_lsp.function_%02d", i);
        snprintf(literals[i], sizeof(literals[i]), "@0+literal_%02d", i);
        cells[i * COLS] = qns[i];
        cells[i * COLS + 1] = "tests/test_c_lsp.c";
        cells[i * COLS + 2] = literals[i];
    }
    cbm_sb_t sb;
    cbm_sb_init(&sb);
    const bool prefix_cols[COLS] = {true, true, false};
    cbm_tree_table_rows_profiled(&sb, "rows", ROWS, cols, COLS, cells, NULL, prefix_cols);
    char *out = cbm_sb_finish(&sb);
    ASSERT_NOT_NULL(out);
    ASSERT_NOT_NULL(strstr(out, "rows_refs:"));
    ASSERT_NOT_NULL(strstr(out, "rows_ref_rule: @N+suffix=prefix+suffix"));
    ASSERT_NOT_NULL(strstr(out, "cbm-lean-output.tests.test_c_lsp."));
    ASSERT_NOT_NULL(strstr(out, "@0+function_00"));
    ASSERT_NOT_NULL(strstr(out, "tests/test_c_lsp.c"));
    ASSERT_NOT_NULL(strstr(out, "@1+"));               /* exact repeated value: empty suffix */
    ASSERT_NOT_NULL(strstr(out, "\"@0+literal_00\"")); /* data, not a ref */
    ASSERT_LT((int)strlen(out), 1200);
    size_t compact_len = strlen(out);
    free(out);

    cbm_sb_init(&sb);
    cbm_tree_table_rows_typed(&sb, "rows", ROWS, cols, COLS, cells, NULL);
    char *direct = cbm_sb_finish(&sb);
    ASSERT_NOT_NULL(direct);
    ASSERT_TRUE(compact_len + 64U <= strlen(direct));
    ASSERT_TRUE(compact_len * 100U <= strlen(direct) * 85U);
    free(direct);

    const char *typed_cols[COLS] = {"path", "type", "children"};
    const bool string_cols[COLS] = {true, true, false};
    const bool typed_prefix_cols[COLS] = {true, false, false};
    const char *typed_cells[ROWS * COLS];
    char paths[ROWS][128];
    char children[ROWS][8];
    for (int i = 0; i < ROWS; i++) {
        snprintf(paths[i], sizeof(paths[i]), "services/orders/internal/handlers/file_%02d.go", i);
        snprintf(children[i], sizeof(children[i]), "%d", i + 1);
        typed_cells[i * COLS] = paths[i];
        typed_cells[i * COLS + 1] = "file";
        typed_cells[i * COLS + 2] = children[i];
    }
    cbm_sb_init(&sb);
    cbm_tree_table_rows_profiled(&sb, "file_tree", ROWS, typed_cols, COLS, typed_cells, string_cols,
                                 typed_prefix_cols);
    out = cbm_sb_finish(&sb);
    ASSERT_NOT_NULL(out);
    ASSERT_NOT_NULL(strstr(out, "file_tree_refs:"));
    ASSERT_NOT_NULL(strstr(out, "services/orders/internal/handlers/"));
    ASSERT_NOT_NULL(strstr(out, "@0+file_00.go file 1"));
    ASSERT_NULL(strstr(out, "file \"1\""));
    free(out);

    const char *small_cols[] = {"qn", "file"};
    const char *small_cells[] = {"alpha.long.qualified.Name", "src/a.c", "beta.long.qualified.Name",
                                 "src/b.c"};
    cbm_sb_init(&sb);
    cbm_tree_table_rows(&sb, "rows", 2, small_cols, 2, small_cells);
    out = cbm_sb_finish(&sb);
    ASSERT_NOT_NULL(out);
    ASSERT_NULL(strstr(out, "rows_refs:"));
    ASSERT_NOT_NULL(strstr(out, "alpha.long.qualified.Name src/a.c"));
    free(out);

    /* Arbitrary string columns stay literal unless the caller explicitly marks
     * them as semantic paths/QNs. */
    cbm_sb_init(&sb);
    cbm_tree_table_rows(&sb, "rows", ROWS, cols, COLS, cells);
    out = cbm_sb_finish(&sb);
    ASSERT_NOT_NULL(out);
    ASSERT_NULL(strstr(out, "rows_refs:"));
    ASSERT_NOT_NULL(strstr(out, "cbm-lean-output.tests.test_c_lsp.function_00"));
    free(out);

    /* Decode every emitted reference across Unix, Windows, C++ and UTF-8
     * semantic boundaries, including an exact repeat with an empty suffix. */
    enum { ROUNDTRIP_ROWS = 36 };
    char roundtrip_values[ROUNDTRIP_ROWS][128];
    const char *roundtrip_cells[ROUNDTRIP_ROWS];
    for (int i = 0; i < ROUNDTRIP_ROWS; i++) {
        if (i < 8) {
            snprintf(roundtrip_values[i], sizeof(roundtrip_values[i]),
                     "services/orders/internal/handlers/file_%02d.go", i);
        } else if (i < 16) {
            snprintf(roundtrip_values[i], sizeof(roundtrip_values[i]),
                     "acme::orders::handlers::function_%02d", i);
        } else if (i < 24) {
            snprintf(roundtrip_values[i], sizeof(roundtrip_values[i]),
                     "C:\\workspace\\orders\\handlers\\file_%02d.cpp", i);
        } else if (i < 32) {
            snprintf(roundtrip_values[i], sizeof(roundtrip_values[i]),
                     "paket.über.modul.handler_%02d", i);
        } else {
            snprintf(roundtrip_values[i], sizeof(roundtrip_values[i]),
                     "services/orders/shared/exact/value.go");
        }
        roundtrip_cells[i] = roundtrip_values[i];
    }
    const char *roundtrip_cols[] = {"path"};
    const bool roundtrip_string_cols[] = {true};
    const bool roundtrip_prefix_cols[] = {true};
    cbm_sb_init(&sb);
    cbm_tree_table_rows_profiled(&sb, "roundtrip", ROUNDTRIP_ROWS, roundtrip_cols, 1,
                                 roundtrip_cells, roundtrip_string_cols, roundtrip_prefix_cols);
    out = cbm_sb_finish(&sb);
    ASSERT_NOT_NULL(out);
    ASSERT_NOT_NULL(strstr(out, "roundtrip_refs:"));
    ASSERT_TRUE(
        profiled_single_column_round_trips(out, "roundtrip", roundtrip_cells, ROUNDTRIP_ROWS));
    free(out);

    /* A declaration that itself resembles a ref is quoted and remains a
     * literal: directory expansion applies only to the sibling data table. */
    char refish_values[ROWS][96];
    const char *refish_cells[ROWS];
    for (int i = 0; i < ROWS; i++) {
        snprintf(refish_values[i], sizeof(refish_values[i]), "@0+namespace.component.member_%02d",
                 i);
        refish_cells[i] = refish_values[i];
    }
    cbm_sb_init(&sb);
    cbm_tree_table_rows_profiled(&sb, "refish", ROWS, roundtrip_cols, 1, refish_cells,
                                 roundtrip_string_cols, roundtrip_prefix_cols);
    out = cbm_sb_finish(&sb);
    ASSERT_NOT_NULL(out);
    ASSERT_NOT_NULL(strstr(out, "\"@0+namespace.component.\""));
    ASSERT_NOT_NULL(strstr(out, "  @0+member_00\n"));
    free(out);

    for (int i = 0; i < ROWS; i++) {
        snprintf(refish_values[i], sizeof(refish_values[i]), "123456789012.member_%02d", i);
    }
    cbm_sb_init(&sb);
    cbm_tree_table_rows_profiled(&sb, "numeric_prefix", ROWS, roundtrip_cols, 1, refish_cells,
                                 roundtrip_string_cols, roundtrip_prefix_cols);
    out = cbm_sb_finish(&sb);
    ASSERT_NOT_NULL(out);
    /* The lexical proxy may conservatively decline a numeric-prefix directory
     * even though cl100k/o200k save four tokens here. Either representation is
     * complete; if compacted, the numeric declaration must stay quoted. */
    if (strstr(out, "numeric_prefix_refs:")) {
        ASSERT_NOT_NULL(strstr(out, "\"123456789012.\""));
        ASSERT_NOT_NULL(strstr(out, "  @0+member_00\n"));
    } else {
        ASSERT_NOT_NULL(strstr(out, "123456789012.member_00"));
    }
    free(out);

    /* A long prefix is not necessarily token-expensive. Both cl100k and
     * o200k encode `establishment.handler_0000` one token more cheaply than
     * `@0+handler_0000`; a byte-only winner therefore regresses the actual
     * context budget at scale. The model-neutral token-shape gate must keep
     * this table direct even though a directory saves more than 15% of bytes. */
    enum { TOKEN_CHEAP_ROWS = 200 };
    char token_cheap_values[TOKEN_CHEAP_ROWS][64];
    const char *token_cheap_cells[TOKEN_CHEAP_ROWS];
    for (int i = 0; i < TOKEN_CHEAP_ROWS; i++) {
        snprintf(token_cheap_values[i], sizeof(token_cheap_values[i]), "establishment.handler_%04d",
                 i);
        token_cheap_cells[i] = token_cheap_values[i];
    }
    cbm_sb_init(&sb);
    cbm_tree_table_rows_profiled(&sb, "token_cheap", TOKEN_CHEAP_ROWS, roundtrip_cols, 1,
                                 token_cheap_cells, roundtrip_string_cols, roundtrip_prefix_cols);
    out = cbm_sb_finish(&sb);
    ASSERT_NOT_NULL(out);
    ASSERT_NULL(strstr(out, "token_cheap_refs:"));
    ASSERT_NOT_NULL(strstr(out, "establishment.handler_0000"));
    free(out);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  JSON-RPC PARSING
 * ══════════════════════════════════════════════════════════════════ */

TEST(jsonrpc_parse_request) {
    const char *line = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
                       "\"params\":{\"capabilities\":{}}}";
    cbm_jsonrpc_request_t req = {0};
    int rc = cbm_jsonrpc_parse(line, &req);
    ASSERT_EQ(rc, 0);
    ASSERT_STR_EQ(req.jsonrpc, "2.0");
    ASSERT_STR_EQ(req.method, "initialize");
    ASSERT_EQ(req.id, 1);
    ASSERT_TRUE(req.has_id);
    ASSERT_NOT_NULL(req.params_raw);
    cbm_jsonrpc_request_free(&req);
    PASS();
}

TEST(jsonrpc_parse_notification) {
    const char *line = "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}";
    cbm_jsonrpc_request_t req = {0};
    int rc = cbm_jsonrpc_parse(line, &req);
    ASSERT_EQ(rc, 0);
    ASSERT_STR_EQ(req.method, "notifications/initialized");
    ASSERT_FALSE(req.has_id);
    cbm_jsonrpc_request_free(&req);
    PASS();
}

TEST(jsonrpc_parse_invalid) {
    cbm_jsonrpc_request_t req = {0};
    int rc = cbm_jsonrpc_parse("not json", &req);
    ASSERT_EQ(rc, -1);
    cbm_jsonrpc_request_free(&req);
    PASS();
}

TEST(jsonrpc_parse_tools_call) {
    const char *line = "{\"jsonrpc\":\"2.0\",\"id\":42,\"method\":\"tools/call\","
                       "\"params\":{\"name\":\"search_graph\","
                       "\"arguments\":{\"label\":\"Function\",\"limit\":5}}}";
    cbm_jsonrpc_request_t req = {0};
    int rc = cbm_jsonrpc_parse(line, &req);
    ASSERT_EQ(rc, 0);
    ASSERT_STR_EQ(req.method, "tools/call");
    ASSERT_EQ(req.id, 42);
    ASSERT_NOT_NULL(req.params_raw);
    cbm_jsonrpc_request_free(&req);
    PASS();
}

/* issue #253: JSON-RPC 2.0 §4 permits string ids (Claude Desktop sends them
 * for "initialize"). Previously strtol-coerced to 0; must be preserved. */
TEST(jsonrpc_parse_string_id_issue253) {
    const char *line = "{\"jsonrpc\":\"2.0\",\"id\":\"init-abc\",\"method\":\"initialize\"}";
    cbm_jsonrpc_request_t req = {0};
    int rc = cbm_jsonrpc_parse(line, &req);
    ASSERT_EQ(rc, 0);
    ASSERT_TRUE(req.has_id);
    ASSERT_NOT_NULL(req.id_str);
    ASSERT_STR_EQ(req.id_str, "init-abc");
    cbm_jsonrpc_request_free(&req);

    /* A purely non-numeric string would have become 0 under strtol. */
    const char *line2 = "{\"jsonrpc\":\"2.0\",\"id\":\"xyz\",\"method\":\"ping\"}";
    cbm_jsonrpc_request_t req2 = {0};
    ASSERT_EQ(cbm_jsonrpc_parse(line2, &req2), 0);
    ASSERT_NOT_NULL(req2.id_str);
    ASSERT_STR_EQ(req2.id_str, "xyz");
    cbm_jsonrpc_request_free(&req2);
    PASS();
}

/* issue #253: the response must echo the string id verbatim, not as a number. */
TEST(jsonrpc_format_response_string_id_issue253) {
    cbm_jsonrpc_response_t resp = {
        .id_str = "init-abc",
        .result_json = "{\"ok\":true}",
    };
    char *json = cbm_jsonrpc_format_response(&resp);
    ASSERT_NOT_NULL(json);
    ASSERT_NOT_NULL(strstr(json, "\"id\":\"init-abc\""));
    /* Must NOT have coerced to a numeric id. */
    ASSERT_NULL(strstr(json, "\"id\":0"));
    free(json);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  JSON-RPC FORMATTING
 * ══════════════════════════════════════════════════════════════════ */

TEST(jsonrpc_format_response) {
    cbm_jsonrpc_response_t resp = {
        .id = 1,
        .result_json = "{\"name\":\"codebase-memory-mcp\"}",
    };
    char *json = cbm_jsonrpc_format_response(&resp);
    ASSERT_NOT_NULL(json);
    /* Should contain jsonrpc, id, and result */
    ASSERT_NOT_NULL(strstr(json, "\"jsonrpc\":\"2.0\""));
    ASSERT_NOT_NULL(strstr(json, "\"id\":1"));
    ASSERT_NOT_NULL(strstr(json, "\"result\""));
    free(json);
    PASS();
}

TEST(jsonrpc_format_error) {
    char *json = cbm_jsonrpc_format_error(5, -32600, "Invalid Request");
    ASSERT_NOT_NULL(json);
    ASSERT_NOT_NULL(strstr(json, "\"id\":5"));
    ASSERT_NOT_NULL(strstr(json, "\"error\""));
    ASSERT_NOT_NULL(strstr(json, "-32600"));
    ASSERT_NOT_NULL(strstr(json, "Invalid Request"));
    free(json);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  MCP PROTOCOL HELPERS
 * ══════════════════════════════════════════════════════════════════ */

TEST(mcp_initialize_response) {
    cbm_cli_set_version("9.8.7-test");

    /* Default (no params): returns latest supported version */
    char *json = cbm_mcp_initialize_response(NULL);
    ASSERT_NOT_NULL(json);
    ASSERT_NOT_NULL(strstr(json, "codebase-memory-mcp"));
    ASSERT_NOT_NULL(strstr(json, "\"version\":\"9.8.7-test\""));
    ASSERT_NOT_NULL(strstr(json, "capabilities"));
    ASSERT_NOT_NULL(strstr(json, "tools"));
    ASSERT_NOT_NULL(strstr(json, "\"listChanged\":false"));
    ASSERT_NULL(strstr(json, "\"prompts\""));
    ASSERT_NULL(strstr(json, "\"resources\""));
    ASSERT_NOT_NULL(strstr(json, "\"instructions\":"));
    ASSERT_NOT_NULL(strstr(json, "search_graph"));
    ASSERT_NOT_NULL(strstr(json, "as new as the files on disk"));
    ASSERT_NOT_NULL(strstr(json, "2025-11-25"));
    free(json);

    /* Client requests a supported version: server echoes it */
    json = cbm_mcp_initialize_response("{\"protocolVersion\":\"2024-11-05\"}");
    ASSERT_NOT_NULL(json);
    ASSERT_NOT_NULL(strstr(json, "2024-11-05"));
    free(json);

    json = cbm_mcp_initialize_response("{\"protocolVersion\":\"2025-06-18\"}");
    ASSERT_NOT_NULL(json);
    ASSERT_NOT_NULL(strstr(json, "2025-06-18"));
    free(json);

    /* Client requests unknown version: server returns its latest */
    json = cbm_mcp_initialize_response("{\"protocolVersion\":\"9999-01-01\"}");
    ASSERT_NOT_NULL(json);
    ASSERT_NOT_NULL(strstr(json, "2025-11-25"));
    free(json);
    cbm_cli_set_version("dev");
    PASS();
}

TEST(mcp_tools_list) {
    static const char *const expected[] = {
        "index_repository",     "find_symbol",      "find_references", "search_graph",
        "trace_path",           "get_code_snippet", "get_file_outline", "list_projects",
        "delete_project",       "index_status",     "check_index_coverage",
    };
    const size_t expected_count = sizeof(expected) / sizeof(expected[0]);
    char *json = cbm_mcp_tools_list();
    ASSERT_NOT_NULL(json);
    yyjson_doc *doc = yyjson_read(json, strlen(json), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *tools = yyjson_obj_get(yyjson_doc_get_root(doc), "tools");
    /* Exactly these, no more: a tool that comes back must be added here on purpose. */
    ASSERT_EQ(yyjson_arr_size(tools), expected_count);
    ASSERT_EQ(cbm_mcp_tool_count(), (int)expected_count);
    for (size_t i = 0; i < expected_count; i++) {
        bool found = false;
        size_t idx;
        size_t max;
        yyjson_val *tool;
        yyjson_arr_foreach(tools, idx, max, tool) {
            found = found || yyjson_equals_str(yyjson_obj_get(tool, "name"), expected[i]);
        }
        ASSERT_TRUE(found);
    }
    yyjson_doc_free(doc);
    free(json);
    PASS();
}

/* #1361: --help omitted check_index_coverage because its tool list was a
 * hand-maintained copy. The list is now rendered from the registry; this pins
 * the render so a formatter bug cannot reintroduce a silent omission. */
TEST(mcp_tools_help_list_matches_registry) {
    char *help = cbm_mcp_tools_help_list();
    ASSERT_NOT_NULL(help);
    int count = cbm_mcp_tool_count();
    ASSERT_GT(count, 0);
    for (int i = 0; i < count; i++) {
        const char *name = cbm_mcp_tool_name(i);
        ASSERT_NOT_NULL(name);
        ASSERT_NOT_NULL(strstr(help, name));
    }
    /* Exactly one comma between consecutive tools: the rendered cardinality
     * equals the registry's, so truncation or duplication fails here. */
    int commas = 0;
    for (const char *p = help; *p; p++) {
        if (*p == ',') {
            commas++;
        }
    }
    ASSERT_EQ(commas, count - 1);
    /* Wrapped for an 80-column terminal. */
    const char *line = help;
    while (line && *line) {
        const char *nl = strchr(line, '\n');
        size_t line_len = nl ? (size_t)(nl - line) : strlen(line);
        ASSERT_LT((int)line_len, 80);
        line = nl ? nl + 1 : NULL;
    }
    free(help);
    PASS();
}

TEST(mcp_tools_list_latest_metadata) {
    char *json = cbm_mcp_tools_list();
    ASSERT_NOT_NULL(json);
    /* MCP tool titles are optional; name is the specified display fallback.
     * Avoid paying for space-cased duplicates on every discovery response. */
    ASSERT_NULL(strstr(json, "\"title\":"));
    /* No tool may declare an outputSchema. The blanket permissive schema
     * ({"type":"object","additionalProperties":true}) carried zero information
     * for clients, but its presence made spec-compliant clients read
     * structuredContent as the authoritative result — which turned every
     * text-shaped (tree/TOON) reply into a rendered "{}" (#1522). Tool output
     * here is format-parameter-polymorphic, so no static schema is truthful. */
    ASSERT_NULL(strstr(json, "\"outputSchema\""));
    /* search_graph's compact degree columns intentionally count the graph
     * relationships used for call/reference/type centrality, not every edge
     * family (for example DEFINES or CONTAINS_FILE). Keep the public contract
     * aligned with the store query. */
    ASSERT_NOT_NULL(strstr(json, "To find a name use find_symbol"));
    ASSERT_NOT_NULL(strstr(json, "in/out counts (CALLS/"));
    ASSERT_NOT_NULL(strstr(json, "USAGE"));
    ASSERT_NOT_NULL(strstr(json, "CALL_REFERENCE"));
    ASSERT_NOT_NULL(strstr(json, "INHERITS"));
    ASSERT_NOT_NULL(strstr(json, "IMPLEMENTS"));
    ASSERT_NULL(strstr(json, "TOTAL degree across ALL edge types"));
    free(json);
    PASS();
}

TEST(mcp_discovery_defaults_match_runtime_contract) {
    const char *search_schema = cbm_mcp_tool_input_schema("search_graph");
    ASSERT_NOT_NULL(search_schema);
    yyjson_doc *doc = yyjson_read(search_schema, strlen(search_schema), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *props = yyjson_obj_get(yyjson_doc_get_root(doc), "properties");
    ASSERT_NOT_NULL(props);
    yyjson_val *format = yyjson_obj_get(props, "format");
    yyjson_val *detail = yyjson_obj_get(props, "detail");
    ASSERT_NOT_NULL(format);
    ASSERT_NOT_NULL(detail);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(format, "default")), "tree");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(detail, "default")), "default");
    yyjson_doc_free(doc);

    /* search_graph's omitted values and the newly-declared defaults must be
     * behaviorally identical. */
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);
    const char *project = "discovery-default-contract";
    ASSERT_EQ(cbm_store_upsert_project(store, project, cbm_tmpdir()), CBM_STORE_OK);
    cbm_mcp_server_set_project(srv, project);
    cbm_node_t node = {.project = project,
                       .label = "Function",
                       .name = "default_contract",
                       .qualified_name = "fixture.default_contract",
                       .file_path = "src/default.c",
                       .start_line = 1,
                       .end_line = 2};
    ASSERT_GT(cbm_store_upsert_node(store, &node), 0);
    char *implicit = cbm_mcp_handle_tool(
        srv, "search_graph",
        "{\"project\":\"discovery-default-contract\",\"name_pattern\":\"default_contract\"}");
    char *explicit_defaults = cbm_mcp_handle_tool(
        srv, "search_graph",
        "{\"project\":\"discovery-default-contract\",\"name_pattern\":\"default_contract\","
        "\"format\":\"tree\",\"detail\":\"default\"}");
    ASSERT_NOT_NULL(implicit);
    ASSERT_NOT_NULL(explicit_defaults);
    ASSERT_STR_EQ(implicit, explicit_defaults);
    free(implicit);
    free(explicit_defaults);
    cbm_mcp_server_free(srv);
    PASS();
}

TEST(mcp_metadata_byte_budget) {
    /* Tool metadata is paid on discovery before any graph answer is returned.
     * Byte ceilings are deterministic across tokenizers and force deliberate
     * review when a schema or new tool grows the model-visible baseline. */
    char *init = cbm_mcp_initialize_response(NULL);
    ASSERT_NOT_NULL(init);
    /* 1.5 KiB (raised from 512 B): under tool search the server instructions
     * and the tool names are all a client loads before the model decides how
     * to answer, so they now say which structural questions the graph answers
     * (Claude Code cuts instructions at 4,096 characters). */
    ASSERT_LT((int)strlen(init), 1536);
    free(init);

    char *json = cbm_mcp_tools_list();
    ASSERT_NOT_NULL(json);
    /* The reviewed budget of the eleven tools; 12 KiB before find_references came. */
    ASSERT_LT((int)strlen(json), 13 * 1024);

    yyjson_doc *doc = yyjson_read(json, strlen(json), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *tools = yyjson_obj_get(yyjson_doc_get_root(doc), "tools");
    ASSERT_NOT_NULL(tools);
    ASSERT_EQ((int)yyjson_arr_size(tools), cbm_mcp_tool_count());
    size_t idx;
    size_t max;
    yyjson_val *tool;
    yyjson_arr_foreach(tools, idx, max, tool) {
        char *serialized = yyjson_val_write(tool, 0, NULL);
        ASSERT_NOT_NULL(serialized);
        ASSERT_LT((int)strlen(serialized), 3200);
        free(serialized);
    }
    yyjson_doc_free(doc);
    free(json);
    PASS();
}

static bool mcp_tool_loads_upfront(const char *name) {
    return strcmp(name, "find_symbol") == 0 || strcmp(name, "find_references") == 0 ||
           strcmp(name, "get_code_snippet") == 0;
}

TEST(mcp_tools_list_loads_structural_path_upfront) {
    /* Claude Code defers MCP tools behind ToolSearch; exactly the structural
     * discovery path carries _meta["anthropic/alwaysLoad"], and no other tool
     * grows a _meta object. */
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}");
    ASSERT_NOT_NULL(resp);
    yyjson_doc *doc = yyjson_read(resp, strlen(resp), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *result = yyjson_obj_get(yyjson_doc_get_root(doc), "result");
    yyjson_val *tools = result ? yyjson_obj_get(result, "tools") : NULL;
    ASSERT_TRUE(yyjson_is_arr(tools));
    int upfront = 0;
    size_t idx;
    size_t max;
    yyjson_val *tool;
    yyjson_arr_foreach(tools, idx, max, tool) {
        const char *name = yyjson_get_str(yyjson_obj_get(tool, "name"));
        ASSERT_NOT_NULL(name);
        yyjson_val *meta = yyjson_obj_get(tool, "_meta");
        if (mcp_tool_loads_upfront(name)) {
            ASSERT_TRUE(yyjson_is_obj(meta));
            ASSERT_TRUE(yyjson_is_true(yyjson_obj_get(meta, "anthropic/alwaysLoad")));
            ASSERT_EQ((int)yyjson_obj_size(meta), 1);
            upfront++;
        } else {
            ASSERT_NULL(meta);
        }
    }
    ASSERT_EQ(upfront, 3);
    yyjson_doc_free(doc);
    free(resp);
    cbm_mcp_server_free(srv);
    PASS();
}

TEST(mcp_server_instructions_name_structural_questions) {
    /* With tool search the instructions are what a client shows before the
     * model searches (Codex also uses them as the namespace description), so
     * they must say which questions the graph answers and where grep fits. */
    char *init = cbm_mcp_initialize_response(NULL);
    ASSERT_NOT_NULL(init);
    yyjson_doc *doc = yyjson_read(init, strlen(init), 0);
    ASSERT_NOT_NULL(doc);
    const char *instructions =
        yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(doc), "instructions"));
    ASSERT_NOT_NULL(instructions);
    ASSERT_LTE((int)strlen(instructions), 4096);
    ASSERT_NOT_NULL(strstr(instructions, "code index of the repository"));
    ASSERT_NOT_NULL(strstr(instructions, "who calls a function"));
    ASSERT_NOT_NULL(strstr(instructions, "call chains"));
    ASSERT_NOT_NULL(strstr(instructions, "(C, C++, C#, Rust)"));
    ASSERT_NOT_NULL(strstr(instructions, "Grep and file reads fit literal text"));
    yyjson_doc_free(doc);
    free(init);
    PASS();
}

TEST(mcp_tools_have_behavior_annotations) {
    struct {
        const char *name;
        bool read_only;
        bool destructive;
        bool idempotent;
        bool open_world;
    } expected[] = {
        {"index_repository", false, false, true, false},
        /* The query tools resolve their store through the strictly
         * non-mutating query-only path: a corrupt database is reported and
         * left in place, never rebuilt. So the read-only annotations are
         * honest and plan-mode clients can expose these tools (#2118). */
        {"find_symbol", true, false, true, false},
        {"find_references", true, false, true, false},
        {"search_graph", true, false, true, false},
        {"trace_path", true, false, true, false},
        {"get_code_snippet", true, false, true, false},
        {"get_file_outline", true, false, true, false},
        {"list_projects", true, false, true, false},
        {"delete_project", false, true, true, false},
        {"index_status", true, false, true, false},
        {"check_index_coverage", true, false, true, false},
    };

    char *json = cbm_mcp_tools_list();
    ASSERT_NOT_NULL(json);
    yyjson_doc *doc = yyjson_read(json, strlen(json), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *tools = yyjson_obj_get(yyjson_doc_get_root(doc), "tools");
    ASSERT_NOT_NULL(tools);
    ASSERT_EQ(yyjson_arr_size(tools), sizeof(expected) / sizeof(expected[0]));

    size_t matched = 0;
    yyjson_arr_iter iter;
    yyjson_arr_iter_init(tools, &iter);
    yyjson_val *tool;
    while ((tool = yyjson_arr_iter_next(&iter)) != NULL) {
        yyjson_val *name_val = yyjson_obj_get(tool, "name");
        yyjson_val *annotations = yyjson_obj_get(tool, "annotations");
        ASSERT_NOT_NULL(name_val);
        ASSERT_NOT_NULL(annotations);
        ASSERT_TRUE(yyjson_is_obj(annotations));

        const char *name = yyjson_get_str(name_val);
        bool found = false;
        for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); i++) {
            if (strcmp(name, expected[i].name) != 0) {
                continue;
            }
            yyjson_val *read_only = yyjson_obj_get(annotations, "readOnlyHint");
            yyjson_val *destructive = yyjson_obj_get(annotations, "destructiveHint");
            yyjson_val *idempotent = yyjson_obj_get(annotations, "idempotentHint");
            yyjson_val *open_world = yyjson_obj_get(annotations, "openWorldHint");
            ASSERT_TRUE(yyjson_is_bool(read_only));
            ASSERT_TRUE(yyjson_is_bool(destructive));
            ASSERT_TRUE(yyjson_is_bool(idempotent));
            ASSERT_TRUE(yyjson_is_bool(open_world));
            ASSERT_EQ(yyjson_get_bool(read_only), expected[i].read_only);
            ASSERT_EQ(yyjson_get_bool(destructive), expected[i].destructive);
            ASSERT_EQ(yyjson_get_bool(idempotent), expected[i].idempotent);
            ASSERT_EQ(yyjson_get_bool(open_world), expected[i].open_world);
            found = true;
            matched++;
            break;
        }
        ASSERT_TRUE(found);
    }

    ASSERT_EQ(matched, sizeof(expected) / sizeof(expected[0]));
    yyjson_doc_free(doc);
    free(json);
    PASS();
}

/* #2118: annotations drive client auto-approval, so a mis-stamped read tool
 * is a real integration bug. Walk the REGISTERED tool list (not a mirrored
 * table) so a newly added tool cannot slip through: every tool must carry
 * annotations, a read-only tool can never be destructive, and only the tools
 * whose handlers actually mutate state may be non-read-only. */
static yyjson_val *find_tool_json(yyjson_val *tools, const char *name) {
    yyjson_arr_iter iter;
    yyjson_arr_iter_init(tools, &iter);
    yyjson_val *tool;
    while ((tool = yyjson_arr_iter_next(&iter)) != NULL) {
        const char *tool_name = yyjson_get_str(yyjson_obj_get(tool, "name"));
        if (tool_name && strcmp(tool_name, name) == 0) {
            return tool;
        }
    }
    return NULL;
}

static bool tool_in_list(const char *name, const char *const *list, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (strcmp(name, list[i]) == 0) {
            return true;
        }
    }
    return false;
}

TEST(mcp_tool_annotations_only_mutators_are_writable_issue2118) {
    /* Handlers that write user-visible state; everything else is read-only. */
    static const char *const mutating[] = {"index_repository", "delete_project"};
    /* Of those, only the one that removes existing data. */
    static const char *const destructive[] = {"delete_project"};
    const size_t n_mut = sizeof(mutating) / sizeof(mutating[0]);
    const size_t n_des = sizeof(destructive) / sizeof(destructive[0]);

    char *json = cbm_mcp_tools_list();
    ASSERT_NOT_NULL(json);
    yyjson_doc *doc = yyjson_read(json, strlen(json), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *tools = yyjson_obj_get(yyjson_doc_get_root(doc), "tools");
    ASSERT_NOT_NULL(tools);

    int count = cbm_mcp_tool_count();
    ASSERT_GT(count, 0);
    ASSERT_EQ(yyjson_arr_size(tools), (size_t)count);
    for (int i = 0; i < count; i++) {
        const char *name = cbm_mcp_tool_name(i);
        ASSERT_NOT_NULL(name);
        yyjson_val *tool = find_tool_json(tools, name);
        ASSERT_NOT_NULL(tool);
        yyjson_val *annotations = yyjson_obj_get(tool, "annotations");
        ASSERT_NOT_NULL(annotations);
        yyjson_val *read_only = yyjson_obj_get(annotations, "readOnlyHint");
        yyjson_val *destr = yyjson_obj_get(annotations, "destructiveHint");
        ASSERT_TRUE(yyjson_is_bool(read_only));
        ASSERT_TRUE(yyjson_is_bool(destr));
        bool is_mut = tool_in_list(name, mutating, n_mut);
        bool is_des = tool_in_list(name, destructive, n_des);
        if (yyjson_get_bool(read_only) == is_mut || yyjson_get_bool(destr) != is_des) {
            printf("  tool %s: readOnlyHint=%d destructiveHint=%d (want %d/%d)\n", name,
                   (int)yyjson_get_bool(read_only), (int)yyjson_get_bool(destr), (int)!is_mut,
                   (int)is_des);
        }
        ASSERT_EQ(yyjson_get_bool(read_only), !is_mut);
        ASSERT_EQ(yyjson_get_bool(destr), is_des);
    }

    yyjson_doc_free(doc);
    free(json);
    PASS();
}

TEST(mcp_index_repository_declares_name_override_issue571) {
    char *json = cbm_mcp_tools_list();
    ASSERT_NOT_NULL(json);
    ASSERT_NOT_NULL(strstr(json, "\"index_repository\""));
    ASSERT_NOT_NULL(strstr(json, "\"name\":{\"type\":\"string\""));
    ASSERT_NOT_NULL(strstr(json, "Non-ASCII bytes are encoded"));
    free(json);
    PASS();
}

TEST(mcp_tools_array_schemas_have_items) {
    /* VS Code 1.112+ rejects array schemas without "items" (see
     * https://github.com/microsoft/vscode/issues/248810).
     * Walk every tool's inputSchema and verify that every "type":"array"
     * property also contains "items". */
    char *json = cbm_mcp_tools_list();
    ASSERT_NOT_NULL(json);

    /* Scan for all occurrences of "type":"array" — each must be followed
     * by "items" before the next closing brace of that property. */
    const char *p = json;
    while ((p = strstr(p, "\"type\":\"array\"")) != NULL) {
        /* Find the enclosing '}' for this property object */
        const char *end = strchr(p, '}');
        ASSERT_NOT_NULL(end);
        /* "items" must appear between p and end */
        size_t span = (size_t)(end - p);
        char *segment = malloc(span + 1);
        memcpy(segment, p, span);
        segment[span] = '\0';
        ASSERT_NOT_NULL(strstr(segment, "\"items\"")); /* array missing items */
        free(segment);
        p = end;
    }

    free(json);
    PASS();
}

TEST(mcp_search_graph_pattern_descriptions_issue2050) {
    char *json = cbm_mcp_tools_list();
    ASSERT_NOT_NULL(json);
    yyjson_doc *doc = yyjson_read(json, strlen(json), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *tools = yyjson_obj_get(yyjson_doc_get_root(doc), "tools");
    yyjson_val *tool;
    yyjson_arr_iter iter;
    yyjson_arr_iter_init(tools, &iter);
    yyjson_val *search = NULL;
    while ((tool = yyjson_arr_iter_next(&iter)) != NULL) {
        const char *name = yyjson_get_str(yyjson_obj_get(tool, "name"));
        if (name && strcmp(name, "search_graph") == 0) {
            search = tool;
            break;
        }
    }
    ASSERT_NOT_NULL(search);
    yyjson_val *schema = yyjson_obj_get(search, "inputSchema");
    yyjson_val *props = yyjson_obj_get(schema, "properties");
    ASSERT_NOT_NULL(props);
    const char *names[] = {"name_pattern", "qn_pattern", "file_pattern"};
    const char *terms[] = {"regex", "regex", "glob"};
    for (size_t i = 0; i < 3; i++) {
        yyjson_val *field = yyjson_obj_get(props, names[i]);
        ASSERT_NOT_NULL(field);
        const char *description = yyjson_get_str(yyjson_obj_get(field, "description"));
        ASSERT_NOT_NULL(description);
        ASSERT_NOT_NULL(strstr(description, terms[i]));
    }
    yyjson_doc_free(doc);
    free(json);
    PASS();
}

TEST(mcp_check_index_coverage_description_names_required_inputs_issue3130) {
    /* Only project is schema-required, but the handler rejects a call that
     * has neither paths nor scopes, so the description must say so. */
    char *json = cbm_mcp_tools_list();
    ASSERT_NOT_NULL(json);
    yyjson_doc *doc = yyjson_read(json, strlen(json), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *tool =
        find_tool_json(yyjson_obj_get(yyjson_doc_get_root(doc), "tools"), "check_index_coverage");
    const char *description = yyjson_get_str(yyjson_obj_get(tool, "description"));
    ASSERT_NOT_NULL(description);
    ASSERT_NOT_NULL(strstr(description, "needs paths/scopes"));
    yyjson_doc_free(doc);
    free(json);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);
    const char *project = "coverage-required-inputs";
    ASSERT_EQ(cbm_store_upsert_project(store, project, cbm_tmpdir()), CBM_STORE_OK);
    cbm_mcp_server_set_project(srv, project);
    char *resp = cbm_mcp_handle_tool(srv, "check_index_coverage",
                                     "{\"project\":\"coverage-required-inputs\",\"paths\":[]}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "paths or scopes is required"));
    free(resp);
    cbm_mcp_server_free(srv);
    PASS();
}

TEST(mcp_text_result) {
    char *json = cbm_mcp_text_result("{\"total\":5}", false);
    ASSERT_NOT_NULL(json);
    ASSERT_NOT_NULL(strstr(json, "\"type\":\"text\""));
    /* The text value is JSON-escaped inside the "text" field */
    ASSERT_NOT_NULL(strstr(json, "total"));
    ASSERT_NOT_NULL(strstr(json, "\"structuredContent\":{\"total\":5}"));
    ASSERT_NOT_NULL(strstr(json, "\"isError\":false"));
    ASSERT_NULL(strstr(json, "\"isError\":true"));
    free(json);
    PASS();
}

TEST(mcp_text_result_omits_structured_content_for_plain_text) {
    /* A non-JSON payload must not produce a structuredContent key AT ALL.
     *
     * History, because this field has now been wrong in both directions:
     * pre-#1488 it duplicated the whole payload ({"text": <payload>} beside an
     * identical content[0].text — 2.05x the bytes). #1488 replaced that with an
     * EMPTY object — and spec-compliant clients (Claude Code among them) treat
     * structuredContent as THE result whenever the tool declares an
     * outputSchema, so every default-format search_graph/trace_path rendered as
     * literally "{}" (#1522). Empty is not honest; it is a second lie.
     *
     * The corrected contract: no duplication AND no empty-object placeholder.
     * A text payload travels once, in content[0].text, and the envelope simply
     * has no structuredContent. (Real JSON objects and error envelopes keep
     * theirs — that is structure, not padding.) */
    char *json = cbm_mcp_text_result("plain text", false);
    ASSERT_NOT_NULL(json);
    ASSERT_NULL(strstr(json, "\"structuredContent\""));
    /* The payload is still delivered — exactly once. */
    ASSERT_NOT_NULL(strstr(json, "\"text\":\"plain text\""));
    ASSERT_NOT_NULL(strstr(json, "\"isError\":false"));
    free(json);
    PASS();
}

TEST(mcp_text_result_reversibly_encodes_invalid_utf8_as_standard_json) {
    const char invalid[] = {'n', 'a', 'm', 'e', (char)0xff, '\0'};
    char *json = cbm_mcp_text_result(invalid, false);
    ASSERT_NOT_NULL(json);

    /* Strict parsing is the interoperability contract: never rely on
     * YYJSON_WRITE_ALLOW_INVALID_UNICODE's non-standard byte passthrough. */
    yyjson_doc *doc = yyjson_read(json, strlen(json), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *content = yyjson_obj_get(root, "content");
    yyjson_val *item = yyjson_arr_get_first(content);
    yyjson_val *text_value = item ? yyjson_obj_get(item, "text") : NULL;
    ASSERT_TRUE(yyjson_is_str(text_value));
    ASSERT_STR_EQ(yyjson_get_str(text_value), "@bytes:6e616d65ff");
    yyjson_doc_free(doc);
    free(json);

    json = cbm_mcp_text_result("@bytes:6e616d65ff", false);
    ASSERT_NOT_NULL(json);
    doc = yyjson_read(json, strlen(json), 0);
    ASSERT_NOT_NULL(doc);
    root = yyjson_doc_get_root(doc);
    content = yyjson_obj_get(root, "content");
    item = yyjson_arr_get_first(content);
    text_value = item ? yyjson_obj_get(item, "text") : NULL;
    ASSERT_TRUE(yyjson_is_str(text_value));
    ASSERT_STR_EQ(yyjson_get_str(text_value), "@utf8:@bytes:6e616d65ff");
    yyjson_doc_free(doc);
    free(json);
    PASS();
}

TEST(mcp_cancel_matches_request_id) {
    ASSERT_TRUE(cbm_mcp_cancel_request_matches("{\"requestId\":7}", 7, NULL));
    ASSERT_FALSE(cbm_mcp_cancel_request_matches("{\"requestId\":8}", 7, NULL));
    ASSERT_TRUE(cbm_mcp_cancel_request_matches("{\"requestId\":\"call-1\"}", -1, "call-1"));
    ASSERT_FALSE(cbm_mcp_cancel_request_matches("{\"requestId\":\"call-2\"}", -1, "call-1"));
    ASSERT_FALSE(cbm_mcp_cancel_request_matches("{\"requestId\":7}", -1, "7"));
    ASSERT_FALSE(cbm_mcp_cancel_request_matches("{}", 7, NULL));
    PASS();
}

TEST(mcp_text_result_error) {
    char *json = cbm_mcp_text_result("something failed", true);
    ASSERT_NOT_NULL(json);
    ASSERT_NOT_NULL(strstr(json, "\"structuredContent\":{\"error\":\"something failed\"}"));
    ASSERT_NOT_NULL(strstr(json, "\"isError\":true"));
    ASSERT_NOT_NULL(strstr(json, "something failed"));
    free(json);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  ARGUMENT EXTRACTION
 * ══════════════════════════════════════════════════════════════════ */

TEST(mcp_get_tool_name) {
    const char *params = "{\"name\":\"search_graph\",\"arguments\":{\"label\":\"Function\"}}";
    char *name = cbm_mcp_get_tool_name(params);
    ASSERT_NOT_NULL(name);
    ASSERT_STR_EQ(name, "search_graph");
    free(name);
    PASS();
}

TEST(mcp_get_arguments) {
    const char *params =
        "{\"name\":\"search_graph\",\"arguments\":{\"label\":\"Function\",\"limit\":5}}";
    char *args = cbm_mcp_get_arguments(params);
    ASSERT_NOT_NULL(args);
    ASSERT_NOT_NULL(strstr(args, "\"label\":\"Function\""));
    ASSERT_NOT_NULL(strstr(args, "\"limit\":5"));
    free(args);
    PASS();
}

TEST(mcp_get_string_arg) {
    const char *args = "{\"label\":\"Function\",\"name_pattern\":\".*Order.*\"}";
    char *val = cbm_mcp_get_string_arg(args, "label");
    ASSERT_NOT_NULL(val);
    ASSERT_STR_EQ(val, "Function");
    free(val);

    val = cbm_mcp_get_string_arg(args, "name_pattern");
    ASSERT_NOT_NULL(val);
    ASSERT_STR_EQ(val, ".*Order.*");
    free(val);

    val = cbm_mcp_get_string_arg(args, "nonexistent");
    ASSERT_NULL(val);
    PASS();
}

TEST(mcp_get_int_arg) {
    const char *args = "{\"limit\":10,\"offset\":5}";
    int val = cbm_mcp_get_int_arg(args, "limit", 0);
    ASSERT_EQ(val, 10);
    val = cbm_mcp_get_int_arg(args, "offset", 0);
    ASSERT_EQ(val, 5);
    val = cbm_mcp_get_int_arg(args, "missing", 42);
    ASSERT_EQ(val, 42);
    /* Out-of-int-range integers return the default instead of truncating:
     * 2^32 + 1 used to read back as 1 through yyjson_get_int's int cast. */
    val = cbm_mcp_get_int_arg("{\"limit\":4294967297}", "limit", 17);
    ASSERT_EQ(val, 17);
    val = cbm_mcp_get_int_arg("{\"limit\":-4294967297}", "limit", 19);
    ASSERT_EQ(val, 19);
    val = cbm_mcp_get_int_arg("{\"limit\":2147483648}", "limit", 23);
    ASSERT_EQ(val, 23);
    val = cbm_mcp_get_int_arg("{\"limit\":-9223372036854775808}", "limit", 29);
    ASSERT_EQ(val, 29);
    /* Boundary values and a negative in-range value still pass through. */
    val = cbm_mcp_get_int_arg("{\"limit\":2147483647}", "limit", 0);
    ASSERT_EQ(val, 2147483647);
    val = cbm_mcp_get_int_arg("{\"limit\":-2147483648}", "limit", 0);
    ASSERT_EQ(val, -2147483648);
    val = cbm_mcp_get_int_arg("{\"limit\":-7}", "limit", 0);
    ASSERT_EQ(val, -7);
    PASS();
}

TEST(mcp_get_bool_arg) {
    const char *args = "{\"include_connected\":true,\"regex\":false}";
    bool val = cbm_mcp_get_bool_arg(args, "include_connected");
    ASSERT_TRUE(val);
    val = cbm_mcp_get_bool_arg(args, "regex");
    ASSERT_FALSE(val);
    val = cbm_mcp_get_bool_arg(args, "missing");
    ASSERT_FALSE(val);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  SERVER HANDLE — PROTOCOL FLOW
 * ══════════════════════════════════════════════════════════════════ */

TEST(server_handle_initialize) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
                                   "\"params\":{\"capabilities\":{}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"id\":1"));
    ASSERT_NOT_NULL(strstr(resp, "codebase-memory-mcp"));
    ASSERT_NOT_NULL(strstr(resp, "capabilities"));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(server_handle_initialized_notification) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    /* Notification has no id → no response */
    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");
    ASSERT_NULL(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(server_handle_tools_list) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"id\":2"));
    ASSERT_NOT_NULL(strstr(resp, "search_graph"));
    ASSERT_NOT_NULL(strstr(resp, "trace_path"));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(server_handle_tools_list_defaults_to_all_tools_and_accepts_cursor) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":200,\"method\":\"tools/list\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"id\":200"));
    ASSERT_NULL(strstr(resp, "\"nextCursor\""));
    ASSERT_NOT_NULL(strstr(resp, "index_repository"));
    ASSERT_NOT_NULL(strstr(resp, "delete_project"));
    ASSERT_NOT_NULL(strstr(resp, "check_index_coverage"));
    free(resp);

    resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":202,\"method\":\"tools/list\",\"params\":{}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"id\":202"));
    ASSERT_NULL(strstr(resp, "\"nextCursor\""));
    ASSERT_NOT_NULL(strstr(resp, "delete_project"));
    ASSERT_NOT_NULL(strstr(resp, "check_index_coverage"));
    free(resp);

    /* A cursored page advertises nextCursor exactly while tools remain after
     * it. This used to pass the literal cursor "8", which silently encoded
     * "there are at most MCP_TOOLS_PAGE_SIZE * 2 tools" -- so registering a
     * 17th tool broke it for a reason that had nothing to do with pagination.
     * Derive the offset from the live count instead: the final page, wherever
     * it falls, is the one that must not advertise more. */
    resp = cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":203,\"method\":\"tools/list\"}");
    ASSERT_NOT_NULL(resp);
    size_t total_tools = mcp_response_tool_count(resp);
    free(resp);
    ASSERT_TRUE(total_tools > 1U);

    char last_page_req[160];
    snprintf(last_page_req, sizeof(last_page_req),
             "{\"jsonrpc\":\"2.0\",\"id\":201,\"method\":\"tools/list\","
             "\"params\":{\"cursor\":\"%zu\"}}",
             total_tools - 1U);
    resp = cbm_mcp_server_handle(srv, last_page_req);
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"id\":201"));
    ASSERT_NULL(strstr(resp, "\"nextCursor\""));
    ASSERT_EQ(mcp_response_tool_count(resp), 1U);
    free(resp);

    /* ...and a page that does have tools after it MUST advertise the cursor,
     * so the assertion above cannot pass merely because paging never emits. */
    resp = cbm_mcp_server_handle(
        srv,
        "{\"jsonrpc\":\"2.0\",\"id\":204,\"method\":\"tools/list\",\"params\":{\"cursor\":\"0\"}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"nextCursor\""));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(server_handle_logs_request_without_params) {
    mcp_log_buf[0] = '\0';
    CBMLogLevel prev_level = cbm_log_get_level();
    cbm_log_set_level(CBM_LOG_DEBUG);
    cbm_log_set_format(CBM_LOG_FORMAT_TEXT);
    cbm_log_set_sink_ex(mcp_capture_log, CBM_LOG_SINK_REPLACE);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":210,\"method\":\"tools/list\","
                                   "\"params\":{\"token\":\"secret\"}}");
    ASSERT_NOT_NULL(resp);
    free(resp);
    cbm_mcp_server_free(srv);

    cbm_log_set_sink(NULL);
    cbm_log_set_level(prev_level);

    ASSERT_NOT_NULL(strstr(mcp_log_buf, "msg=mcp.request"));
    ASSERT_NOT_NULL(strstr(mcp_log_buf, "protocol=jsonrpc"));
    ASSERT_NOT_NULL(strstr(mcp_log_buf, "method=tools/list"));
    ASSERT_NOT_NULL(strstr(mcp_log_buf, "status=ok"));
    ASSERT_NOT_NULL(strstr(mcp_log_buf, "handler_duration_ms="));
    ASSERT_NOT_NULL(strstr(mcp_log_buf, "response_serialization_ms="));
    ASSERT_NOT_NULL(strstr(mcp_log_buf, "cancelled=false"));
    ASSERT_NOT_NULL(strstr(mcp_log_buf, "timed_out=false"));
    ASSERT_NULL(strstr(mcp_log_buf, "token"));
    ASSERT_NULL(strstr(mcp_log_buf, "secret"));
    PASS();
}

static bool mcp_logged_field_matches(yyjson_val *record, const char *key, yyjson_val *expected) {
    yyjson_val *logged = yyjson_obj_get(record, key);
    if (!expected) {
        return logged == NULL;
    }
    char number[CBM_SZ_32];
    const char *want = yyjson_get_str(expected);
    if (yyjson_is_int(expected)) {
        snprintf(number, sizeof(number), "%lld", (long long)yyjson_get_sint(expected));
        want = number;
    }
    return want && yyjson_is_str(logged) && strcmp(yyjson_get_str(logged), want) == 0;
}

TEST(server_handle_failed_request_logs_its_error) {
    static const struct {
        const char *request;
        const char *outer;
        const char *inner;
        const char *message_key;
    } cases[] = {
        {"{\"jsonrpc\":\"2.0\",\"id\":20,\"method\":\"tools/call\",\"params\":{\"name\":"
         "\"trace_call_path\",\"arguments\":{\"function_name\":\"NonExistent\","
         "\"project\":\"nonexistent\"}}}",
         "result", "structuredContent", "error"},
        {"{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"unknown/method\"}", "error", NULL, "message"},
    };
    CBMLogLevel prev_level = cbm_log_get_level();
    CBMLogFormat prev_format = cbm_log_get_format();
    cbm_log_set_level(CBM_LOG_DEBUG);
    cbm_log_set_format(CBM_LOG_FORMAT_JSON);
    cbm_log_set_sink_ex(mcp_capture_log, CBM_LOG_SINK_REPLACE);
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        mcp_log_buf[0] = '\0';
        char *resp = cbm_mcp_server_handle(srv, cases[i].request);
        yyjson_doc *resp_doc = resp ? yyjson_read(resp, strlen(resp), 0) : NULL;
        yyjson_doc *log_doc = yyjson_read(mcp_log_buf, strlen(mcp_log_buf), 0);
        yyjson_val *outer = yyjson_obj_get(yyjson_doc_get_root(resp_doc), cases[i].outer);
        yyjson_val *reason = cases[i].inner ? yyjson_obj_get(outer, cases[i].inner) : outer;
        yyjson_val *message = yyjson_obj_get(reason, cases[i].message_key);
        yyjson_val *record = yyjson_doc_get_root(log_doc);
        ASSERT(yyjson_equals_str(yyjson_obj_get(record, "event"), "mcp.request"));
        ASSERT_NOT_NULL(yyjson_get_str(message));
        ASSERT(mcp_logged_field_matches(record, "error", message));
        ASSERT(mcp_logged_field_matches(record, "error_code", yyjson_obj_get(reason, "code")));
        yyjson_doc_free(log_doc);
        yyjson_doc_free(resp_doc);
        free(resp);
    }

    mcp_log_buf[0] = '\0';
    char *ok =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/list\"}");
    yyjson_doc *ok_log = yyjson_read(mcp_log_buf, strlen(mcp_log_buf), 0);
    ASSERT(yyjson_equals_str(yyjson_obj_get(yyjson_doc_get_root(ok_log), "event"), "mcp.request"));
    ASSERT_NULL(yyjson_obj_get(yyjson_doc_get_root(ok_log), "error"));
    yyjson_doc_free(ok_log);
    free(ok);

    cbm_mcp_server_free(srv);
    cbm_log_set_sink(NULL);
    cbm_log_set_format(prev_format);
    cbm_log_set_level(prev_level);
    PASS();
}

/* The error a failed call logs is cut to a bound, never inside a UTF-8
 * character. The refusal of a root outside CBM_ALLOWED_ROOT echoes the path, so
 * the path decides where the cut falls. */
TEST(server_handle_failed_request_log_cut_keeps_whole_characters) {
    static const char two_byte_char[] = "\xd0\x96";
    const size_t width = sizeof(two_byte_char) - 1;
    char *allowed = th_mktempdir("cbm_logcut");
    ASSERT_NOT_NULL(allowed);
    char *saved_allowed = mcp_test_env_swap("CBM_ALLOWED_ROOT", allowed);
    CBMLogLevel prev_level = cbm_log_get_level();
    CBMLogFormat prev_format = cbm_log_get_format();
    cbm_log_set_level(CBM_LOG_DEBUG);
    cbm_log_set_format(CBM_LOG_FORMAT_JSON);
    cbm_log_set_sink_ex(mcp_capture_log, CBM_LOG_SINK_REPLACE);
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);

    bool straddled = false;
    for (size_t pad = 0; pad < width; pad++) {
        char name[CBM_SZ_512];
        size_t len = pad;
        memset(name, 'a', pad);
        while (len < CBM_SZ_256 + pad) {
            memcpy(name + len, two_byte_char, width);
            len += width;
        }
        name[len] = '\0';
        char request[CBM_SZ_1K];
        snprintf(request, sizeof(request),
                 "{\"jsonrpc\":\"2.0\",\"id\":21,\"method\":\"tools/call\",\"params\":{"
                 "\"name\":\"index_repository\",\"arguments\":{\"repo_path\":\"Q:/%s\"}}}",
                 name);
        mcp_log_buf[0] = '\0';
        char *resp = cbm_mcp_server_handle(srv, request);
        yyjson_doc *resp_doc = resp ? yyjson_read(resp, strlen(resp), 0) : NULL;
        yyjson_doc *log_doc = yyjson_read(mcp_log_buf, strlen(mcp_log_buf), 0);
        yyjson_val *result = yyjson_obj_get(yyjson_doc_get_root(resp_doc), "result");
        yyjson_val *structured = yyjson_obj_get(result, "structuredContent");
        yyjson_val *record = yyjson_doc_get_root(log_doc);
        const char *full = yyjson_get_str(yyjson_obj_get(structured, "error"));
        const char *logged = yyjson_get_str(yyjson_obj_get(record, "error"));
        ASSERT(yyjson_equals_str(yyjson_obj_get(record, "event"), "mcp.request"));
        ASSERT_NOT_NULL(full);
        ASSERT_NOT_NULL(strstr(full, "outside the allowed root"));
        ASSERT_NOT_NULL(logged);
        size_t cut = strlen(logged);
        ASSERT(strlen(full) >= CBM_SZ_256);
        ASSERT(cut < CBM_SZ_256);
        ASSERT(cut + width >= CBM_SZ_256);
        ASSERT(strncmp(full, logged, cut) == 0);
        ASSERT(((unsigned char)full[cut] & 0xC0) != 0x80);
        straddled = straddled || ((unsigned char)full[CBM_SZ_256 - 1] & 0xC0) == 0x80;
        yyjson_doc_free(log_doc);
        yyjson_doc_free(resp_doc);
        free(resp);
    }
    ASSERT(straddled);

    cbm_mcp_server_free(srv);
    cbm_log_set_sink(NULL);
    cbm_log_set_format(prev_format);
    cbm_log_set_level(prev_level);
    mcp_test_env_restore("CBM_ALLOWED_ROOT", saved_allowed);
    th_rmtree(allowed);
    PASS();
}

TEST(server_handle_unknown_method) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"unknown/method\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"error\""));
    ASSERT_NOT_NULL(strstr(resp, "-32601")); /* Method not found */
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

/* Issue #2433: a modern client probes server/discover before initialize.
 * The -32601 stays so it falls back; only that probe is logged as info. */
TEST(server_handle_discover_probe_logs_info) {
    mcp_log_buf[0] = '\0';
    CBMLogLevel prev_level = cbm_log_get_level();
    cbm_log_set_level(CBM_LOG_DEBUG);
    cbm_log_set_format(CBM_LOG_FORMAT_TEXT);
    cbm_log_set_sink_ex(mcp_capture_log, CBM_LOG_SINK_REPLACE);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"server/discover\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"code\":-32601"));
    ASSERT_NOT_NULL(strstr(resp, "Method not found"));
    ASSERT_NOT_NULL(strstr(mcp_log_buf, "method=server/discover"));
    ASSERT_NOT_NULL(strstr(mcp_log_buf, "level=info"));
    ASSERT_NOT_NULL(strstr(mcp_log_buf, "status=ok"));
    ASSERT_NULL(strstr(mcp_log_buf, "level=warn"));
    ASSERT_NULL(strstr(mcp_log_buf, "status=error"));
    free(resp);

    mcp_log_buf[0] = '\0';
    resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"unknown/method\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "-32601"));
    ASSERT_NOT_NULL(strstr(mcp_log_buf, "method=unknown/method"));
    ASSERT_NOT_NULL(strstr(mcp_log_buf, "level=warn"));
    ASSERT_NOT_NULL(strstr(mcp_log_buf, "status=error"));
    free(resp);

    resp = cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"initialize\","
                                      "\"params\":{\"protocolVersion\":\"2026-07-28\"}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "2025-11-25"));
    ASSERT_NULL(strstr(resp, "2026-07-28"));
    free(resp);

    resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"resources/list\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"resources\":[]"));
    ASSERT_NULL(strstr(resp, "-32601"));
    free(resp);

    cbm_mcp_server_free(srv);
    cbm_log_set_sink(NULL);
    cbm_log_set_level(prev_level);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  TOOL HANDLERS (via server_handle)
 * ══════════════════════════════════════════════════════════════════ */

/* Helper: create a server with an in-memory store populated with test data */
static cbm_mcp_server_t *setup_mcp_with_data(void) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL); /* NULL = in-memory */
    return srv;
}

static char *extract_text_content(const char *mcp_result);

TEST(tool_list_projects_empty) {
    cbm_mcp_server_t *srv = setup_mcp_with_data();

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"list_projects\",\"arguments\":{}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"id\":10"));
    /* Should return a result (possibly empty list) */
    ASSERT_NOT_NULL(strstr(resp, "\"result\""));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

/* A cache directory that exists but holds no project is the first-run state.
 * list_projects must answer it with a well-formed empty page in both
 * encodings: zero rows, zero totals, no further page, and the indexing hint.
 *
 * This is also the one input on which the record array is never allocated.
 * The assertions are the behavioural half and hold on every platform; that the
 * sort is not handed a null base is visible only where the C library declares
 * it nonnull and the sanitizer halts on the report (see the same note on
 * pass_similarity_empty_graph_no_entries). Do not read a green run on a
 * recovering lane as proof that the guard is still in place. */
TEST(tool_list_projects_empty_cache_returns_wellformed_empty_page) {
    mcp_search_cache_t cache;
    ASSERT_TRUE(mcp_search_cache_open(&cache, "cbm-list-empty"));
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    char *json_response =
        srv ? cbm_mcp_handle_tool(srv, "list_projects", "{\"format\":\"json\"}") : NULL;
    char *json_text = json_response ? extract_text_content(json_response) : NULL;
    bool json_empty_page =
        json_text && strstr(json_text, "\"projects\":[]") && strstr(json_text, "\"total\":0") &&
        strstr(json_text, "\"returned\":0") && strstr(json_text, "\"has_more\":false") &&
        !strstr(json_text, "next_offset") && strstr(json_text, "No projects indexed");
    bool json_not_error = json_response && !strstr(json_response, "\"isError\":true");

    char *tree_response = srv ? cbm_mcp_handle_tool(srv, "list_projects", "{}") : NULL;
    char *tree_text = tree_response ? extract_text_content(tree_response) : NULL;
    bool tree_empty_page =
        tree_text && strstr(tree_text, "projects: 0 ") && strstr(tree_text, "total: 0\n") &&
        strstr(tree_text, "returned: 0\n") && strstr(tree_text, "has_more: false\n") &&
        !strstr(tree_text, "next_offset") && strstr(tree_text, "No projects indexed");
    bool tree_not_error = tree_response && !strstr(tree_response, "\"isError\":true");

    free(json_text);
    free(json_response);
    free(tree_text);
    free(tree_response);
    cbm_mcp_server_free(srv);
    ASSERT_TRUE(mcp_search_cache_close(&cache));

    ASSERT_NOT_NULL(srv);
    ASSERT_TRUE(json_not_error);
    ASSERT_TRUE(json_empty_page);
    ASSERT_TRUE(tree_not_error);
    ASSERT_TRUE(tree_empty_page);
    PASS();
}

TEST(tool_unknown_tool) {
    cbm_mcp_server_t *srv = setup_mcp_with_data();

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":12,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"nonexistent_tool\",\"arguments\":{}}}");
    ASSERT_NOT_NULL(resp);
    /* Should return result with isError */
    ASSERT_NOT_NULL(strstr(resp, "isError"));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_get_file_outline_returns_bounded_filtered_columnar_rows_issue469) {
    cbm_mcp_server_t *srv = setup_mcp_with_data();
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);
    ASSERT_EQ(cbm_store_upsert_project(store, "outline-project", "/tmp/outline-project"),
              CBM_STORE_OK);
    cbm_mcp_server_set_project(srv, "outline-project");

    cbm_node_t nodes[] = {
        {.project = "outline-project",
         .label = "Module",
         .name = "main",
         .qualified_name = "outline-project.main",
         .file_path = "src/main.c",
         .start_line = 1,
         .end_line = 80},
        {.project = "outline-project",
         .label = "Function",
         .name = "alpha",
         .qualified_name = "outline-project.src.main.alpha",
         .file_path = "src/main.c",
         .start_line = 10,
         .end_line = 14},
        {.project = "outline-project",
         .label = "Class",
         .name = "IgnoredClass",
         .qualified_name = "outline-project.src.main.IgnoredClass",
         .file_path = "src/main.c",
         .start_line = 15,
         .end_line = 40},
        {.project = "outline-project",
         .label = "Method",
         .name = "omega",
         .qualified_name = "outline-project.src.main.omega",
         .file_path = "src/main.c",
         .start_line = 30,
         .end_line = 33},
        {.project = "outline-project",
         .label = "Function",
         .name = "other",
         .qualified_name = "outline-project.src.other.other",
         .file_path = "src/other.c",
         .start_line = 1,
         .end_line = 2},
    };
    for (size_t i = 0; i < sizeof(nodes) / sizeof(nodes[0]); i++) {
        ASSERT_GT(cbm_store_upsert_node(store, &nodes[i]), 0);
    }

    char *response =
        cbm_mcp_handle_tool(srv, "get_file_outline",
                            "{\"project\":\"outline-project\",\"file_path\":\"src/main.c\","
                            "\"labels\":[\"Function\",\"Method\"],\"limit\":1}");
    ASSERT_NOT_NULL(response);
    ASSERT_NOT_NULL(strstr(response, "cols"));
    ASSERT_NOT_NULL(strstr(response, "(cols: name label lines qn)"));
    ASSERT_NOT_NULL(strstr(response, "alpha"));
    ASSERT_NULL(strstr(response, "omega"));
    ASSERT_NULL(strstr(response, "IgnoredClass"));
    ASSERT_NOT_NULL(strstr(response, "total: 2"));
    ASSERT_NOT_NULL(strstr(response, "has_more: true"));
    ASSERT_NULL(strstr(response, "unknown tool"));
    free(response);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_get_file_outline_validates_json_path_limit_and_cancel_issue469) {
    cbm_mcp_server_t *srv = setup_mcp_with_data();
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);
    ASSERT_EQ(cbm_store_upsert_project(store, "outline-controls", "/tmp/outline-controls"),
              CBM_STORE_OK);
    cbm_mcp_server_set_project(srv, "outline-controls");
    cbm_node_t node = {.project = "outline-controls",
                       .label = "Function",
                       .name = "bounded",
                       .qualified_name = "outline-controls.src.main.bounded",
                       .file_path = "src/main.c",
                       .start_line = 7,
                       .end_line = 9};
    ASSERT_GT(cbm_store_upsert_node(store, &node), 0);

    char *response =
        cbm_mcp_handle_tool(srv, "get_file_outline",
                            "{\"project\":\"outline-controls\",\"file_path\":\"../outside.c\"}");
    ASSERT_NOT_NULL(response);
    ASSERT_NOT_NULL(strstr(response, "repository-relative"));
    ASSERT_NOT_NULL(strstr(response, "isError"));
    free(response);

    response = cbm_mcp_handle_tool(
        srv, "get_file_outline",
        "{\"project\":\"outline-controls\",\"file_path\":\"src/main.c\",\"limit\":201}");
    ASSERT_NOT_NULL(response);
    ASSERT_NOT_NULL(strstr(response, "between 1 and 200"));
    ASSERT_NOT_NULL(strstr(response, "isError"));
    free(response);

    response = cbm_mcp_handle_tool(srv, "get_file_outline",
                                   "{\"project\":\"outline-controls\",\"file_path\":\"src/main.c\","
                                   "\"format\":\"json\"}");
    ASSERT_NOT_NULL(response);
    char *inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    yyjson_doc *doc = yyjson_read(inner, strlen(inner), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *root = yyjson_doc_get_root(doc);
    ASSERT_TRUE(yyjson_is_arr(yyjson_obj_get(root, "cols")));
    ASSERT_TRUE(yyjson_is_arr(yyjson_obj_get(root, "rows")));
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(root, "total")), 1);
    yyjson_doc_free(doc);
    free(inner);
    free(response);

    ASSERT_TRUE(cbm_mcp_server_request_scope_begin(srv));
    ASSERT_TRUE(cbm_mcp_server_cancel_active(srv));
    response = cbm_mcp_handle_tool(
        srv, "get_file_outline", "{\"project\":\"outline-controls\",\"file_path\":\"src/main.c\"}");
    ASSERT_NOT_NULL(response);
    ASSERT_NOT_NULL(strstr(response, "cancelled for this request"));
    ASSERT_NOT_NULL(strstr(response, "isError"));
    free(response);
    cbm_mcp_server_request_scope_end(srv);

    response = cbm_mcp_handle_tool(
        srv, "get_file_outline", "{\"project\":\"outline-controls\",\"file_path\":\"src/main.c\"}");
    ASSERT_NOT_NULL(response);
    ASSERT_NOT_NULL(strstr(response, "bounded"));
    ASSERT_NULL(strstr(response, "cancelled"));
    free(response);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_search_graph_basic) {
    cbm_mcp_server_t *srv = setup_mcp_with_data();

    /* search_graph with no project → should work on empty store */
    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":13,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"search_graph\","
                                   "\"arguments\":{\"label\":\"Function\",\"limit\":10}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"result\""));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

/* Forward declarations for helpers defined later in this file */
static cbm_mcp_server_t *setup_snippet_server(char *tmp_dir, size_t tmp_sz);
static void cleanup_snippet_dir(const char *tmp_dir);

/* A real Function/name match can disappear under any additional structural
 * filter. The diagnostic must not turn that absence into a claim about the
 * label or spelling. Exercise the same graph through both response encodings. */
TEST(tool_search_graph_empty_hint_describes_combined_filters_issue1366) {
    static const char filtered_hint[] =
        "No results match the current filters; broaden or remove filters and retry.";
    static const char regex_hint[] =
        "No results; file_pattern is a glob (* ? **), not a regex, so ^ $ | ( ) are literal "
        "characters (e.g. src/ui/* instead of ^src/ui/).";
    static const char core_hint[] = "Core qn/name/label/file/lines fields are already present.";
    static const struct {
        const char *filters;
        int total;
        const char *hint;
    } cases[] = {
        {"\"label\":\"Function\",\"name_pattern\":\"^entry$\"", 1, NULL},
        {"\"label\":\"Function\",\"name_pattern\":\"^entry$\","
         "\"file_pattern\":\"src/*.c\",\"qn_pattern\":\"^hint1366[.]src[.]entry$\","
         "\"relationship\":\"CALLS\",\"min_degree\":1,\"max_degree\":1",
         1, NULL},
        {"\"label\":\"Function\",\"file_pattern\":\"missing-file-sentinel/*\"", 0, filtered_hint},
        {"\"label\":\"Function\",\"name_pattern\":\"^entry$\","
         "\"qn_pattern\":\"missing-qn-sentinel\"",
         0, filtered_hint},
        {"\"label\":\"Function\",\"name_pattern\":\"^entry$\","
         "\"relationship\":\"IMPORTS\"",
         0, filtered_hint},
        {"\"label\":\"Function\",\"name_pattern\":\"^entry$\",\"min_degree\":2", 0, filtered_hint},
        {"\"label\":\"Function\",\"name_pattern\":\"^entry$\",\"max_degree\":0", 0, filtered_hint},
        {"\"label\":\"Function\",\"name_pattern\":\"^entry$\","
         "\"exclude_entry_points\":true",
         0, filtered_hint},
        {"\"label\":\"Function\",\"name_pattern\":\"^entry$\","
         "\"file_pattern\":\"missing-file-sentinel/*\","
         "\"qn_pattern\":\"missing-qn-sentinel\"",
         0, filtered_hint},
        {"\"file_pattern\":\"missing-file-sentinel/*\"", 0, filtered_hint},
        {"\"label\":\"Function\",\"name_pattern\":\"^entry$\",\"fields\":[\"name\",\"file\"]", 1,
         core_hint},
        {"\"file_pattern\":\"^src/ui/\"", 0, regex_hint},
        {"\"label\":\"Function\",\"file_pattern\":\"src/(ui|app)/*\"", 0, regex_hint},
        {"\"file_pattern\":\"*.c$\"", 0, regex_hint},
    };
    enum { CASE_COUNT = sizeof(cases) / sizeof(cases[0]), FORMAT_COUNT = 2 };
    char *responses[FORMAT_COUNT][CASE_COUNT] = {{0}};
    mcp_search_cache_t cache;
    ASSERT_TRUE(mcp_search_cache_open(&cache, "cbm-search-hint1366"));
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    cbm_store_t *store = srv ? cbm_mcp_server_store(srv) : NULL;
    bool seeded = store && cbm_store_upsert_project(store, "hint1366", cache.path) == CBM_STORE_OK;
    if (seeded) {
        cbm_mcp_server_set_project(srv, "hint1366");
        cbm_node_t entry = {.project = "hint1366",
                            .label = "Function",
                            .name = "entry",
                            .qualified_name = "hint1366.src.entry",
                            .file_path = "src/entry.c",
                            .start_line = 1,
                            .end_line = 3};
        cbm_node_t target = {.project = "hint1366",
                             .label = "Method",
                             .name = "target",
                             .qualified_name = "hint1366.src.target",
                             .file_path = "src/target.c",
                             .start_line = 1,
                             .end_line = 2};
        int64_t entry_id = cbm_store_upsert_node(store, &entry);
        int64_t target_id = cbm_store_upsert_node(store, &target);
        cbm_edge_t call = {
            .project = "hint1366", .source_id = entry_id, .target_id = target_id, .type = "CALLS"};
        /* One outgoing CALLS edge and no incoming CALLS makes entry a real
         * entry point for the search filter, independently of properties. */
        seeded = entry_id > 0 && target_id > 0 && cbm_store_insert_edge(store, &call) > 0;
    }
    bool requests_fit = true;
    if (seeded) {
        for (int format = 0; format < FORMAT_COUNT; format++) {
            for (int c = 0; c < CASE_COUNT; c++) {
                char args[1024];
                int written =
                    snprintf(args, sizeof(args), "{\"project\":\"hint1366\",\"format\":\"%s\",%s}",
                             format == 0 ? "tree" : "json", cases[c].filters);
                bool fits = written > 0 && (size_t)written < sizeof(args);
                requests_fit = requests_fit && fits;
                if (fits) {
                    responses[format][c] = cbm_mcp_handle_tool(srv, "search_graph", args);
                }
            }
        }
    }
    if (srv) {
        cbm_mcp_server_free(srv);
    }
    bool cleaned = mcp_search_cache_close(&cache);
    /* Restore the caller's cache environment before any result assertion. */
    ASSERT_TRUE(seeded);
    ASSERT_TRUE(requests_fit);
    ASSERT_TRUE(cleaned);

    for (int format = 0; format < FORMAT_COUNT; format++) {
        for (int c = 0; c < CASE_COUNT; c++) {
            char *response = responses[format][c];
            ASSERT_NOT_NULL(response);
            yyjson_doc *outer = yyjson_read(response, strlen(response), 0);
            ASSERT_NOT_NULL(outer);
            yyjson_val *result = yyjson_doc_get_root(outer);
            ASSERT_TRUE(yyjson_is_obj(result));
            ASSERT_FALSE(yyjson_get_bool(yyjson_obj_get(result, "isError")));
            yyjson_val *content = yyjson_obj_get(result, "content");
            ASSERT_TRUE(yyjson_is_arr(content));
            ASSERT_EQ(yyjson_arr_size(content), 1);
            yyjson_val *item = yyjson_arr_get(content, 0);
            ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(item, "type")), "text");
            const char *inner = yyjson_get_str(yyjson_obj_get(item, "text"));
            ASSERT_NOT_NULL(inner);
            if (format == 1) {
                yyjson_doc *doc = yyjson_read(inner, strlen(inner), 0);
                ASSERT_NOT_NULL(doc);
                yyjson_val *root = yyjson_doc_get_root(doc);
                yyjson_val *total = yyjson_obj_get(root, "total");
                yyjson_val *count = yyjson_obj_get(root, "count");
                ASSERT_TRUE(yyjson_is_int(total));
                ASSERT_TRUE(yyjson_is_int(count));
                ASSERT_EQ(yyjson_get_int(total), cases[c].total);
                ASSERT_EQ(yyjson_get_int(count), cases[c].total);
                yyjson_val *groups = yyjson_obj_get(root, "groups");
                ASSERT_TRUE(yyjson_is_arr(groups));
                ASSERT_EQ(yyjson_arr_size(groups), cases[c].total);
                if (cases[c].total == 1) {
                    yyjson_val *group = yyjson_arr_get(groups, 0);
                    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(group, "qn_prefix")),
                                  "hint1366.src");
                    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(group, "file")), "src/entry.c");
                    yyjson_val *rows = yyjson_obj_get(group, "rows");
                    ASSERT_TRUE(yyjson_is_arr(rows));
                    ASSERT_EQ(yyjson_arr_size(rows), 1);
                    yyjson_val *row = yyjson_arr_get(rows, 0);
                    ASSERT_STR_EQ(yyjson_get_str(yyjson_arr_get(row, 0)), "entry");
                    ASSERT_STR_EQ(yyjson_get_str(yyjson_arr_get(row, 1)), "Function");
                }
                if (cases[c].hint) {
                    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(root, "hint")), cases[c].hint);
                } else {
                    ASSERT_NULL(yyjson_obj_get(root, "hint"));
                }
                yyjson_doc_free(doc);
            } else {
                ASSERT_NOT_NULL(strstr(inner, cases[c].total == 1 ? "total: 1\n" : "total: 0\n"));
                ASSERT_NOT_NULL(
                    strstr(inner, cases[c].total == 1 ? "returned: 1\n" : "returned: 0\n"));
                ASSERT_NOT_NULL(strstr(inner, cases[c].total == 1 ? "results: 1" : "results: 0"));
                if (cases[c].total == 1) {
                    ASSERT_NOT_NULL(strstr(inner, "entry"));
                    ASSERT_NOT_NULL(strstr(inner, "Function"));
                    ASSERT_NOT_NULL(strstr(inner, "src/entry.c"));
                }
                if (cases[c].hint) {
                    ASSERT_NOT_NULL(strstr(inner, cases[c].hint));
                } else {
                    ASSERT_NULL(strstr(inner, "hint:"));
                }
            }
            ASSERT_NULL(strstr(inner, "No nodes have this label"));
            ASSERT_NULL(strstr(inner, "check spelling"));
            ASSERT_NULL(strstr(inner, "broaden name_pattern"));
            ASSERT_NULL(strstr(inner, "missing-file-sentinel"));
            ASSERT_NULL(strstr(inner, "missing-qn-sentinel"));
            yyjson_doc_free(outer);
            free(response);
        }
    }
    PASS();
}

/* A singleton dotless QN is smaller as a direct row than as a one-entry group.
 * The adaptive tree must preserve it byte-for-byte without paying a grouping
 * rule; structured JSON retains its stable grouped machine shape. */
TEST(tool_search_graph_grouped_dotless_qn_round_trips) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);
    const char *project = "search-dotless-qn";
    const char *qualified_name = "__route__ANY__/api/adr";
    cbm_mcp_server_set_project(srv, project);
    ASSERT_EQ(cbm_store_upsert_project(store, project, "/tmp/search-dotless-qn"), CBM_STORE_OK);
    cbm_node_t route = {.project = project,
                        .label = "Route",
                        .name = "dotless_route",
                        .qualified_name = qualified_name,
                        .file_path = "src/routes.c",
                        .start_line = 7,
                        .end_line = 7};
    ASSERT_GT(cbm_store_upsert_node(store, &route), 0);

    const char *tree_args =
        "{\"project\":\"search-dotless-qn\",\"name_pattern\":\"dotless_route\"}";
    char *response = cbm_mcp_handle_tool(srv, "search_graph", tree_args);
    char *tree = extract_text_content(response);
    ASSERT_NOT_NULL(tree);
    ASSERT_NULL(strstr(tree, "group prefix"));
    ASSERT_NOT_NULL(strstr(tree, "(cols: qn label file lines in out)"));
    ASSERT_NOT_NULL(strstr(tree, "__route__ANY__/api/adr Route src/routes.c 7-7"));
    ASSERT_NULL(strstr(tree, ".__route__ANY__/api/adr"));
    free(tree);
    free(response);

    response =
        cbm_mcp_handle_tool(srv, "search_graph",
                            "{\"project\":\"search-dotless-qn\",\"name_pattern\":\"dotless_route\","
                            "\"format\":\"json\"}");
    char *json = extract_text_content(response);
    ASSERT_NOT_NULL(json);
    yyjson_doc *doc = yyjson_read(json, strlen(json), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *root = yyjson_doc_get_root(doc);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(root, "qn_rule")),
                  "qn = qn_prefix == \"\" ? name : qn_prefix + \".\" + name");
    yyjson_val *groups = yyjson_obj_get(root, "groups");
    ASSERT_NOT_NULL(groups);
    ASSERT_EQ(yyjson_arr_size(groups), 1);
    yyjson_val *group = yyjson_arr_get_first(groups);
    const char *prefix = yyjson_get_str(yyjson_obj_get(group, "qn_prefix"));
    ASSERT_NOT_NULL(prefix);
    ASSERT_STR_EQ(prefix, "");
    yyjson_val *rows = yyjson_obj_get(group, "rows");
    ASSERT_NOT_NULL(rows);
    ASSERT_EQ(yyjson_arr_size(rows), 1);
    const char *name = yyjson_get_str(yyjson_arr_get(yyjson_arr_get_first(rows), 0));
    ASSERT_NOT_NULL(name);
    char reconstructed[128];
    if (prefix[0]) {
        snprintf(reconstructed, sizeof(reconstructed), "%s.%s", prefix, name);
    } else {
        snprintf(reconstructed, sizeof(reconstructed), "%s", name);
    }
    ASSERT_STR_EQ(reconstructed, qualified_name);

    yyjson_doc_free(doc);
    free(json);
    free(response);
    cbm_mcp_server_free(srv);
    PASS();
}

static yyjson_val *trace_grouped_row_named(yyjson_val *leg, const char *name,
                                           const char **prefix_out) {
    if (prefix_out) {
        *prefix_out = NULL;
    }
    yyjson_val *groups = leg ? yyjson_obj_get(leg, "groups") : NULL;
    if (!groups || !yyjson_is_arr(groups)) {
        return NULL;
    }
    size_t group_index;
    size_t group_max;
    yyjson_val *group;
    yyjson_arr_foreach(groups, group_index, group_max, group) {
        yyjson_val *rows = yyjson_obj_get(group, "rows");
        if (!rows || !yyjson_is_arr(rows)) {
            continue;
        }
        size_t row_index;
        size_t row_max;
        yyjson_val *row;
        yyjson_arr_foreach(rows, row_index, row_max, row) {
            yyjson_val *row_name = yyjson_is_arr(row) ? yyjson_arr_get(row, 0) : NULL;
            if (!row_name || !yyjson_is_str(row_name) ||
                strcmp(yyjson_get_str(row_name), name) != 0) {
                continue;
            }
            if (prefix_out) {
                *prefix_out = yyjson_get_str(yyjson_obj_get(group, "qn_prefix"));
            }
            return row;
        }
    }
    return NULL;
}

TEST(tool_overload_presentation_issue2061) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    const char *project = "overloads";
    cbm_mcp_server_set_project(srv, project);
    ASSERT_EQ(cbm_store_upsert_project(store, project, "/tmp/overloads"), CBM_STORE_OK);
    const char *names[] = {"work", "work", "target", "onlyCallsOverloadB"};
    const char *qns[] = {"overloads.Service.work(bool flag)",
                         "overloads.Service.work(std::string name)", "overloads.Sink.target()",
                         "overloads.Caller.onlyCallsOverloadB()"};
    int64_t ids[4];
    for (int i = 0; i < 4; i++) {
        cbm_node_t node = {.project = project,
                           .label = "Method",
                           .name = names[i],
                           .qualified_name = qns[i],
                           .file_path = "src/service.cpp",
                           .start_line = i == 0 ? 5 : 10,
                           .end_line = i == 0 ? 7 : 12};
        ids[i] = cbm_store_upsert_node(store, &node);
        ASSERT_GT(ids[i], 0);
    }
    cbm_edge_t flag = {
        .project = project, .source_id = ids[0], .target_id = ids[2], .type = "CALLS"};
    cbm_edge_t name = {
        .project = project, .source_id = ids[3], .target_id = ids[1], .type = "CALLS"};
    ASSERT_GT(cbm_store_insert_edge(store, &flag), 0);
    ASSERT_GT(cbm_store_insert_edge(store, &name), 0);
    char *response = cbm_mcp_handle_tool(srv, "search_graph",
                                         "{\"project\":\"overloads\",\"name_pattern\":\"^work$\","
                                         "\"format\":\"json\"}");
    char *text = extract_text_content(response);
    ASSERT_NOT_NULL(text);
    yyjson_doc *doc = yyjson_read(text, strlen(text), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *root = yyjson_doc_get_root(doc);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(root, "total")), 2);
    const char *prefix = NULL;
    yyjson_val *row = trace_grouped_row_named(root, "work(bool flag)", &prefix);
    ASSERT_NOT_NULL(row);
    ASSERT_STR_EQ(prefix, "overloads.Service");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_arr_get(row, 2)), "5-7");
    row = trace_grouped_row_named(root, "work(std::string name)", NULL);
    ASSERT_NOT_NULL(row);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_arr_get(row, 2)), "10-12");
    yyjson_doc_free(doc);
    free(text);
    free(response);
    response = cbm_mcp_handle_tool(srv, "trace_path",
                                   "{\"project\":\"overloads\",\"function_name\":\"target\","
                                   "\"direction\":\"inbound\",\"depth\":3,\"format\":\"json\"}");
    text = extract_text_content(response);
    ASSERT_NOT_NULL(text);
    doc = yyjson_read(text, strlen(text), 0);
    ASSERT_NOT_NULL(doc);
    root = yyjson_doc_get_root(doc);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(root, "callers_total")), 1);
    row = trace_grouped_row_named(yyjson_obj_get(root, "callers"), "work(bool flag)", NULL);
    ASSERT_NOT_NULL(row);
    ASSERT_EQ(yyjson_get_int(yyjson_arr_get(row, 1)), 1);
    yyjson_doc_free(doc);
    free(text);
    free(response);
    cbm_mcp_server_free(srv);
    PASS();
}

/* callers_total/callees_total must count what the caller can enumerate: with
 * include_tests=false (default) test-file rows are hidden from the table, so
 * the totals must apply the same filter — a raw visited_count overstated the
 * set (field-eval agent read callers_total=175 against 2 visible rows and
 * distrusted the tool). */
TEST(tool_trace_totals_respect_test_filter) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "totproj";
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/tot");

    cbm_node_t tgt = {.project = proj,
                      .label = "Function",
                      .name = "tgt",
                      .qualified_name = "totproj.a.tgt",
                      .file_path = "a.c",
                      .start_line = 1,
                      .end_line = 5};
    int64_t tid = cbm_store_upsert_node(st, &tgt);
    ASSERT_GT(tid, 0);
    cbm_node_t prod = {.project = proj,
                       .label = "Function",
                       .name = "prod_caller",
                       .qualified_name = "totproj.a.prod_caller",
                       .file_path = "a.c",
                       .start_line = 10,
                       .end_line = 15};
    int64_t pid = cbm_store_upsert_node(st, &prod);
    ASSERT_GT(pid, 0);
    cbm_node_t tst = {.project = proj,
                      .label = "Function",
                      .name = "test_caller",
                      .qualified_name = "totproj.t.test_caller",
                      .file_path = "tests/test_x.c",
                      .start_line = 1,
                      .end_line = 5};
    int64_t xid = cbm_store_upsert_node(st, &tst);
    ASSERT_GT(xid, 0);
    cbm_edge_t e1 = {.project = proj, .source_id = pid, .target_id = tid, .type = "CALLS"};
    ASSERT_GT(cbm_store_insert_edge(st, &e1), 0);
    cbm_edge_t e2 = {.project = proj, .source_id = xid, .target_id = tid, .type = "CALLS"};
    ASSERT_GT(cbm_store_insert_edge(st, &e2), 0);

    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":90,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"trace_call_path\",\"arguments\":{\"project\":\"totproj\","
             "\"function_name\":\"tgt\",\"direction\":\"inbound\"}}}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    free(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "callers_total: 1")); /* test row filtered */
    free(inner);

    resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":91,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"trace_call_path\",\"arguments\":{\"project\":\"totproj\","
             "\"function_name\":\"tgt\",\"direction\":\"inbound\",\"include_tests\":true}}}");
    ASSERT_NOT_NULL(resp);
    inner = extract_text_content(resp);
    free(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "callers_total: 2")); /* both visible now */
    free(inner);
    cbm_mcp_server_free(srv);
    PASS();
}

/* Same as above, but the test-side caller lives directly under a
 * project-root tests/ directory with no test_/_test naming convention
 * (tests/repro/helper.c) rather than tests/test_x.c. is_test_file() in
 * mcp.c matched a NESTED ".../tests/..." path but not a project-root-
 * relative one, so this row leaked into results with the default
 * include_tests=false (#1294, secondary bug). */
TEST(tool_trace_totals_respect_test_filter_tests_root_subtree_issue1294) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "totproj2";
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/tot2");

    cbm_node_t tgt = {.project = proj,
                      .label = "Function",
                      .name = "tgt2",
                      .qualified_name = "totproj2.a.tgt2",
                      .file_path = "a.c",
                      .start_line = 1,
                      .end_line = 5};
    int64_t tid = cbm_store_upsert_node(st, &tgt);
    ASSERT_GT(tid, 0);
    cbm_node_t prod = {.project = proj,
                       .label = "Function",
                       .name = "prod_caller2",
                       .qualified_name = "totproj2.a.prod_caller2",
                       .file_path = "a.c",
                       .start_line = 10,
                       .end_line = 15};
    int64_t pid = cbm_store_upsert_node(st, &prod);
    ASSERT_GT(pid, 0);
    cbm_node_t tst = {.project = proj,
                      .label = "Function",
                      .name = "repro_caller",
                      .qualified_name = "totproj2.t.repro_caller",
                      .file_path = "tests/repro/helper.c",
                      .start_line = 1,
                      .end_line = 5};
    int64_t xid = cbm_store_upsert_node(st, &tst);
    ASSERT_GT(xid, 0);
    cbm_edge_t e1 = {.project = proj, .source_id = pid, .target_id = tid, .type = "CALLS"};
    ASSERT_GT(cbm_store_insert_edge(st, &e1), 0);
    cbm_edge_t e2 = {.project = proj, .source_id = xid, .target_id = tid, .type = "CALLS"};
    ASSERT_GT(cbm_store_insert_edge(st, &e2), 0);

    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":92,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"trace_call_path\",\"arguments\":{\"project\":\"totproj2\","
             "\"function_name\":\"tgt2\",\"direction\":\"inbound\"}}}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    free(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "callers_total: 1")); /* tests/repro/ row filtered by default */
    free(inner);

    resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":93,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"trace_call_path\",\"arguments\":{\"project\":\"totproj2\","
             "\"function_name\":\"tgt2\",\"direction\":\"inbound\",\"include_tests\":true}}}");
    ASSERT_NOT_NULL(resp);
    inner = extract_text_content(resp);
    free(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "callers_total: 2")); /* both visible now */
    free(inner);
    cbm_mcp_server_free(srv);
    PASS();
}

/* Context-bomb guard: get_code_snippet on a whole-file node (a Module/File
 * span) used to read the ENTIRE file into one response — a field-eval agent
 * that fell back to a Module snippet pulled ~400KB in a single call. The read
 * must clip at MCP_SNIPPET_MAX_LINES and flag source_clipped, while the exact
 * start/end range stays in the response for a targeted re-read. */
TEST(tool_get_code_snippet_clips_whole_file_node) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_snipcap_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    char proj_dir[512];
    snprintf(proj_dir, sizeof(proj_dir), "%s/project", tmp);
    cbm_mkdir(proj_dir);
    char src_path[600];
    snprintf(src_path, sizeof(src_path), "%s/big.cpp", proj_dir);
    FILE *fp = fopen(src_path, "w");
    ASSERT_NOT_NULL(fp);
    enum { BIG_LINES = 2000 };
    for (int i = 0; i < BIG_LINES; i++) {
        fprintf(fp, "line_%04d = %d  # padding to blow up an unclipped read\n", i, i);
    }
    fclose(fp);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "test-project";
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, proj_dir);

    cbm_node_t mod = {0};
    mod.project = proj;
    mod.label = "Module";
    mod.name = "big";
    mod.qualified_name = "test-project.big";
    mod.file_path = "big.cpp";
    mod.start_line = 1;
    mod.end_line = BIG_LINES;
    ASSERT_GT(cbm_store_upsert_node(st, &mod), 0);

    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":70,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"get_code_snippet\",\"arguments\":{\"project\":\"test-project\","
             "\"qualified_name\":\"test-project.big\"}}}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "source_mode: outline"));
    /* Container defaults carry the member outline, never raw whole-file source. */
    ASSERT_TRUE(strlen(inner) < 4000);
    ASSERT_NOT_NULL(strstr(inner, "end_line: 2000"));
    ASSERT_NULL(strstr(inner, "source_truncated"));
    ASSERT_NULL(strstr(inner, "next_start_line"));
    ASSERT_NULL(strstr(inner, "line_0000"));
    ASSERT_NULL(strstr(inner, "line_1999"));
    free(inner);
    free(resp);

    /* Explicit full is the compatibility/detail opt-in: without an explicit
     * token or line budget it reaches the established 500-line safety ceiling,
     * rather than inheriting auto mode's lean 2.5k-token estimate. */
    resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":72,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"get_code_snippet\",\"arguments\":{\"project\":\"test-project\","
             "\"qualified_name\":\"test-project.big\",\"source_mode\":\"full\","
             "\"format\":\"json\"}}}");
    ASSERT_NOT_NULL(resp);
    inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "line_0499"));
    ASSERT_NULL(strstr(inner, "line_0500"));
    ASSERT_NOT_NULL(strstr(inner, "\"next_start_line\":501"));
    free(inner);
    free(resp);

    resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":71,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"get_code_snippet\",\"arguments\":{\"project\":\"test-project\","
             "\"qualified_name\":\"test-project.big\",\"source_mode\":\"full\","
             "\"max_output_tokens\":10000,\"format\":\"json\"}}}");
    ASSERT_NOT_NULL(resp);
    inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"source_clipped\":true"));
    ASSERT_NOT_NULL(strstr(inner, "line_0000"));
    ASSERT_NULL(strstr(inner, "line_1999"));
    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    th_rmtree(tmp);
    PASS();
}

static int write_lines_2791(const char *dir, const char *rel, const char *prefix, int count) {
    char p[CBM_SZ_1K];
    int n = snprintf(p, sizeof(p), "%s/%s", dir, rel);
    FILE *fp = (n > 0 && (size_t)n < sizeof(p)) ? fopen(p, "wb") : NULL;
    if (!fp) {
        return -1;
    }
    for (int i = 1; i <= count; i++) {
        if (fprintf(fp, "%s_%04d\n", prefix, i) < 0) {
            fclose(fp);
            return -1;
        }
    }
    return fclose(fp) == 0 ? 0 : -1;
}

static int record_hash_2791(cbm_store_t *st, const char *proj, const char *dir, const char *rel,
                            bool match) {
    char p[CBM_SZ_1K];
    int n = snprintf(p, sizeof(p), "%s/%s", dir, rel);
    cbm_path_info_t info;
    if (n < 0 || (size_t)n >= sizeof(p) || cbm_path_info_utf8(p, &info) != 0) {
        return CBM_STORE_ERR;
    }
    FILE *fp = fopen(p, "rb");
    char *buf = fp ? malloc((size_t)info.size + 1U) : NULL;
    if (!fp || !buf) {
        if (fp) {
            fclose(fp);
        }
        free(buf);
        return CBM_STORE_ERR;
    }
    size_t len = fread(buf, 1, (size_t)info.size, fp);
    fclose(fp);
    char sha[CBM_SHA256_HEX_LEN + 1];
    cbm_sha256_hex(match ? buf : "drift", match ? len : 5U, sha);
    free(buf);
    return cbm_store_upsert_file_hash(st, proj, rel, sha, info.mtime_ns, info.size);
}

static int add_node_2791(cbm_store_t *st, const char *proj, const char *label, const char *qn,
                         const char *file, int start, int end) {
    cbm_node_t node = {.project = proj,
                       .label = label,
                       .name = file,
                       .qualified_name = qn,
                       .file_path = file,
                       .start_line = start,
                       .end_line = end};
    return cbm_store_upsert_node(st, &node) > 0 ? 0 : -1;
}

static char *snippet_json_2791(cbm_mcp_server_t *srv, const char *proj, const char *qn,
                               const char *extra, yyjson_doc **doc) {
    char args[CBM_SZ_1K];
    int n = snprintf(args, sizeof(args),
                     "{\"project\":\"%s\",\"qualified_name\":\"%s\",\"format\":\"json\"%s}", proj,
                     qn, extra ? extra : "");
    *doc = NULL;
    if (n < 0 || (size_t)n >= sizeof(args)) {
        return NULL;
    }
    char *raw = cbm_mcp_handle_tool(srv, "get_code_snippet", args);
    char *inner = raw ? extract_text_content(raw) : NULL;
    free(raw);
    if (inner) {
        *doc = yyjson_read(inner, strlen(inner), 0);
    }
    return inner;
}

/* #2791: File nodes have start_line=0, end_line=0. Measure real in-root file
 * length for File snippets, pagination, outline, drift, and containment. */
TEST(tool_get_code_snippet_file_node_uses_actual_line_count_issue2791) {
    char tmp[CBM_SZ_512], dir[CBM_SZ_512], sub[CBM_SZ_512], p[CBM_SZ_1K];
    ASSERT_TRUE(snprintf(tmp, sizeof(tmp), "%s/cbm_2791_XXXXXX", cbm_tmpdir()) < (int)sizeof(tmp));
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    ASSERT_TRUE(snprintf(dir, sizeof(dir), "%s/project", tmp) < (int)sizeof(dir) &&
                cbm_mkdir(dir) == 0);
    ASSERT_TRUE(snprintf(sub, sizeof(sub), "%s/LogoTitleView", dir) < (int)sizeof(sub) &&
                cbm_mkdir(sub) == 0);

    ASSERT_EQ(write_lines_2791(dir, "LogoTitleView/index.h", ".h", 19), 0);
    ASSERT_EQ(write_lines_2791(dir, "LogoTitleView/index.cpp", "tsx_line", 215), 0);
    ASSERT_EQ(write_lines_2791(dir, "large.cpp", "big_line", 650), 0);
    ASSERT_EQ(write_lines_2791(dir, "drifted.cpp", "DRIFT_LINE", 220), 0);
    ASSERT_EQ(write_lines_2791(tmp, "secret.txt", "OUTSIDE_SECRET", 120), 0);
    ASSERT_TRUE(snprintf(p, sizeof(p), "%s/empty.cpp", dir) < (int)sizeof(p));
    ASSERT_EQ(th_write_file(p, ""), 0);
    ASSERT_TRUE(snprintf(p, sizeof(p), "%s/no_nl.cpp", dir) < (int)sizeof(p));
    ASSERT_EQ(th_write_file(p, "const a = 1;\nconst b = 2;\nconst c = 3;"), 0);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "p2791";
    const char *full = ",\"source_mode\":\"full\"";
    cbm_mcp_server_set_project(srv, proj);
    ASSERT_EQ(cbm_store_upsert_project(st, proj, dir), CBM_STORE_OK);
    ASSERT_EQ(record_hash_2791(st, proj, dir, "LogoTitleView/index.h", true), CBM_STORE_OK);
    ASSERT_EQ(record_hash_2791(st, proj, dir, "LogoTitleView/index.cpp", true), CBM_STORE_OK);
    ASSERT_EQ(record_hash_2791(st, proj, dir, "large.cpp", true), CBM_STORE_OK);
    ASSERT_EQ(record_hash_2791(st, proj, dir, "empty.cpp", true), CBM_STORE_OK);
    ASSERT_EQ(record_hash_2791(st, proj, dir, "drifted.cpp", false), CBM_STORE_OK);

    static const struct {
        const char *label, *qn, *file;
        int start, end;
    } fixtures[] = {
        {"File", "p2791.h.__file__", "LogoTitleView/index.h", 0, 0},
        {"Module", "p2791.LogoTitleView.index", "LogoTitleView/index.h", 1, 19},
        {"File", "p2791.LogoTitleView.index.cpp.__file__", "LogoTitleView/index.cpp", 0, 0},
        {"Function", "p2791.LogoTitleView.index.tailFn", "LogoTitleView/index.cpp", 200, 202},
        {"File", "p2791.large.cpp.__file__", "large.cpp", 0, 0},
        {"File", "p2791.empty.cpp.__file__", "empty.cpp", 0, 0},
        {"File", "p2791.no_nl.cpp.__file__", "no_nl.cpp", 0, 0},
        {"File", "p2791.drifted.cpp.__file__", "drifted.cpp", 0, 0},
        {"File", "p2791.secret.__file__", "../secret.txt", 0, 0},
    };
    for (size_t i = 0; i < sizeof(fixtures) / sizeof(fixtures[0]); i++) {
        ASSERT_EQ(add_node_2791(st, proj, fixtures[i].label, fixtures[i].qn, fixtures[i].file,
                                fixtures[i].start, fixtures[i].end),
                  0);
    }

    yyjson_doc *doc = NULL;
    /* 1. 19-line File: truthful end_line=19, no truncation flags. */
    char *s = snippet_json_2791(srv, proj, "p2791.h.__file__", full, &doc);
    yyjson_val *r = doc ? yyjson_doc_get_root(doc) : NULL;
    ASSERT_NOT_NULL(r);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(r, "start_line")), 1);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(r, "end_line")), 19);
    ASSERT_NULL(yyjson_obj_get(r, "source_truncated"));
    ASSERT_NULL(yyjson_obj_get(r, "next_start_line"));
    ASSERT_TRUE(yyjson_get_bool(yyjson_obj_get(r, "content_verified")));
    ASSERT_NOT_NULL(strstr(yyjson_get_str(yyjson_obj_get(r, "source")), ".h_0019"));
    yyjson_doc_free(doc);
    free(s);

    /* 2. 215-line source File (with a same-stem header as decoy): full 1..215 & auto outline hits
     * tailFn. */
    s = snippet_json_2791(srv, proj, "p2791.LogoTitleView.index.cpp.__file__", full, &doc);
    r = doc ? yyjson_doc_get_root(doc) : NULL;
    ASSERT_NOT_NULL(r);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(r, "end_line")), 215);
    ASSERT_NULL(yyjson_obj_get(r, "source_truncated"));
    ASSERT_NOT_NULL(strstr(yyjson_get_str(yyjson_obj_get(r, "source")), "tsx_line_0215"));
    ASSERT_NULL(strstr(yyjson_get_str(yyjson_obj_get(r, "source")), ".h_"));
    yyjson_doc_free(doc);
    free(s);

    s = snippet_json_2791(srv, proj, "p2791.LogoTitleView.index.cpp.__file__", NULL, &doc);
    r = doc ? yyjson_doc_get_root(doc) : NULL;
    ASSERT_NOT_NULL(r);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(r, "source_mode")), "outline");
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(r, "end_line")), 215);
    ASSERT_NOT_NULL(strstr(s, "p2791.LogoTitleView.index.tailFn"));
    yyjson_doc_free(doc);
    free(s);

    /* 3. 650-line File: page 1 (1..500 + continuation) & page 2 (501..650, no clamp). */
    s = snippet_json_2791(srv, proj, "p2791.large.cpp.__file__", full, &doc);
    r = doc ? yyjson_doc_get_root(doc) : NULL;
    ASSERT_NOT_NULL(r);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(r, "end_line")), 500);
    ASSERT_TRUE(yyjson_get_bool(yyjson_obj_get(r, "source_truncated")));
    ASSERT_TRUE(yyjson_get_bool(yyjson_obj_get(r, "source_clipped")));
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(r, "next_start_line")), 501);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(r, "original_end_line")), 650);
    ASSERT_NOT_NULL(strstr(yyjson_get_str(yyjson_obj_get(r, "source")), "big_line_0500"));
    ASSERT_NULL(strstr(yyjson_get_str(yyjson_obj_get(r, "source")), "big_line_0501"));
    yyjson_doc_free(doc);
    free(s);

    s = snippet_json_2791(srv, proj, "p2791.large.cpp.__file__",
                          ",\"source_mode\":\"full\",\"start_line\":501,\"max_lines\":500", &doc);
    r = doc ? yyjson_doc_get_root(doc) : NULL;
    ASSERT_NOT_NULL(r);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(r, "start_line")), 501);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(r, "end_line")), 650);
    ASSERT_NULL(yyjson_obj_get(r, "source_truncated"));
    ASSERT_NULL(yyjson_obj_get(r, "next_start_line"));
    ASSERT_NOT_NULL(strstr(yyjson_get_str(yyjson_obj_get(r, "source")), "big_line_0650"));
    ASSERT_NULL(strstr(yyjson_get_str(yyjson_obj_get(r, "source")), "big_line_0001"));
    yyjson_doc_free(doc);
    free(s);

    /* 4. Empty File, untracked no-newline File, and Module/Function controls. */
    s = snippet_json_2791(srv, proj, "p2791.empty.cpp.__file__", full, &doc);
    r = doc ? yyjson_doc_get_root(doc) : NULL;
    ASSERT_NOT_NULL(r);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(r, "end_line")), 1);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(r, "source")), "(source not available)");
    yyjson_doc_free(doc);
    free(s);

    s = snippet_json_2791(srv, proj, "p2791.no_nl.cpp.__file__", full, &doc);
    r = doc ? yyjson_doc_get_root(doc) : NULL;
    ASSERT_NOT_NULL(r);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(r, "end_line")), 3);
    ASSERT_FALSE(yyjson_get_bool(yyjson_obj_get(r, "content_verified")));
    ASSERT_NOT_NULL(strstr(yyjson_get_str(yyjson_obj_get(r, "source")), "const c = 3;"));
    yyjson_doc_free(doc);
    free(s);

    s = snippet_json_2791(srv, proj, "p2791.LogoTitleView.index", full, &doc);
    r = doc ? yyjson_doc_get_root(doc) : NULL;
    ASSERT_NOT_NULL(r);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(r, "label")), "Module");
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(r, "end_line")), 19);
    yyjson_doc_free(doc);
    free(s);

    s = snippet_json_2791(srv, proj, "p2791.LogoTitleView.index.tailFn", NULL, &doc);
    r = doc ? yyjson_doc_get_root(doc) : NULL;
    ASSERT_NOT_NULL(r);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(r, "start_line")), 200);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(r, "end_line")), 202);
    yyjson_doc_free(doc);
    free(s);

    /* 5. Security & #2585: drift, and outside-root traversal. */
    s = snippet_json_2791(srv, proj, "p2791.drifted.cpp.__file__", full, &doc);
    r = doc ? yyjson_doc_get_root(doc) : NULL;
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(yyjson_get_bool(yyjson_obj_get(r, "source_drift")));
    ASSERT_TRUE(yyjson_get_bool(yyjson_obj_get(r, "content_verified")));
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(r, "source")), "(source not available)");
    ASSERT_NEQ(yyjson_get_int(yyjson_obj_get(r, "end_line")), 220);
    ASSERT_NULL(strstr(s, "DRIFT_LINE"));
    yyjson_doc_free(doc);
    free(s);

    const char *outside_qns[] = {"p2791.secret.__file__"};
    for (size_t i = 0; i < sizeof(outside_qns) / sizeof(outside_qns[0]); i++) {
        s = snippet_json_2791(srv, proj, outside_qns[i], full, &doc);
        r = doc ? yyjson_doc_get_root(doc) : NULL;
        ASSERT_NOT_NULL(r);
        ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(r, "source")), "(source not available)");
        ASSERT_NEQ(yyjson_get_int(yyjson_obj_get(r, "end_line")), 120);
        ASSERT_NULL(strstr(s, "OUTSIDE_SECRET"));
        yyjson_doc_free(doc);
        free(s);

        s = snippet_json_2791(srv, proj, outside_qns[i], ",\"source_mode\":\"outline\"", &doc);
        r = doc ? yyjson_doc_get_root(doc) : NULL;
        ASSERT_NOT_NULL(r);
        ASSERT_NEQ(yyjson_get_int(yyjson_obj_get(r, "end_line")), 120);
        yyjson_doc_free(doc);
        free(s);
    }

    cbm_mcp_server_free(srv);
    th_rmtree(tmp);
    PASS();
}

/* An indexed function is read in pages: each page names the next line and the
 * last one ends exactly at the end of the function. */
TEST(tool_get_code_snippet_pages_function_body) {
    char repo[512];
    char cache[512];
    snprintf(repo, sizeof(repo), "/tmp/cbm-mcp-paging-XXXXXX");
    snprintf(cache, sizeof(cache), "/tmp/cbm-mcp-paging-cache-XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(repo));
    ASSERT_NOT_NULL(cbm_mkdtemp(cache));
    char *saved_cache = mcp_test_env_swap("CBM_CACHE_DIR", cache);
    ASSERT_EQ(th_write_file(TH_PATH(repo, "witness.cpp"), "int witness(int x)\n"
                                                          "{\n"
                                                          "    int first_line = x;\n"
                                                          "    int second_line = first_line;\n"
                                                          "    return second_line;\n"
                                                          "}\n"
                                                          "int next_function() { return 1; }\n"),
              0);
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    char args[1024];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\",\"name\":\"paging\"}", repo);
    char *response = cbm_mcp_handle_tool(srv, "index_repository", args);
    ASSERT_NOT_NULL(response);
    ASSERT_TRUE(response_contains_json_fragment(response, "\"status\":\"indexed\""));
    free(response);

    response = cbm_mcp_handle_tool(srv, "get_code_snippet",
                                   "{\"project\":\"paging\",\"qualified_name\":\"witness\","
                                   "\"max_lines\":3,\"format\":\"json\"}");
    ASSERT_NOT_NULL(response);
    ASSERT_TRUE(response_contains_json_fragment(response, "\"original_end_line\":6"));
    ASSERT_TRUE(response_contains_json_fragment(response, "\"next_start_line\":4"));
    ASSERT_NOT_NULL(strstr(response, "int first_line"));
    ASSERT_NULL(strstr(response, "int second_line"));
    free(response);

    response = cbm_mcp_handle_tool(srv, "get_code_snippet",
                                   "{\"project\":\"paging\",\"qualified_name\":\"witness\","
                                   "\"start_line\":4,\"max_lines\":50,\"format\":\"json\"}");
    ASSERT_NOT_NULL(response);
    ASSERT_TRUE(response_contains_json_fragment(response, "\"start_line\":4"));
    ASSERT_TRUE(response_contains_json_fragment(response, "\"end_line\":6"));
    ASSERT_NOT_NULL(strstr(response, "int second_line"));
    ASSERT_NULL(strstr(response, "next_function"));
    ASSERT_NULL(strstr(response, "next_start_line"));
    free(response);

    cbm_mcp_server_free(srv);
    mcp_test_env_restore("CBM_CACHE_DIR", saved_cache);
    th_rmtree(repo);
    th_rmtree(cache);
    PASS();
}

TEST(tool_get_code_snippet_omits_over_budget_whole_line) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_snipwide_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    char src_path[512];
    snprintf(src_path, sizeof(src_path), "%s/wide.c", tmp);
    FILE *fp = fopen(src_path, "wb");
    ASSERT_NOT_NULL(fp);
    fputs("void wide(void) { /* TOKEN_NEEDLE ", fp);
    for (int i = 0; i < 40000; i++) {
        fputc('x', fp);
    }
    fputs(" */ }\n", fp);
    fclose(fp);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    const char *project = "snippet-wide";
    cbm_mcp_server_set_project(srv, project);
    ASSERT_EQ(cbm_store_upsert_project(store, project, tmp), CBM_STORE_OK);
    cbm_node_t node = {.project = project,
                       .label = "Function",
                       .name = "wide",
                       .qualified_name = "snippet-wide.wide",
                       .file_path = "wide.c",
                       .start_line = 1,
                       .end_line = 1};
    ASSERT_GT(cbm_store_upsert_node(store, &node), 0);

    char *response = cbm_mcp_handle_tool(
        srv, "get_code_snippet",
        "{\"project\":\"snippet-wide\",\"qualified_name\":\"snippet-wide.wide\","
        "\"format\":\"json\"}");
    char *inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    ASSERT_TRUE(strlen(inner) <= 2500U * 4U);
    ASSERT_NOT_NULL(strstr(inner, "\"source_omitted\":true"));
    ASSERT_NOT_NULL(strstr(inner, "\"truncation_reason\":\"output_budget\""));
    ASSERT_NOT_NULL(strstr(inner, "\"qualified_name\":\"snippet-wide.wide\""));
    ASSERT_NOT_NULL(strstr(inner, "wide.c"));
    ASSERT_NOT_NULL(strstr(inner, "\"start_line\":1"));
    ASSERT_NOT_NULL(strstr(inner, "\"end_line\":1"));
    ASSERT_NOT_NULL(strstr(inner, "\"original_end_line\":1"));
    ASSERT_NOT_NULL(strstr(inner, "\"source_lines_returned\":0"));
    ASSERT_NOT_NULL(strstr(inner, "\"continuation_requires_higher_budget\":true"));
    ASSERT_NOT_NULL(strstr(inner, "raise max_output_tokens"));
    ASSERT_NULL(strstr(inner, "next_start_line"));
    ASSERT_NULL(strstr(inner, "cursor"));
    ASSERT_NULL(strstr(inner, "TOKEN_NEEDLE"));
    free(inner);
    free(response);

    response = cbm_mcp_handle_tool(
        srv, "get_code_snippet",
        "{\"project\":\"snippet-wide\",\"qualified_name\":\"snippet-wide.wide\"}");
    inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "source_omitted: true"));
    ASSERT_NOT_NULL(strstr(inner, "qualified_name: snippet-wide.wide"));
    ASSERT_NOT_NULL(strstr(inner, "wide.c"));
    ASSERT_NOT_NULL(strstr(inner, "start_line: 1"));
    ASSERT_NOT_NULL(strstr(inner, "end_line: 1"));
    ASSERT_NOT_NULL(strstr(inner, "original_end_line: 1"));
    ASSERT_NOT_NULL(strstr(inner, "source_lines_returned: 0"));
    ASSERT_NOT_NULL(strstr(inner, "continuation_requires_higher_budget: true"));
    ASSERT_NOT_NULL(strstr(inner, "raise max_output_tokens"));
    ASSERT_NULL(strstr(inner, "next_start_line"));
    ASSERT_NULL(strstr(inner, "cursor"));
    ASSERT_NULL(strstr(inner, "TOKEN_NEEDLE"));
    free(inner);
    free(response);

    response = cbm_mcp_handle_tool(
        srv, "get_code_snippet",
        "{\"project\":\"snippet-wide\",\"qualified_name\":\"snippet-wide.wide\","
        "\"max_output_tokens\":20000,\"format\":\"json\"}");
    inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    yyjson_doc *doc = yyjson_read(inner, strlen(inner), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *root = yyjson_doc_get_root(doc);
    const char *full_source = yyjson_get_str(yyjson_obj_get(root, "source"));
    ASSERT_NOT_NULL(full_source);
    ASSERT_EQ(strlen(full_source),
              strlen("void wide(void) { /* TOKEN_NEEDLE ") + 40000U + strlen(" */ }\n"));
    ASSERT_NOT_NULL(strstr(full_source, "TOKEN_NEEDLE"));
    ASSERT_STR_EQ(full_source + strlen(full_source) - strlen(" */ }\n"), " */ }\n");
    ASSERT_NULL(yyjson_obj_get(root, "source_omitted"));
    ASSERT_NULL(yyjson_obj_get(root, "continuation_requires_higher_budget"));
    yyjson_doc_free(doc);

    free(inner);
    free(response);
    cbm_mcp_server_free(srv);
    cbm_unlink(src_path);
    cbm_rmdir(tmp);
    PASS();
}

TEST(tool_get_code_snippet_pages_outline_rows_to_exact_budget) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm_snipoutline_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(tmp));
    char src_path[512];
    snprintf(src_path, sizeof(src_path), "%s/module.cpp", tmp);
    FILE *fp = fopen(src_path, "wb");
    ASSERT_NOT_NULL(fp);
    for (int i = 0; i < 400; i++) {
        fprintf(fp, "# line %d\n", i + 1);
    }
    fclose(fp);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    const char *project = "snippet-outline";
    cbm_mcp_server_set_project(srv, project);
    ASSERT_EQ(cbm_store_upsert_project(store, project, tmp), CBM_STORE_OK);
    cbm_node_t module = {.project = project,
                         .label = "Module",
                         .name = "module",
                         .qualified_name = "snippet-outline.very.long.package.module",
                         .file_path = "module.cpp",
                         .start_line = 1,
                         .end_line = 400};
    ASSERT_GT(cbm_store_upsert_node(store, &module), 0);
    for (int i = 0; i < 80; i++) {
        char name[64];
        char qn[512];
        snprintf(name, sizeof(name), "member_%02d", i);
        snprintf(qn, sizeof(qn),
                 "snippet-outline.very.long.package.module.subsystem.component.member_%02d", i);
        cbm_node_t member = {.project = project,
                             .label = "Function",
                             .name = name,
                             .qualified_name = qn,
                             .file_path = "module.cpp",
                             .start_line = i * 4 + 2,
                             .end_line = i * 4 + 4};
        ASSERT_GT(cbm_store_upsert_node(store, &member), 0);
    }

    char *response =
        cbm_mcp_handle_tool(srv, "get_code_snippet",
                            "{\"project\":\"snippet-outline\","
                            "\"qualified_name\":\"snippet-outline.very.long.package.module\","
                            "\"max_output_tokens\":128,\"format\":\"json\"}");
    char *inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    ASSERT_TRUE(strlen(inner) <= 128U * 4U);
    ASSERT_NOT_NULL(strstr(inner, "snippet-outline.very.long.package.module"));
    ASSERT_NOT_NULL(strstr(inner, "\"source_mode\":\"outline\""));
    ASSERT_NOT_NULL(strstr(inner, "\"members_has_more\":true"));
    ASSERT_NOT_NULL(strstr(inner, "\"next_member_offset\":"));
    ASSERT_NOT_NULL(strstr(inner, "\"truncation_reason\":\"output_budget\""));

    free(inner);
    free(response);
    cbm_mcp_server_free(srv);
    cbm_unlink(src_path);
    cbm_rmdir(tmp);
    PASS();
}

/* EVERY tool, not just the one that was reported.
 *
 * The duplication was invisible per-tool: each result looked reasonable on its
 * own, and only measuring the wire showed half of it was redundant. A guard
 * pinned to one tool would not catch it in whatever tool is added next. So this enumerates the tool
 * table itself — a new tool is covered the moment it is registered, with no test edit.
 *
 * The invariant, tightened by #1522: for a NON-error result whose payload is
 * not a JSON object, the envelope must carry NO structuredContent key — not the
 * payload a second time (#1375's duplication), and not an empty object either
 * (#1488's replacement, which spec-compliant clients rendered as the entire
 * result: "{}"). Object payloads keep their parsed structuredContent; errors
 * keep structuredContent.error — bounded, small, and the only machine-readable
 * form of a failure a client gets. */
TEST(mcp_every_tool_result_is_duplication_free) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    int tools = cbm_mcp_tool_count();
    ASSERT_TRUE(tools > 0); /* an empty table would assert nothing at all */
    int checked = 0;

    for (int i = 0; i < tools; i++) {
        const char *name = cbm_mcp_tool_name(i);
        ASSERT_NOT_NULL(name);
        /* Minimal args: most tools error out, which is fine — an error envelope
         * is still an envelope, and the property must hold for it too. */
        char *envelope = cbm_mcp_handle_tool(srv, name, "{\"project\":\"test-project\"}");
        if (!envelope) {
            continue;
        }
        yyjson_doc *doc = yyjson_read(envelope, strlen(envelope), 0);
        ASSERT_NOT_NULL(doc);
        yyjson_val *root = yyjson_doc_get_root(doc);
        yyjson_val *content = yyjson_obj_get(root, "content");
        yyjson_val *first = content ? yyjson_arr_get(content, 0) : NULL;
        yyjson_val *text_val = first ? yyjson_obj_get(first, "text") : NULL;
        const char *text = text_val ? yyjson_get_str(text_val) : NULL;
        yyjson_val *structured = yyjson_obj_get(root, "structuredContent");

        yyjson_val *is_error = yyjson_obj_get(root, "isError");
        bool errored = is_error && yyjson_is_true(is_error);

        if (errored) {
            /* Errors keep machine-readable structure: either the wrapped
             * {"error": <text>} form, or — when the error payload is itself a
             * JSON object — that object parsed. Non-empty either way; an empty
             * object is the #1522 lie in error clothing. */
            ASSERT_NOT_NULL(structured);
            ASSERT_TRUE(yyjson_is_obj(structured));
            ASSERT_TRUE(yyjson_obj_size(structured) > 0);
        } else if (text && text[0]) {
            yyjson_doc *as_json = yyjson_read(text, strlen(text), 0);
            bool payload_is_object = as_json && yyjson_is_obj(yyjson_doc_get_root(as_json));
            if (as_json) {
                yyjson_doc_free(as_json);
            }
            if (payload_is_object) {
                /* JSON-object payloads: structuredContent is the PARSED form —
                 * the spec's structured+serialized pattern, not waste. It must
                 * be present and non-empty (an empty object beside a non-empty
                 * payload is exactly the #1522 lie). */
                ASSERT_NOT_NULL(structured);
                ASSERT_TRUE(yyjson_is_obj(structured));
                ASSERT_TRUE(yyjson_obj_size(structured) > 0);
            } else {
                /* Text-shaped payloads (tree/TOON): NO structuredContent key.
                 * {} rendered as the whole result in schema-honoring clients
                 * (#1522); {"text": payload} doubled the wire cost (#1375). */
                ASSERT_NULL(structured);
                checked++;
            }
        }
        yyjson_doc_free(doc);
        free(envelope);
    }

    /* If no tool produced a non-JSON payload, this test proved nothing — fail
     * rather than report a green that was never exercised. */
    ASSERT_TRUE(checked > 0);
    cbm_mcp_server_free(srv);
    th_rmtree(tmp);
    PASS();
}

TEST(tool_search_graph_includes_node_properties) {
    /* Node properties are OPT-IN columns in the default TOON output: the
     * default row is qn/label/file/lines/degrees only, `fields` adds the
     * requested property columns, and format:"json" restores the legacy
     * verbose objects with the full property blob. The setup_snippet_server
     * inserts HandleRequest with a signature/return_type/is_exported blob. */
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    /* Default TOON: compact table, no property spill. */
    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":42,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_graph\","
             "\"arguments\":{\"project\":\"test-project\",\"label\":\"Function\","
             "\"name_pattern\":\"HandleRequest\",\"limit\":5}}}");
    ASSERT_NOT_NULL(resp);
    /* TOON is not a JSON object, so the envelope has no structuredContent at
     * all: {} was rendered as the entire result by schema-honoring clients
     * (#1522), and {"text": ...} doubled the wire cost (#1375). The payload
     * travels once, in content. */
    ASSERT_NULL(strstr(resp, "\"structuredContent\""));
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "results:")); /* TOON table header */
    ASSERT_NOT_NULL(strstr(inner, "(cols: qn label file lines in out)"));
    ASSERT_NOT_NULL(strstr(inner, "HandleRequest"));
    ASSERT_NULL(strstr(inner, "Error HandleRequest")); /* signature not spilled */
    ASSERT_NULL(strstr(inner, "is_exported"));
    free(inner);
    free(resp);

    /* fields:["signature"] adds the column + values. */
    resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":43,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_graph\","
             "\"arguments\":{\"project\":\"test-project\",\"label\":\"Function\","
             "\"name_pattern\":\"HandleRequest\",\"fields\":[\"signature\"],\"limit\":5}}}");
    ASSERT_NOT_NULL(resp);
    inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "(rows: name label lines in out signature;"));
    /* values with spaces are QUOTED so column positions survive */
    ASSERT_NOT_NULL(strstr(inner, "\"Error HandleRequest()\""));
    ASSERT_NOT_NULL(strstr(inner, "Error HandleRequest"));
    free(inner);
    free(resp);

    /* List-valued fields are compact JSON in text output, rather than an
     * empty placeholder. */
    resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":431,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_graph\","
             "\"arguments\":{\"project\":\"test-project\",\"label\":\"Function\","
             "\"name_pattern\":\"HandleRequest\",\"fields\":[\"base_classes\"],"
             "\"limit\":5}}}");
    ASSERT_NOT_NULL(resp);
    inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "base_classes"));
    ASSERT_NOT_NULL(strstr(inner, "HandlerBase"));
    ASSERT_NOT_NULL(strstr(inner, "Audited"));
    free(inner);
    free(resp);

    /* format:"json" = json-stringified tree: same grouped model, column-
     * ordered row arrays — never per-row key envelopes or property blobs.
     * fields adds columns there too and preserves compound JSON types. */
    resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":44,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_graph\","
             "\"arguments\":{\"project\":\"test-project\",\"label\":\"Function\","
             "\"name_pattern\":\"HandleRequest\",\"format\":\"json\","
             "\"fields\":[\"signature\",\"base_classes\"],\"limit\":5}}}");
    ASSERT_NOT_NULL(resp);
    inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"qn_prefix\"")); /* grouped tree model */
    ASSERT_NOT_NULL(strstr(inner, "\"cols\""));
    ASSERT_NOT_NULL(strstr(inner, "\"rows\""));
    ASSERT_NOT_NULL(strstr(inner, "\"signature\""));       /* requested column */
    ASSERT_NOT_NULL(strstr(inner, "Error HandleRequest")); /* its value */
    ASSERT_NOT_NULL(strstr(inner, "\"base_classes\""));
    ASSERT_NOT_NULL(strstr(inner, "[\"HandlerBase\",\"Audited\"]"));
    ASSERT_NULL(strstr(inner, "is_exported")); /* blob never spills */
    free(inner);
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(tool_index_status_keeps_authoritative_ignored_total_when_rows_are_sampled) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);

    cbm_coverage_row_t row = {.rel_path = "generated/ignored-0000.cpp",
                              .kind = "not_indexed_file",
                              .detail = "gitignore"};
    cbm_project_t project = {0};
    ASSERT_EQ(cbm_store_get_project(store, "test-project", &project), CBM_STORE_OK);
    ASSERT_NOT_NULL(project.indexed_at);
    cbm_coverage_meta_t meta = {.generation = project.indexed_at,
                                .index_mode = "fast",
                                .recorded_at = "2026-08-12T00:00:00Z",
                                .recording_status = "truncated",
                                .ignored_files_stored = 1,
                                .ignored_files_total = 2500,
                                .coverage_version = 1,
                                .hash_records_complete = true};
    ASSERT_EQ(cbm_store_coverage_replace_ex(store, "test-project", &row, 1, &meta), CBM_STORE_OK);

    char *response = cbm_mcp_handle_tool(srv, "index_status",
                                         "{\"project\":\"test-project\",\"format\":\"json\"}");
    char *inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    yyjson_doc *doc = yyjson_read(inner, strlen(inner), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *not_indexed = yyjson_obj_get(yyjson_doc_get_root(doc), "not_indexed");
    ASSERT_NOT_NULL(not_indexed);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(not_indexed, "files_count")), 2500);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(not_indexed, "files_omitted")), 2500);
    ASSERT_TRUE(yyjson_get_bool(yyjson_obj_get(not_indexed, "truncated")));
    ASSERT_EQ(yyjson_arr_size(yyjson_obj_get(not_indexed, "files")), 0);
    yyjson_doc_free(doc);
    free(inner);
    free(response);

    response = cbm_mcp_handle_tool(
        srv, "index_status",
        "{\"project\":\"test-project\",\"diagnostics\":\"full\",\"format\":\"json\"}");
    inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    doc = yyjson_read(inner, strlen(inner), 0);
    ASSERT_NOT_NULL(doc);
    not_indexed = yyjson_obj_get(yyjson_doc_get_root(doc), "not_indexed");
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(not_indexed, "files_count")), 2500);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(not_indexed, "files_omitted")), 2499);
    ASSERT_EQ(yyjson_arr_size(yyjson_obj_get(not_indexed, "files")), 1);
    ASSERT_NOT_NULL(strstr(inner, "generated/ignored-0000.cpp"));
    yyjson_doc_free(doc);
    free(inner);
    free(response);

    /* A total from another index generation is diagnostic history, not the
     * exact count for the current graph. Keep the recorded row count and mark
     * its relation unknown instead of presenting stale metadata as truth. */
    meta.generation = "stale-generation";
    meta.ignored_files_total = 4000;
    ASSERT_EQ(cbm_store_coverage_replace_ex(store, "test-project", &row, 1, &meta), CBM_STORE_OK);
    response = cbm_mcp_handle_tool(srv, "index_status",
                                   "{\"project\":\"test-project\",\"format\":\"json\"}");
    inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    doc = yyjson_read(inner, strlen(inner), 0);
    ASSERT_NOT_NULL(doc);
    not_indexed = yyjson_obj_get(yyjson_doc_get_root(doc), "not_indexed");
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(not_indexed, "files_count")), 1);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(not_indexed, "files_count_relation")), "gte");
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(not_indexed, "files_omitted")), 1);
    yyjson_doc_free(doc);
    free(inner);
    free(response);

    cbm_project_free_fields(&project);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* #2012: a COUNT(*) that cannot be read must not be reported as an empty
 * project. The store now returns CBM_STORE_ERR for a failed step, and
 * index_status has to say the read failed rather than answering "empty" with
 * a bare -1 as the count. Dropping the tables after the first call makes the
 * step (not the prepare) fail deterministically, because the statements are
 * cached by then. */
TEST(tool_index_status_reports_an_unreadable_count_as_an_error) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);

    /* First call: a healthy project, and it caches the count statements. */
    char *response = cbm_mcp_handle_tool(srv, "index_status",
                                         "{\"project\":\"test-project\",\"format\":\"json\"}");
    char *inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    yyjson_doc *doc = yyjson_read(inner, strlen(inner), 0);
    ASSERT_NOT_NULL(doc);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(doc), "status")), "ready");
    yyjson_doc_free(doc);
    free(inner);
    free(response);

    ASSERT_EQ(cbm_store_exec(store, "DROP TABLE nodes;"), 0);
    ASSERT_EQ(cbm_store_exec(store, "DROP TABLE edges;"), 0);

    response = cbm_mcp_handle_tool(srv, "index_status",
                                   "{\"project\":\"test-project\",\"format\":\"json\"}");
    inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    doc = yyjson_read(inner, strlen(inner), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *root = yyjson_doc_get_root(doc);

    /* Not "empty": that is the false all-clear the issue is about. */
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(root, "status")), "error");

    /* A failed read is not a count, so no negative number reaches the caller. */
    ASSERT_TRUE(yyjson_get_int(yyjson_obj_get(root, "nodes")) >= 0);
    ASSERT_TRUE(yyjson_get_int(yyjson_obj_get(root, "edges")) >= 0);

    /* The hint names the unreadable table instead of telling the user to
     * re-index an "empty" project. */
    const char *hint = yyjson_get_str(yyjson_obj_get(root, "hint"));
    ASSERT_NOT_NULL(hint);
    ASSERT_TRUE(strstr(hint, "could not be read") != NULL);
    ASSERT_TRUE(strstr(hint, "Project is empty") == NULL);

    yyjson_doc_free(doc);
    free(inner);
    free(response);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(tool_output_byte_budgets) {
    /* GUARD: absolute byte ceilings on default tool outputs. Re-bloat (e.g.
     * a property blob sneaking back into row emission — the fp field alone
     * is ~450B/hit) blows these ceilings immediately. The numbers are
     * generous vs the measured compact outputs (search hit rows ≈ 90B) but
     * far below the legacy verbose sizes (≈1.5KB/hit). */
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    /* search_graph: 1-hit search must stay under 600B. */
    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":46,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_graph\","
             "\"arguments\":{\"project\":\"test-project\",\"label\":\"Function\","
             "\"name_pattern\":\"HandleRequest\",\"limit\":5}}}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "HandleRequest")); /* non-vacuous: hit present */
    ASSERT_LT((int)strlen(inner), 600);
    free(inner);
    free(resp);

    /* trace_path: single-hop trace on the fixture must stay under 800B. */
    resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":47,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"trace_call_path\","
             "\"arguments\":{\"project\":\"test-project\",\"function_name\":\"HandleRequest\","
             "\"direction\":\"both\",\"depth\":2}}}");
    ASSERT_NOT_NULL(resp);
    inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "callees:"));
    ASSERT_LT((int)strlen(inner), 800);
    free(inner);
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(tool_index_status_is_lean_by_default) {
    /* index_status answers lean by default: no git context block unless
     * verbose:true (the worktree path variants only matter when debugging where
     * an index lives), and coverage counts without the paths. */
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(st);

    ASSERT_EQ(cbm_store_upsert_file_hash(st, "test-project", "src/lean-default-partial.c",
                                         "fixture", 1, 1),
              CBM_STORE_OK);
    cbm_coverage_row_t coverage = {
        .rel_path = "src/lean-default-partial.c", .kind = "parse_partial", .detail = "7-9"};
    ASSERT_EQ(cbm_store_coverage_replace(st, "test-project", &coverage, 1), CBM_STORE_OK);

    /* index_status: no git block by default... */
    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":49,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"index_status\","
                                   "\"arguments\":{\"project\":\"test-project\","
                                   "\"format\":\"json\"}}}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"status\":"));
    ASSERT_NOT_NULL(strstr(inner, "\"indexed_at\":"));
    ASSERT_NULL(strstr(inner, "\"git\":"));
    ASSERT_NOT_NULL(strstr(inner, "\"parse_partial\":"));
    ASSERT_NOT_NULL(strstr(inner, "\"count\":1"));
    ASSERT_NOT_NULL(strstr(inner, "\"truncated\":true"));
    ASSERT_NULL(strstr(inner, "src/lean-default-partial.c"));
    free(inner);
    free(resp);

    /* Coverage identities are diagnostic detail: full restores the exact
     * persisted path without changing the counts-only default. */
    resp = cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":501,\"method\":\"tools/call\","
                                      "\"params\":{\"name\":\"index_status\","
                                      "\"arguments\":{\"project\":\"test-project\","
                                      "\"diagnostics\":\"full\",\"format\":\"json\"}}}");
    ASSERT_NOT_NULL(resp);
    inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "src/lean-default-partial.c"));
    ASSERT_NOT_NULL(strstr(inner, "\"count\":1"));
    free(inner);
    free(resp);

    /* ...and present with verbose:true. */
    resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":50,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"index_status\","
                                   "\"arguments\":{\"project\":\"test-project\",\"verbose\":true,"
                                   "\"format\":\"json\"}}}");
    ASSERT_NOT_NULL(resp);
    inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"git\""));
    free(inner);
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* ── Tool-output regression suite (gating) ──────────────────────────
 * Context-explosion detector: flags the measured smells that re-introduce
 * token bloat into default outputs, independent of any specific tool:
 *   1. repeated-key JSON envelopes — the same key emitted per row instead of
 *      a header-once table;
 *   2. embedded prose notes/hints beyond one line (~220 chars) — long prose
 *      belongs in tool descriptions or docs, not repeated per response.
 * Returns NULL when clean, else a static description of the violation. */
static const char *output_explosion_smell(const char *inner) {
    static const char *row_keys[] = {
        "\"name\":", "\"label\":", "\"file\":", "\"path\":", "\"qualified_name\":", "\"qn\":"};
    for (size_t k = 0; k < sizeof(row_keys) / sizeof(row_keys[0]); k++) {
        int n = 0;
        for (const char *p = strstr(inner, row_keys[k]); p && n <= 32;
             p = strstr(p + 1, row_keys[k])) {
            n++;
        }
        if (n > 32) {
            return "repeated-key envelope (>32x same JSON key) — emit a header-once table";
        }
    }
    for (const char *p = strstr(inner, "\"note\":\""); p; p = strstr(p + 1, "\"note\":\"")) {
        const char *end = strchr(p + 9, '"');
        while (end && end[-1] == '\\') {
            end = strchr(end + 1, '"');
        }
        if (end && end - (p + 9) > 220) {
            return "embedded note exceeds one line (~220 chars)";
        }
    }
    return NULL;
}

/* Run one tool call on the fixture server, apply the explosion detector and
 * an absolute byte ceiling, and require a marker of real content so trimming
 * can never hollow the response out either. */
static const char *check_tool_output(cbm_mcp_server_t *srv, const char *req, int ceiling,
                                     const char *floor_marker) {
    char *resp = cbm_mcp_server_handle(srv, req);
    if (!resp) {
        return "no response";
    }
    char *inner = extract_text_content(resp);
    free(resp);
    if (!inner) {
        return "no text content";
    }
    static char why[256];
    const char *smell = output_explosion_smell(inner);
    if (smell) {
        snprintf(why, sizeof(why), "%s", smell);
        free(inner);
        return why;
    }
    if ((int)strlen(inner) >= ceiling) {
        snprintf(why, sizeof(why), "output %d B >= ceiling %d B", (int)strlen(inner), ceiling);
        free(inner);
        return why;
    }
    if (floor_marker && !strstr(inner, floor_marker)) {
        snprintf(why, sizeof(why), "expected marker missing: %s", floor_marker);
        free(inner);
        return why;
    }
    free(inner);
    return NULL;
}

TEST(tool_output_regression_gate) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    struct {
        const char *req;
        int ceiling;
        const char *floor;
    } cases[] = {
        {"{\"jsonrpc\":\"2.0\",\"id\":70,\"method\":\"tools/call\",\"params\":{"
         "\"name\":\"search_graph\",\"arguments\":{\"project\":\"test-project\","
         "\"name_pattern\":\".*\",\"limit\":50}}}",
         6000, "results:"},
        {"{\"jsonrpc\":\"2.0\",\"id\":72,\"method\":\"tools/call\",\"params\":{"
         "\"name\":\"index_status\",\"arguments\":{\"project\":\"test-project\"}}}",
         2500, "status:"},
        {"{\"jsonrpc\":\"2.0\",\"id\":73,\"method\":\"tools/call\",\"params\":{"
         "\"name\":\"trace_call_path\",\"arguments\":{\"project\":\"test-project\","
         "\"function_name\":\"HandleRequest\",\"direction\":\"both\"}}}",
         1500, "callees:"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const char *why = check_tool_output(srv, cases[i].req, cases[i].ceiling, cases[i].floor);
        if (why) {
            char msg[320];
            snprintf(msg, sizeof(msg), "case %d: %s", (int)i, why);
            FAIL(msg);
        }
    }

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(tool_search_graph_query_honors_file_pattern_issue552) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(st);

    const char *proj = "issue-552";
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/issue-552");

    cbm_node_t lib_status = {0};
    lib_status.project = proj;
    lib_status.label = "Function";
    lib_status.name = "status";
    lib_status.qualified_name = "issue-552.src.lib.status";
    lib_status.file_path = "src/lib/status.c";
    lib_status.start_line = 1;
    lib_status.end_line = 3;
    ASSERT_GT(cbm_store_upsert_node(st, &lib_status), 0);

    cbm_node_t component_status = {0};
    component_status.project = proj;
    component_status.label = "Function";
    component_status.name = "status";
    component_status.qualified_name = "issue-552.src.components.status";
    component_status.file_path = "src/components/status.c";
    component_status.start_line = 1;
    component_status.end_line = 3;
    ASSERT_GT(cbm_store_upsert_node(st, &component_status), 0);

    cbm_store_exec(st, "INSERT INTO nodes_fts(nodes_fts) VALUES('delete-all');");
    ASSERT_EQ(cbm_store_exec(st,
                             "INSERT INTO nodes_fts(rowid, name, qualified_name, label, "
                             "file_path) "
                             "SELECT id, cbm_camel_split(name), qualified_name, label, file_path "
                             "FROM nodes;"),
              CBM_STORE_OK);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":552,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"search_graph\","
                                   "\"arguments\":{\"project\":\"issue-552\",\"query\":\"status\","
                                   "\"file_pattern\":\"src/lib/*\",\"limit\":10}}}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "search_mode: bm25"));
    ASSERT_NOT_NULL(strstr(inner, "src/lib/status.c"));
    ASSERT_NULL(strstr(inner, "src/components/status.c"));

    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_search_graph_bm25_reports_candidate_saturation) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);
    const char *project = "bm25-saturation";
    cbm_mcp_server_set_project(srv, project);
    ASSERT_EQ(cbm_store_upsert_project(store, project, "/tmp/bm25-saturation"), CBM_STORE_OK);

    for (int i = 0; i < 2001; i++) {
        char qn[64];
        snprintf(qn, sizeof(qn), "bm25-saturation.fn_%04d", i);
        cbm_node_t node = {.project = project,
                           .label = "Function",
                           .name = "saturationneedle",
                           .qualified_name = qn,
                           .file_path = "many.c",
                           .start_line = i + 1,
                           .end_line = i + 1};
        ASSERT_GT(cbm_store_upsert_node(store, &node), 0);
    }
    ASSERT_EQ(cbm_store_exec(store, "INSERT INTO nodes_fts(nodes_fts) VALUES('delete-all');"),
              CBM_STORE_OK);
    ASSERT_EQ(cbm_store_exec(store, "INSERT INTO nodes_fts(rowid, name, qualified_name, label, "
                                    "file_path) SELECT id, cbm_camel_split(name), qualified_name, "
                                    "label, file_path FROM nodes;"),
              CBM_STORE_OK);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":553,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"search_graph\",\"arguments\":{"
                                   "\"project\":\"bm25-saturation\",\"query\":\"saturationneedle\","
                                   "\"limit\":10,\"format\":\"json\"}}}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"total\":2000"));
    ASSERT_NOT_NULL(strstr(inner, "\"total_relation\":\"gte\""));
    ASSERT_NOT_NULL(strstr(inner, "\"candidate_window_saturated\":true"));
    ASSERT_NOT_NULL(strstr(inner, "\"truncated\":true"));
    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    PASS();
}

/* Shared fixture for the two BM25 findability probes (measured on two
 * large repositories): a Class named exactly like the query,
 * that class's own Methods, and test Methods whose long names repeat the
 * query token — the shapes that outranked the class and hid it entirely. */
static void bm25_findability_fixture(cbm_store_t *store, const char *project) {
    cbm_store_upsert_project(store, project, "/tmp/bm25-findability");
    struct {
        const char *label, *name, *qn, *file;
    } rows[] = {
        {"Class", "Table", "bm25-find.core.Table.Table", "core/Table.cpp"},
        {"Method", "unquoted", "bm25-find.core.Table.Table.unquoted", "core/Table.cpp"},
        {"Method", "describe", "bm25-find.core.Table.Table.describe", "core/Table.cpp"},
        {"Method", "table references table with same name in other database",
         "bm25-find.tests.SchemaTests.table_references_table_with_same_name", "tests/Schema.cpp"},
        {"Method", "table references table with same name in mysql",
         "bm25-find.tests.SchemaTests.table_references_table_with_same_name_mysql",
         "tests/Schema.cpp"},
        {"Function", "get_object_or_404", "bm25-find.shortcuts.get_object_or_404", "shortcuts.cpp"},
        {"Method", "test_get_object_or_404",
         "bm25-find.tests.GetObjectOr404Tests.test_get_object_or_404", "tests/tests.cpp"},
        {"Method", "test_get_object_or_404_queryset_attribute_error",
         "bm25-find.tests.GetObjectOr404Tests.test_get_object_or_404_queryset_attribute_error",
         "tests/tests.cpp"},
        {"Method", "test_get_object_or_404_bad_class",
         "bm25-find.tests.GetListObjectOr404Test.test_get_object_or_404_bad_class",
         "tests/async.cpp"},
    };
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        cbm_node_t node = {.project = project,
                           .label = rows[i].label,
                           .name = rows[i].name,
                           .qualified_name = rows[i].qn,
                           .file_path = rows[i].file,
                           .start_line = (int)i + 1,
                           .end_line = (int)i + 2};
        cbm_store_upsert_node(store, &node);
    }
    cbm_store_exec(store, "INSERT INTO nodes_fts(nodes_fts) VALUES('delete-all');");
    cbm_store_exec(store, "INSERT INTO nodes_fts(rowid, name, qualified_name, label, "
                          "file_path) SELECT id, cbm_camel_split(name), qualified_name, "
                          "label, file_path FROM nodes;");
}

/* The label filter must apply in query (BM25) mode exactly as in structural
 * mode: `query=Table label=Class` returns the class, and no Method. */
TEST(tool_search_graph_bm25_applies_label_filter) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);
    const char *project = "bm25-find";
    cbm_mcp_server_set_project(srv, project);
    bm25_findability_fixture(store, project);

    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":554,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_graph\",\"arguments\":{"
             "\"project\":\"bm25-find\",\"query\":\"Table\",\"label\":\"Class\","
             "\"limit\":5,\"format\":\"json\"}}}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"bm25-find.core.Table.Table\",\"Class\""));
    ASSERT_NULL(strstr(inner, "\"Method\""));
    /* The reported total describes the filtered rows, not the unfiltered window. */
    ASSERT_NOT_NULL(strstr(inner, "\"total\":1"));
    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    PASS();
}

/* #2386: the label filter must choose the BM25 candidate window, not trim it
 * afterwards. 2001 Functions fill the window ahead of 3 Classes that rank
 * strictly lower (longer file_path), so a post-window filter returns 0 Classes
 * while reporting a saturated window. */
static char *bm25_label_window_search(cbm_mcp_server_t *srv, const char *label_json) {
    char req[512];
    snprintf(req, sizeof(req),
             "{\"jsonrpc\":\"2.0\",\"id\":2386,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_graph\",\"arguments\":{"
             "\"project\":\"bm25-label-window\",\"query\":\"windowneedle\","
             "\"label\":%s,\"limit\":10,\"format\":\"json\"}}}",
             label_json);
    char *resp = cbm_mcp_server_handle(srv, req);
    char *inner = resp ? extract_text_content(resp) : NULL;
    free(resp);
    return inner;
}

TEST(tool_search_graph_bm25_label_filter_selects_candidate_window) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);
    const char *project = "bm25-label-window";
    cbm_mcp_server_set_project(srv, project);
    ASSERT_EQ(cbm_store_upsert_project(store, project, "/tmp/bm25-label-window"), CBM_STORE_OK);

    for (int i = 0; i < 2001; i++) {
        char qn[64];
        snprintf(qn, sizeof(qn), "bm25-label-window.fn_%04d", i);
        cbm_node_t node = {.project = project,
                           .label = "Function",
                           .name = "windowneedle",
                           .qualified_name = qn,
                           .file_path = "many.c",
                           .start_line = i + 1,
                           .end_line = i + 1};
        ASSERT_GT(cbm_store_upsert_node(store, &node), 0);
    }
    for (int i = 0; i < 3; i++) {
        char qn[64];
        snprintf(qn, sizeof(qn), "bm25-label-window.cls_%d", i);
        cbm_node_t node = {.project = project,
                           .label = "Class",
                           .name = "windowneedle",
                           .qualified_name = qn,
                           .file_path = "deeply/nested/package/layout/registry.c",
                           .start_line = i + 1,
                           .end_line = i + 1};
        ASSERT_GT(cbm_store_upsert_node(store, &node), 0);
    }
    ASSERT_EQ(cbm_store_exec(store, "INSERT INTO nodes_fts(nodes_fts) VALUES('delete-all');"),
              CBM_STORE_OK);
    ASSERT_EQ(cbm_store_exec(store, "INSERT INTO nodes_fts(rowid, name, qualified_name, label, "
                                    "file_path) SELECT id, cbm_camel_split(name), qualified_name, "
                                    "label, file_path FROM nodes;"),
              CBM_STORE_OK);

    /* The rare label comes back in full, and the window is not saturated. */
    char *inner = bm25_label_window_search(srv, "\"Class\"");
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"bm25-label-window.cls_0\""));
    ASSERT_NOT_NULL(strstr(inner, "\"bm25-label-window.cls_2\""));
    ASSERT_NULL(strstr(inner, "\"Function\""));
    ASSERT_NOT_NULL(strstr(inner, "\"total\":3"));
    ASSERT_NOT_NULL(strstr(inner, "\"total_relation\":\"eq\""));
    ASSERT_NULL(strstr(inner, "candidate_window_saturated"));
    free(inner);

    /* The common label still overflows its own window and says so. */
    inner = bm25_label_window_search(srv, "\"Function\"");
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"total\":2000"));
    ASSERT_NOT_NULL(strstr(inner, "\"candidate_window_saturated\":true"));
    free(inner);

    /* A label carrying FTS5 syntax is never spliced into MATCH: the query
     * stays in BM25 mode and the exact label check matches nothing. */
    inner = bm25_label_window_search(srv, "\"Class\\\" OR windowneedle\"");
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"search_mode\":\"bm25\""));
    ASSERT_NOT_NULL(strstr(inner, "\"total\":0"));
    free(inner);

    cbm_mcp_server_free(srv);
    PASS();
}

/* Scoping the MATCH to a label must not reorder that label's rows: a
 * label-filtered query lists its rows in the same order as the unfiltered
 * query does. The fixture's four `table` Methods differ in row length, which
 * is exactly what a scored label phrase would re-weight. */
TEST(tool_search_graph_bm25_label_scope_keeps_rank_order) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);
    cbm_mcp_server_set_project(srv, "bm25-find");
    bm25_findability_fixture(store, "bm25-find");

    char *all_resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":2387,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_graph\",\"arguments\":{"
             "\"project\":\"bm25-find\",\"query\":\"table\",\"limit\":20,\"format\":\"json\"}}}");
    char *methods_resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":2388,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_graph\",\"arguments\":{"
             "\"project\":\"bm25-find\",\"query\":\"table\",\"label\":\"Method\","
             "\"limit\":20,\"format\":\"json\"}}}");
    ASSERT_NOT_NULL(all_resp);
    ASSERT_NOT_NULL(methods_resp);
    char *all = extract_text_content(all_resp);
    char *methods = extract_text_content(methods_resp);
    free(all_resp);
    free(methods_resp);
    ASSERT_NOT_NULL(all);
    ASSERT_NOT_NULL(methods);
    ASSERT_NOT_NULL(strstr(methods, "\"total\":4"));

    static const char *const qns[] = {
        "\"bm25-find.core.Table.Table.unquoted\"",
        "\"bm25-find.core.Table.Table.describe\"",
        "\"bm25-find.tests.SchemaTests.table_references_table_with_same_name\"",
        "\"bm25-find.tests.SchemaTests.table_references_table_with_same_name_mysql\"",
    };
    enum { QN_COUNT = sizeof(qns) / sizeof(qns[0]) };
    for (int i = 0; i < QN_COUNT; i++) {
        for (int j = 0; j < QN_COUNT; j++) {
            if (i == j) {
                continue;
            }
            const char *ai = strstr(all, qns[i]);
            const char *aj = strstr(all, qns[j]);
            const char *mi = strstr(methods, qns[i]);
            const char *mj = strstr(methods, qns[j]);
            ASSERT_NOT_NULL(ai);
            ASSERT_NOT_NULL(aj);
            ASSERT_NOT_NULL(mi);
            ASSERT_NOT_NULL(mj);
            ASSERT_EQ(ai < aj, mi < mj);
        }
    }
    free(all);
    free(methods);
    cbm_mcp_server_free(srv);
    PASS();
}

/* An unlabelled BM25 query never ranks File, Folder, Variable or Project nodes
 * (they match almost any token through their path), but an explicit label
 * naming one of them must be served: those nodes are in nodes_fts, and
 * excluding them there too answered `query=config label=Folder` with 0 rows
 * and an exact "eq" total. One node per label shares the query tokens with a
 * Function. */
static void bm25_unranked_labels_fixture(cbm_store_t *store, const char *project) {
    cbm_store_upsert_project(store, project, "/tmp/bm25-noise");
    struct {
        const char *label, *name, *qn, *file;
    } rows[] = {
        {"Function", "loadconfig", "bm25-noise.app.loadconfig", "app/config.cpp"},
        {"File", "__file__", "bm25-noise.app.config.cpp", "app/config.cpp"},
        {"Folder", "config", "bm25-noise.app.config", "app/config"},
        {"Variable", "CONFIG_PATH", "bm25-noise.app.config.CONFIG_PATH", "app/config.cpp"},
        {"Project", "bm25-noise", "bm25-noise", ""},
    };
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        cbm_node_t node = {.project = project,
                           .label = rows[i].label,
                           .name = rows[i].name,
                           .qualified_name = rows[i].qn,
                           .file_path = rows[i].file,
                           .start_line = (int)i + 1,
                           .end_line = (int)i + 1};
        cbm_store_upsert_node(store, &node);
    }
    cbm_store_exec(store, "INSERT INTO nodes_fts(nodes_fts) VALUES('delete-all');");
    cbm_store_exec(store, "INSERT INTO nodes_fts(rowid, name, qualified_name, label, "
                          "file_path) SELECT id, cbm_camel_split(name), qualified_name, "
                          "label, file_path FROM nodes;");
}

static char *bm25_noise_search(cbm_mcp_server_t *srv, const char *query, const char *label) {
    char req[512];
    char label_arg[128] = "";
    if (label) {
        snprintf(label_arg, sizeof(label_arg), ",\"label\":\"%s\"", label);
    }
    snprintf(req, sizeof(req),
             "{\"jsonrpc\":\"2.0\",\"id\":2423,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_graph\",\"arguments\":{"
             "\"project\":\"bm25-noise\",\"query\":\"%s\"%s,\"limit\":10,\"format\":\"json\"}}}",
             query, label_arg);
    char *resp = cbm_mcp_server_handle(srv, req);
    char *inner = resp ? extract_text_content(resp) : NULL;
    free(resp);
    return inner;
}

TEST(tool_search_graph_bm25_serves_unranked_labels_when_named) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);
    cbm_mcp_server_set_project(srv, "bm25-noise");
    bm25_unranked_labels_fixture(store, "bm25-noise");

    static const struct {
        const char *label, *qn;
    } named[] = {
        {"File", "\"bm25-noise.app.config.cpp\",\"File\""},
        {"Folder", "\"bm25-noise.app.config\",\"Folder\""},
        {"Variable", "\"bm25-noise.app.config.CONFIG_PATH\",\"Variable\""},
        {"Project", "\"bm25-noise\",\"Project\""},
    };
    for (size_t i = 0; i < sizeof(named) / sizeof(named[0]); i++) {
        char *inner = bm25_noise_search(srv, "noise config", named[i].label);
        ASSERT_NOT_NULL(inner);
        ASSERT_NOT_NULL(strstr(inner, "\"search_mode\":\"bm25\""));
        ASSERT_NOT_NULL(strstr(inner, named[i].qn));
        ASSERT_NOT_NULL(strstr(inner, "\"total\":1,"));
        ASSERT_NOT_NULL(strstr(inner, "\"total_relation\":\"eq\""));
        ASSERT_NULL(strstr(inner, "\"hint\""));
        free(inner);
    }

    /* Without a label the four stay out of the ranking: only the Function. */
    char *inner = bm25_noise_search(srv, "noise config", NULL);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"bm25-noise.app.loadconfig\",\"Function\""));
    ASSERT_NOT_NULL(strstr(inner, "\"total\":1,"));
    ASSERT_NULL(strstr(inner, "\"File\""));
    ASSERT_NULL(strstr(inner, "\"Folder\""));
    ASSERT_NULL(strstr(inner, "\"Variable\""));
    ASSERT_NULL(strstr(inner, "\"Project\""));
    free(inner);

    cbm_mcp_server_free(srv);
    PASS();
}

/* Labels are case-sensitive. A BM25 query whose label no node carries as
 * spelled answers 0 rows like the structural path does, but never silently:
 * the hint names the stored spelling, or says how to list the labels when
 * the label is unknown. An existing label with no matching row is a true zero: no hint. */
TEST(tool_search_graph_bm25_zero_hint_names_the_label) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);
    cbm_mcp_server_set_project(srv, "bm25-noise");
    bm25_unranked_labels_fixture(store, "bm25-noise");

    char *inner = bm25_noise_search(srv, "config", "folder");
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"total\":0,"));
    ASSERT_NOT_NULL(strstr(inner, "\"hint\":"));
    ASSERT_NOT_NULL(strstr(inner, "retry with label=\\\"Folder\\\""));
    free(inner);

    inner = bm25_noise_search(srv, "config", "Widget");
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"total\":0,"));
    ASSERT_NOT_NULL(strstr(inner, "shows the labels this index holds"));
    free(inner);

    inner = bm25_noise_search(srv, "zzznomatch", "Function");
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"total\":0,"));
    ASSERT_NULL(strstr(inner, "\"hint\""));
    free(inner);

    cbm_mcp_server_free(srv);
    PASS();
}

/* file_pattern filters after the BM25 candidate window (it cannot be put into
 * the MATCH like the label). 2001 same-label nodes
 * with a short path fill the window ahead of 3 that rank strictly lower (long
 * path) and are the only ones passing the filter, so a windowed search
 * answered 0 rows. A saturated window under such a filter is ranked over
 * every candidate: all 3 rows, an exact total, consistent offset pages. */
static void bm25_post_window_fixture(cbm_store_t *store, const char *project) {
    cbm_store_upsert_project(store, project, "/tmp/bm25-post-window");
    for (int i = 0; i < 2004; i++) {
        bool rare = i >= 2001;
        char qn[64];
        snprintf(qn, sizeof(qn), "bm25-post-window.%s_%04d", rare ? "rare" : "fn", i);
        cbm_node_t node = {.project = project,
                           .label = "Function",
                           .name = "postneedle",
                           .qualified_name = qn,
                           .file_path = rare ? "deeply/nested/package/layout/registry.c" : "many.c",
                           .start_line = i + 1,
                           .end_line = i + 1};
        cbm_store_upsert_node(store, &node);
    }
    cbm_store_exec(store, "INSERT INTO nodes_fts(nodes_fts) VALUES('delete-all');");
    cbm_store_exec(store, "INSERT INTO nodes_fts(rowid, name, qualified_name, label, "
                          "file_path) SELECT id, cbm_camel_split(name), qualified_name, "
                          "label, file_path FROM nodes;");
}

static char *bm25_post_window_search(cbm_mcp_server_t *srv, const char *filter_json, int limit,
                                     int offset) {
    char req[512];
    snprintf(req, sizeof(req),
             "{\"jsonrpc\":\"2.0\",\"id\":2424,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_graph\",\"arguments\":{"
             "\"project\":\"bm25-post-window\",\"query\":\"postneedle\"%s,"
             "\"limit\":%d,\"offset\":%d,\"format\":\"json\"}}}",
             filter_json, limit, offset);
    char *resp = cbm_mcp_server_handle(srv, req);
    char *inner = resp ? extract_text_content(resp) : NULL;
    free(resp);
    return inner;
}

TEST(tool_search_graph_bm25_post_window_filters_rank_every_candidate) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);
    cbm_mcp_server_set_project(srv, "bm25-post-window");
    bm25_post_window_fixture(store, "bm25-post-window");

    static const char filter[] = ",\"file_pattern\":\"deeply/nested\"";
    char *filtered = bm25_post_window_search(srv, filter, 10, 0);
    ASSERT_NOT_NULL(filtered);
    ASSERT_NOT_NULL(strstr(filtered, "\"search_mode\":\"bm25\""));
    ASSERT_NOT_NULL(strstr(filtered, "\"bm25-post-window.rare_2001\""));
    ASSERT_NOT_NULL(strstr(filtered, "\"bm25-post-window.rare_2003\""));
    ASSERT_NULL(strstr(filtered, "\"bm25-post-window.fn_"));
    ASSERT_NOT_NULL(strstr(filtered, "\"total\":3,"));
    ASSERT_NOT_NULL(strstr(filtered, "\"total_relation\":\"eq\""));
    ASSERT_NULL(strstr(filtered, "candidate_window_saturated"));
    free(filtered);

    /* Offset pages over the exhaustive ranking are disjoint and complete. */
    char *page1 = bm25_post_window_search(srv, filter, 2, 0);
    char *page2 = bm25_post_window_search(srv, filter, 2, 2);
    ASSERT_NOT_NULL(page1);
    ASSERT_NOT_NULL(page2);
    ASSERT_NOT_NULL(strstr(page1, "\"returned\":2,"));
    ASSERT_NOT_NULL(strstr(page2, "\"returned\":1,"));
    ASSERT_NOT_NULL(strstr(page2, "\"total\":3,"));
    for (int i = 2001; i < 2004; i++) {
        char qn[64];
        snprintf(qn, sizeof(qn), "\"bm25-post-window.rare_%04d\"", i);
        ASSERT_TRUE((strstr(page1, qn) != NULL) != (strstr(page2, qn) != NULL));
    }
    free(page1);
    free(page2);

    /* Without a post-window filter the window stays and says so. */
    char *inner = bm25_post_window_search(srv, "", 10, 0);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"total\":2000,"));
    ASSERT_NOT_NULL(strstr(inner, "\"candidate_window_saturated\":true"));
    free(inner);

    cbm_mcp_server_free(srv);
    PASS();
}

/* An unlabelled query whose whole candidate window is File/Folder/Variable/
 * Project rows (excluded from unlabelled ranking) found no row at all, while
 * a matching definition sat just beyond the window: 2001 short Folder rows
 * outrank one Function with a long path. A window with no row passing the
 * filters is ranked over every candidate instead. */
TEST(tool_search_graph_bm25_empty_window_ranks_every_candidate) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);
    const char *project = "bm25-empty-window";
    cbm_mcp_server_set_project(srv, project);
    ASSERT_EQ(cbm_store_upsert_project(store, project, "/tmp/bm25-empty-window"), CBM_STORE_OK);
    for (int i = 0; i < 2002; i++) {
        bool def = i == 2001;
        char qn[64];
        snprintf(qn, sizeof(qn), "bm25-empty-window.%s_%04d", def ? "def" : "dir", i);
        cbm_node_t node = {.project = project,
                           .label = def ? "Function" : "Folder",
                           .name = "foldneedle",
                           .qualified_name = qn,
                           .file_path = def ? "deeply/nested/package/layout/registry.c" : "d",
                           .start_line = i + 1,
                           .end_line = i + 1};
        ASSERT_GT(cbm_store_upsert_node(store, &node), 0);
    }
    ASSERT_EQ(cbm_store_exec(store, "INSERT INTO nodes_fts(nodes_fts) VALUES('delete-all');"),
              CBM_STORE_OK);
    ASSERT_EQ(cbm_store_exec(store, "INSERT INTO nodes_fts(rowid, name, qualified_name, label, "
                                    "file_path) SELECT id, cbm_camel_split(name), qualified_name, "
                                    "label, file_path FROM nodes;"),
              CBM_STORE_OK);

    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":2425,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_graph\",\"arguments\":{"
             "\"project\":\"bm25-empty-window\",\"query\":\"foldneedle\",\"limit\":10,"
             "\"format\":\"json\"}}}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    free(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"bm25-empty-window.def_2001\",\"Function\""));
    ASSERT_NULL(strstr(inner, "\"Folder\""));
    ASSERT_NOT_NULL(strstr(inner, "\"total\":1,"));
    ASSERT_NOT_NULL(strstr(inner, "\"total_relation\":\"eq\""));
    free(inner);

    cbm_mcp_server_free(srv);
    PASS();
}

/* The definition whose NAME is the query ranks first: the `Table` class above
 * its own methods and above test methods that repeat "table" three times; the
 * `get_object_or_404` function above the test methods that contain it. */
TEST(tool_search_graph_bm25_ranks_exact_name_first) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);
    const char *project = "bm25-find";
    cbm_mcp_server_set_project(srv, project);
    bm25_findability_fixture(store, project);

    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":555,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_graph\",\"arguments\":{"
             "\"project\":\"bm25-find\",\"query\":\"Table\",\"limit\":5,\"format\":\"json\"}}}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    const char *rows = strstr(inner, "\"rows\":[");
    ASSERT_NOT_NULL(rows);
    const char *first_qn = strstr(rows, "[\"");
    ASSERT_NOT_NULL(first_qn);
    ASSERT_EQ(strncmp(first_qn, "[\"bm25-find.core.Table.Table\"", 29), 0);
    free(inner);
    free(resp);

    resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":556,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_graph\",\"arguments\":{"
             "\"project\":\"bm25-find\",\"query\":\"get_object_or_404\",\"limit\":5,"
             "\"format\":\"json\"}}}");
    ASSERT_NOT_NULL(resp);
    inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    rows = strstr(inner, "\"rows\":[");
    ASSERT_NOT_NULL(rows);
    first_qn = strstr(rows, "[\"");
    ASSERT_NOT_NULL(first_qn);
    ASSERT_EQ(strncmp(first_qn, "[\"bm25-find.shortcuts.get_object_or_404\"", 40), 0);
    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_search_graph_budget_preserves_long_values_and_continuation) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);
    const char *project = "search-byte-budget";
    cbm_mcp_server_set_project(srv, project);
    ASSERT_EQ(cbm_store_upsert_project(store, project, "/tmp/search-byte-budget"), CBM_STORE_OK);

    enum { PREFIX_LEN = 3900, PATH_LEN = 3900, DOC_LEN = 5000 };
    char *prefix = malloc(PREFIX_LEN + 1U);
    char *path_a = malloc(PATH_LEN + 1U);
    char *path_b = malloc(PATH_LEN + 1U);
    char *doc_value = malloc(DOC_LEN + 1U);
    char *qn_a = malloc(PREFIX_LEN + sizeof(".a_budget"));
    char *qn_b = malloc(PREFIX_LEN + sizeof(".b_budget"));
    char *properties = malloc(DOC_LEN + sizeof("{\"doc\":\"\"}"));
    ASSERT_NOT_NULL(prefix);
    ASSERT_NOT_NULL(path_a);
    ASSERT_NOT_NULL(path_b);
    ASSERT_NOT_NULL(doc_value);
    ASSERT_NOT_NULL(qn_a);
    ASSERT_NOT_NULL(qn_b);
    ASSERT_NOT_NULL(properties);
    memset(prefix, 'q', PREFIX_LEN);
    prefix[PREFIX_LEN] = '\0';
    memset(path_a, 'a', PATH_LEN);
    memset(path_b, 'b', PATH_LEN);
    path_a[PATH_LEN] = '\0';
    path_b[PATH_LEN] = '\0';
    memset(doc_value, 'v', DOC_LEN);
    doc_value[DOC_LEN] = '\0';
    snprintf(qn_a, PREFIX_LEN + sizeof(".a_budget"), "%s.a_budget", prefix);
    snprintf(qn_b, PREFIX_LEN + sizeof(".b_budget"), "%s.b_budget", prefix);
    snprintf(properties, DOC_LEN + sizeof("{\"doc\":\"\"}"), "{\"doc\":\"%s\"}", doc_value);

    cbm_node_t first = {.project = project,
                        .label = "Function",
                        .name = "a_budget",
                        .qualified_name = qn_a,
                        .file_path = path_a,
                        .start_line = 1,
                        .end_line = 2,
                        .properties_json = properties};
    cbm_node_t second = {.project = project,
                         .label = "Function",
                         .name = "b_budget",
                         .qualified_name = qn_b,
                         .file_path = path_b,
                         .start_line = 3,
                         .end_line = 4,
                         .properties_json = properties};
    ASSERT_GT(cbm_store_upsert_node(store, &first), 0);
    ASSERT_GT(cbm_store_upsert_node(store, &second), 0);
    ASSERT_EQ(cbm_store_exec(store, "INSERT INTO nodes_fts(nodes_fts) VALUES('delete-all');"),
              CBM_STORE_OK);
    ASSERT_EQ(cbm_store_exec(store, "INSERT INTO nodes_fts(rowid, name, qualified_name, label, "
                                    "file_path) SELECT id, cbm_camel_split(name), qualified_name, "
                                    "label, file_path FROM nodes;"),
              CBM_STORE_OK);

    /* Roomy tree and JSON carry the complete multi-KiB qn prefix, path, and
     * requested property value. Grouping is a directory-like representation,
     * never character truncation. */
    const char *roomy_args = "{\"project\":\"search-byte-budget\",\"name_pattern\":\"._budget\","
                             "\"fields\":[\"doc\"],\"limit\":2,\"max_output_tokens\":100000}";
    char *response = cbm_mcp_handle_tool(srv, "search_graph", roomy_args);
    char *tree = extract_text_content(response);
    ASSERT_NOT_NULL(tree);
    ASSERT_NOT_NULL(strstr(tree, prefix));
    ASSERT_NOT_NULL(strstr(tree, path_a));
    ASSERT_NOT_NULL(strstr(tree, path_b));
    ASSERT_NOT_NULL(strstr(tree, doc_value));
    ASSERT_NOT_NULL(strstr(tree, "a_budget"));
    ASSERT_NOT_NULL(strstr(tree, "b_budget"));
    free(response);

    const char *roomy_json_args =
        "{\"project\":\"search-byte-budget\",\"name_pattern\":\"._budget\","
        "\"fields\":[\"doc\"],\"limit\":2,\"max_output_tokens\":100000,"
        "\"format\":\"json\"}";
    response = cbm_mcp_handle_tool(srv, "search_graph", roomy_json_args);
    char *json = extract_text_content(response);
    ASSERT_NOT_NULL(json);
    yyjson_doc *doc = yyjson_read(json, strlen(json), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *groups = yyjson_obj_get(root, "groups");
    ASSERT_EQ(yyjson_arr_size(groups), 2);
    for (int i = 0; i < 2; i++) {
        yyjson_val *group = yyjson_arr_get(groups, (size_t)i);
        yyjson_val *rows = yyjson_obj_get(group, "rows");
        yyjson_val *row = yyjson_arr_get(rows, 0);
        ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(group, "qn_prefix")), prefix);
        ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(group, "file")), i == 0 ? path_a : path_b);
        ASSERT_STR_EQ(yyjson_get_str(yyjson_arr_get(row, 0)), i == 0 ? "a_budget" : "b_budget");
        ASSERT_STR_EQ(yyjson_get_str(yyjson_arr_get(row, 5)), doc_value);
    }
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(root, "returned")), 2);
    yyjson_doc_free(doc);

    /* Default budget drops the optional 5 KiB field, then the lower-ranked
     * complete row. The continuation returns that full row without overlap. */
    const char *page_args = "{\"project\":\"search-byte-budget\",\"name_pattern\":\"._budget\","
                            "\"fields\":[\"doc\"],\"limit\":2}";
    char *page_response = cbm_mcp_handle_tool(srv, "search_graph", page_args);
    char *page = extract_text_content(page_response);
    ASSERT_NOT_NULL(page);
    ASSERT_TRUE(strlen(page) <= 12800U);
    ASSERT_NOT_NULL(strstr(page, prefix));
    ASSERT_NOT_NULL(strstr(page, path_a));
    ASSERT_NOT_NULL(strstr(page, "a_budget"));
    ASSERT_NULL(strstr(page, path_b));
    ASSERT_NULL(strstr(page, doc_value));
    ASSERT_NOT_NULL(strstr(page, "returned: 1"));
    ASSERT_NOT_NULL(strstr(page, "next_offset: 1"));
    ASSERT_NOT_NULL(strstr(page, "fields_omitted: 1"));
    ASSERT_NOT_NULL(strstr(page, "truncation_reason: output_budget"));

    const char *next_args = "{\"project\":\"search-byte-budget\",\"name_pattern\":\"._budget\","
                            "\"limit\":2,\"offset\":1}";
    char *next_response = cbm_mcp_handle_tool(srv, "search_graph", next_args);
    char *next = extract_text_content(next_response);
    ASSERT_NOT_NULL(next);
    ASSERT_NOT_NULL(strstr(next, prefix));
    ASSERT_NOT_NULL(strstr(next, path_b));
    ASSERT_NOT_NULL(strstr(next, "b_budget"));
    ASSERT_NULL(strstr(next, path_a));
    ASSERT_NOT_NULL(strstr(next, "returned: 1"));
    ASSERT_NOT_NULL(strstr(next, "has_more: false"));

    /* If mandatory identity cannot fit, both encodings return bounded,
     * machine-readable floor metadata and no partial identifier fragment. */
    const char *formats[] = {"tree", "json"};
    for (int i = 0; i < 2; i++) {
        char args[256];
        snprintf(args, sizeof(args),
                 "{\"project\":\"search-byte-budget\",\"name_pattern\":\"a_budget\","
                 "\"max_output_tokens\":128,\"format\":\"%s\"}",
                 formats[i]);
        char *floor_response = cbm_mcp_handle_tool(srv, "search_graph", args);
        char *floor = extract_text_content(floor_response);
        ASSERT_NOT_NULL(floor);
        ASSERT_TRUE(strlen(floor) <= 512U);
        ASSERT_NOT_NULL(strstr(floor, "output_budget_floor_exceeded"));
        ASSERT_NOT_NULL(strstr(floor, "continuation_requires_higher_budget"));
        ASSERT_NULL(strstr(floor, "next_offset"));
        ASSERT_NULL(strstr(floor, prefix));
        ASSERT_NULL(strstr(floor, path_a));
        free(floor);
        free(floor_response);
    }

    char *bm25_floor_response =
        cbm_mcp_handle_tool(srv, "search_graph",
                            "{\"project\":\"search-byte-budget\",\"query\":\"budget\","
                            "\"max_output_tokens\":128,\"format\":\"json\"}");
    char *bm25_floor = extract_text_content(bm25_floor_response);
    ASSERT_NOT_NULL(bm25_floor);
    ASSERT_NOT_NULL(strstr(bm25_floor, "continuation_requires_higher_budget"));
    ASSERT_NULL(strstr(bm25_floor, "next_offset"));
    ASSERT_NULL(strstr(bm25_floor, prefix));
    free(bm25_floor);
    free(bm25_floor_response);

    free(next);
    free(next_response);
    free(page);
    free(page_response);
    free(json);
    free(response);
    free(tree);
    free(prefix);
    free(path_a);
    free(path_b);
    free(doc_value);
    free(qn_a);
    free(qn_b);
    free(properties);
    cbm_mcp_server_free(srv);
    PASS();
}

/* Resource discovery methods this server doesn't populate must return EMPTY
 * lists, not -32601 Method-not-found: clients like Cline probe them on connect
 * and surface the errors as a failed connection (#958). */
TEST(mcp_resource_discovery_methods_return_empty_lists) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);

    struct {
        const char *method;
        const char *want;
    } cases[] = {
        {"resources/list", "\"resources\":[]"},
        {"resources/templates/list", "\"resourceTemplates\":[]"},
    };
    for (int i = 0; i < 2; i++) {
        char reqbuf[256];
        snprintf(reqbuf, sizeof(reqbuf), "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"%s\"}",
                 100 + i, cases[i].method);
        char *resp = cbm_mcp_server_handle(srv, reqbuf);
        ASSERT_NOT_NULL(resp);
        ASSERT_NULL(strstr(resp, "Method not found"));
        ASSERT_NOT_NULL(strstr(resp, cases[i].want));
        free(resp);
    }

    cbm_mcp_server_free(srv);
    PASS();
}

enum { MCP_SCAN_CANCEL_PROJECTS = 12 };

static bool mcp_scan_cancel_cache_seed(const char *cache) {
    for (int i = 0; i < MCP_SCAN_CANCEL_PROJECTS; i++) {
        char project[32];
        char db_path[512];
        char root_path[128];
        snprintf(project, sizeof(project), "scan-cancel-%02d", i);
        snprintf(db_path, sizeof(db_path), "%s/%s.db", cache, project);
        snprintf(root_path, sizeof(root_path), "/workspaces/scan-cancel-%02d", i);
        cbm_store_t *store = cbm_store_open_path(db_path);
        if (!store) {
            return false;
        }
        bool seeded = cbm_store_upsert_project(store, project, root_path) == CBM_STORE_OK;
        cbm_store_close(store);
        if (!seeded) {
            return false;
        }
    }
    return true;
}

static void mcp_scan_cancel_cache_clear(const char *cache) {
    for (int i = 0; i < MCP_SCAN_CANCEL_PROJECTS; i++) {
        char project[32];
        snprintf(project, sizeof(project), "scan-cancel-%02d", i);
        cleanup_project_db(cache, project);
    }
    cbm_rmdir(cache);
}

/* One tool call inside an outer request scope that is already cancelled. */
static char *mcp_call_cancelled(cbm_mcp_server_t *srv, const char *tool, const char *args,
                                bool *cancel_accepted) {
    *cancel_accepted = cbm_mcp_server_request_scope_begin(srv) && cbm_mcp_server_cancel_active(srv);
    char *response = cbm_mcp_handle_tool(srv, tool, args);
    cbm_mcp_server_request_scope_end(srv);
    return response;
}

TEST(tool_list_projects_scan_stops_at_request_cancellation_issue2796) {
    char cache[256];
    snprintf(cache, sizeof(cache), "%s/cbm-scan-cancel-list-XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(cache));
    char *saved_cache = mcp_test_env_swap("CBM_CACHE_DIR", cache);
    bool seeded = mcp_scan_cancel_cache_seed(cache);
    cbm_mcp_server_t *srv = seeded ? cbm_mcp_server_new(NULL) : NULL;
    const char *args = "{\"metadata_only\":true,\"format\":\"json\",\"limit\":500}";

    /* Control: an uncancelled scan answers with every database. */
    char *whole = srv ? cbm_mcp_handle_tool(srv, "list_projects", args) : NULL;
    bool whole_ok = whole && !strstr(whole, "\"isError\":true") &&
                    strstr(whole, "scan-cancel-00") && strstr(whole, "scan-cancel-11");

    bool cancel_accepted = false;
    char *cut = srv ? mcp_call_cancelled(srv, "list_projects", args, &cancel_accepted) : NULL;
    bool cut_reported = cut && strstr(cut, "\"isError\":true") &&
                        strstr(cut, "list_projects cancelled for this request") &&
                        !strstr(cut, "scan-cancel-");

    /* The cancellation belongs to that request only. */
    char *after = srv ? cbm_mcp_handle_tool(srv, "list_projects", args) : NULL;
    bool after_ok = after && whole && strcmp(after, whole) == 0;

    free(whole);
    free(cut);
    free(after);
    cbm_mcp_server_free(srv);
    mcp_test_env_restore("CBM_CACHE_DIR", saved_cache);
    mcp_scan_cancel_cache_clear(cache);

    ASSERT_TRUE(seeded);
    ASSERT_TRUE(whole_ok);
    ASSERT_TRUE(cancel_accepted);
    ASSERT_TRUE(cut_reported);
    ASSERT_TRUE(after_ok);
    PASS();
}

/* The same scan runs for every project name with no <name>.db: the internal-
 * name fallback, then the not-found error's project listing, which opens every
 * database again. Both must honor cancellation too. */
TEST(tool_project_name_miss_scan_stops_at_request_cancellation_issue2796) {
    char cache[256];
    snprintf(cache, sizeof(cache), "%s/cbm-scan-cancel-miss-XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(cache));
    char *saved_cache = mcp_test_env_swap("CBM_CACHE_DIR", cache);
    bool seeded = mcp_scan_cancel_cache_seed(cache);
    cbm_mcp_server_t *srv = seeded ? cbm_mcp_server_new(NULL) : NULL;
    const char *args = "{\"project\":\"scan-cancel-absent\",\"format\":\"json\"}";

    char *whole = srv ? cbm_mcp_handle_tool(srv, "index_status", args) : NULL;
    bool cancel_accepted = false;
    char *cut = srv ? mcp_call_cancelled(srv, "index_status", args, &cancel_accepted) : NULL;

    /* The uncancelled miss lists every project; the cancelled one names only
     * the reason, because its listing stopped at the first database. */
    bool whole_listed =
        whole && strstr(whole, "available_projects") && strstr(whole, "scan-cancel-11");
    bool cut_unlisted = cut && strstr(cut, "\"isError\":true") &&
                        strstr(cut, "project not found or not indexed") &&
                        !strstr(cut, "available_projects");
    free(whole);
    free(cut);
    cbm_mcp_server_free(srv);
    mcp_test_env_restore("CBM_CACHE_DIR", saved_cache);
    mcp_scan_cancel_cache_clear(cache);

    ASSERT_TRUE(seeded);
    ASSERT_TRUE(whole_listed);
    ASSERT_TRUE(cancel_accepted);
    ASSERT_TRUE(cut_unlisted);
    PASS();
}

TEST(tool_list_projects_tree_uses_one_stable_header_and_keeps_json_direct) {
    char cache[256];
    snprintf(cache, sizeof(cache), "%s/cbm-list-lean-XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(cache));
    const char *saved_cache = getenv("CBM_CACHE_DIR");
    char *saved_cache_copy = saved_cache ? strdup(saved_cache) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);

    enum { PROJECTS = 12 };
    for (int i = 0; i < PROJECTS; i++) {
        char project[32];
        char db_path[512];
        char root_path[512];
        snprintf(project, sizeof(project), "lean-project-%02d", i);
        snprintf(db_path, sizeof(db_path), "%s/%s.db", cache, project);
        snprintf(root_path, sizeof(root_path),
                 "/workspaces/organization/shared/services/lean-project-%02d", i);
        cbm_store_t *store = cbm_store_open_path(db_path);
        ASSERT_NOT_NULL(store);
        ASSERT_EQ(cbm_store_upsert_project(store, project, root_path), CBM_STORE_OK);
        cbm_node_t node = {.project = project,
                           .label = "Function",
                           .name = "entry",
                           .qualified_name = "shared.module.entry",
                           .file_path = "src/main.c",
                           .start_line = 1,
                           .end_line = 1};
        ASSERT_GT(cbm_store_upsert_node(store, &node), 0);
        cbm_store_close(store);
    }

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    char *identity_response = cbm_mcp_handle_tool(srv, "list_projects", "{\"limit\":50}");
    char *identity = extract_text_content(identity_response);
    char *tree_response =
        cbm_mcp_handle_tool(srv, "list_projects", "{\"limit\":50,\"detail\":\"stats\"}");
    char *tree = extract_text_content(tree_response);
    char *json_response = cbm_mcp_handle_tool(
        srv, "list_projects", "{\"limit\":50,\"format\":\"json\",\"detail\":\"stats\"}");
    char *json = extract_text_content(json_response);
    char *page_response = cbm_mcp_handle_tool(srv, "list_projects", "{\"limit\":5}");
    char *page = extract_text_content(page_response);

    bool tree_shape =
        tree && strstr(tree, "projects_refs:") &&
        strstr(tree, "projects: 12  (cols: name root_path branch nodes edges size_bytes "
                     "c_cpp_symbols)") &&
        strstr(tree, "lean-project-00") && strstr(tree, "lean-project-11") &&
        strstr(tree, "total: 12") && strstr(tree, "returned: 12") &&
        strstr(tree, "has_more: false") && !strstr(tree, "\"name\":");
    bool identity_lean = identity && strstr(identity, "projects_refs:") &&
                         strstr(identity, "projects: 12  (cols: name root_path branch)") &&
                         !strstr(identity, "size_bytes") && !strstr(identity, " nodes edges");
    bool tree_is_leaner = tree && json && strlen(tree) < strlen(json);
    bool tree_not_duplicated = tree_response && !strstr(tree_response, "structuredContent");
    bool page_truthful = page && strstr(page, "projects: 5") && strstr(page, "returned: 5") &&
                         strstr(page, "has_more: true") && strstr(page, "next_offset: 5");
    bool json_direct = false;
    bool json_structured = json_response && strstr(json_response, "structuredContent");
    yyjson_doc *doc = json ? yyjson_read(json, strlen(json), 0) : NULL;
    if (doc) {
        yyjson_val *projects = yyjson_obj_get(yyjson_doc_get_root(doc), "projects");
        yyjson_val *first = projects ? yyjson_arr_get_first(projects) : NULL;
        json_direct = projects && yyjson_arr_size(projects) == PROJECTS && first &&
                      yyjson_obj_get(first, "name") && yyjson_obj_get(first, "root_path") &&
                      yyjson_obj_get(first, "nodes") && yyjson_obj_get(first, "edges") &&
                      yyjson_obj_get(first, "size_bytes") && !strstr(json, "rows_refs");
        yyjson_doc_free(doc);
    }

    free(identity);
    free(identity_response);
    free(tree);
    free(tree_response);
    free(json);
    free(json_response);
    free(page);
    free(page_response);
    cbm_mcp_server_free(srv);
    restore_cache_dir(saved_cache_copy);
    free(saved_cache_copy);
    for (int i = 0; i < PROJECTS; i++) {
        char project[32];
        snprintf(project, sizeof(project), "lean-project-%02d", i);
        cleanup_project_db(cache, project);
    }
    cbm_rmdir(cache);

    ASSERT_TRUE(tree_shape);
    ASSERT_TRUE(identity_lean);
    ASSERT_TRUE(tree_is_leaner);
    ASSERT_TRUE(tree_not_duplicated);
    ASSERT_TRUE(page_truthful);
    ASSERT_TRUE(json_direct);
    ASSERT_TRUE(json_structured);
    PASS();
}

/* #1115: with more indexed projects than were resident at once, the
 * least-recently-used one answered "project not found or not indexed" from
 * index_status, and list_projects and index_status disagreed in the same
 * session. The server keeps one project store open and switches it whenever a
 * call names another project, so twelve projects visited one after another
 * force a switch on every step and each visit is the first touch of a project
 * that is not resident. Every project must resolve through index_status and a
 * query, and list_projects must report all twelve before and after the
 * switches. */
TEST(tool_project_discovery_agrees_across_store_switches_issue1115) {
    char cache[256];
    snprintf(cache, sizeof(cache), "%s/cbm-switch-1115-XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(cache));
    const char *saved_cache = getenv("CBM_CACHE_DIR");
    char *saved_cache_copy = saved_cache ? strdup(saved_cache) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);

    enum { PROJECTS = 12 };
    for (int i = 0; i < PROJECTS; i++) {
        char project[32];
        char db_path[512];
        char root_path[512];
        snprintf(project, sizeof(project), "lean-project-%02d", i);
        snprintf(db_path, sizeof(db_path), "%s/%s.db", cache, project);
        snprintf(root_path, sizeof(root_path),
                 "/workspaces/organization/shared/services/lean-project-%02d", i);
        cbm_store_t *store = cbm_store_open_path(db_path);
        ASSERT_NOT_NULL(store);
        ASSERT_EQ(cbm_store_upsert_project(store, project, root_path), CBM_STORE_OK);
        cbm_node_t node = {.project = project,
                           .label = "Function",
                           .name = "entry",
                           .qualified_name = "shared.module.entry",
                           .file_path = "src/main.c",
                           .start_line = 1,
                           .end_line = 1};
        ASSERT_GT(cbm_store_upsert_node(store, &node), 0);
        cbm_store_close(store);
    }

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    char *pre_switch_response = cbm_mcp_handle_tool(srv, "list_projects", "{\"limit\":50}");
    char *pre_switch = extract_text_content(pre_switch_response);
    bool list_complete_before_switches = pre_switch && strstr(pre_switch, "total: 12") &&
                                         strstr(pre_switch, "lean-project-00") &&
                                         strstr(pre_switch, "lean-project-11");
    free(pre_switch);
    free(pre_switch_response);

    bool projects_resolve_after_switches = true;
    for (int i = PROJECTS - 1; i >= 0; i--) {
        char project[32];
        char args[96];
        snprintf(project, sizeof(project), "lean-project-%02d", i);
        snprintf(args, sizeof(args), "{\"project\":\"%s\"}", project);

        char *status_response = cbm_mcp_handle_tool(srv, "index_status", args);
        char *status = extract_text_content(status_response);
        if (!status || !strstr(status, "ready")) {
            projects_resolve_after_switches = false;
        }
        free(status);
        free(status_response);

        snprintf(args, sizeof(args), "{\"project\":\"%s\",\"name_pattern\":\"entry\"}", project);
        char *search_response = cbm_mcp_handle_tool(srv, "search_graph", args);
        char *search = extract_text_content(search_response);
        if (!search || !strstr(search, "entry")) {
            projects_resolve_after_switches = false;
        }
        free(search);
        free(search_response);
    }
    char *post_switch_response = cbm_mcp_handle_tool(srv, "list_projects", "{\"limit\":50}");
    char *post_switch = extract_text_content(post_switch_response);
    bool list_complete_after_switches = post_switch && strstr(post_switch, "total: 12") &&
                                        strstr(post_switch, "lean-project-00") &&
                                        strstr(post_switch, "lean-project-11");
    free(post_switch);
    free(post_switch_response);

    cbm_mcp_server_free(srv);
    restore_cache_dir(saved_cache_copy);
    free(saved_cache_copy);
    for (int i = 0; i < PROJECTS; i++) {
        char project[32];
        snprintf(project, sizeof(project), "lean-project-%02d", i);
        cleanup_project_db(cache, project);
    }
    cbm_rmdir(cache);

    ASSERT_TRUE(list_complete_before_switches);
    ASSERT_TRUE(projects_resolve_after_switches);
    ASSERT_TRUE(list_complete_after_switches);
    PASS();
}

/* The stored project root is dynamic identity, not a display-sized field.
 * Keep a syntactically valid segmented path beyond 1 KiB intact in both wire
 * encodings; the default detail also routes that same value through branch
 * discovery before emission. */
TEST(tool_list_projects_preserves_root_beyond_one_kib) {
    char cache[256];
    snprintf(cache, sizeof(cache), "%s/cbm-list-long-root-XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(cache));
    const char *saved_cache = getenv("CBM_CACHE_DIR");
    char *saved_cache_copy = saved_cache ? strdup(saved_cache) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);

    enum { ROOT_CAP = 1536 };
    char *long_root = malloc(ROOT_CAP);
    ASSERT_NOT_NULL(long_root);
    size_t root_len = 0;
    const char root_start[] = "/tmp";
    const char segment[] = "/segment";
    const char tail[] = "/lossless-tail";
    memcpy(long_root, root_start, sizeof(root_start) - 1U);
    root_len = sizeof(root_start) - 1U;
    while (root_len + sizeof(segment) - 1U + sizeof(tail) < ROOT_CAP) {
        memcpy(long_root + root_len, segment, sizeof(segment) - 1U);
        root_len += sizeof(segment) - 1U;
    }
    memcpy(long_root + root_len, tail, sizeof(tail));
    root_len += sizeof(tail) - 1U;
    ASSERT_TRUE(root_len > 1024U);

    const char *project = "long-root-project";
    const char *db_file = "long-root-record";
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/%s.db", cache, db_file);
    cbm_store_t *store = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(store);
    ASSERT_EQ(cbm_store_upsert_project(store, project, long_root), CBM_STORE_OK);
    cbm_node_t node = {.project = project,
                       .label = "Function",
                       .name = "entry",
                       .qualified_name = "long.root.entry",
                       .file_path = "src/main.c",
                       .start_line = 1,
                       .end_line = 1};
    ASSERT_GT(cbm_store_upsert_node(store, &node), 0);
    cbm_store_close(store);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    char *tree_response = cbm_mcp_handle_tool(srv, "list_projects", "{\"limit\":50}");
    char *tree = extract_text_content(tree_response);
    ASSERT_NOT_NULL(tree);
    const char *tree_root = strstr(tree, long_root);
    ASSERT_NOT_NULL(tree_root);
    ASSERT_EQ(tree_root[root_len], ' ');
    ASSERT_NOT_NULL(strstr(tree_root, "/lossless-tail"));

    char *json_response =
        cbm_mcp_handle_tool(srv, "list_projects", "{\"limit\":50,\"format\":\"json\"}");
    char *json = extract_text_content(json_response);
    ASSERT_NOT_NULL(json);
    yyjson_doc *doc = yyjson_read(json, strlen(json), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *projects = yyjson_obj_get(yyjson_doc_get_root(doc), "projects");
    ASSERT_NOT_NULL(projects);
    ASSERT_EQ(yyjson_arr_size(projects), 1);
    yyjson_val *listed = yyjson_arr_get_first(projects);
    const char *listed_root = yyjson_get_str(yyjson_obj_get(listed, "root_path"));
    ASSERT_NOT_NULL(listed_root);
    ASSERT_EQ(strlen(listed_root), root_len);
    ASSERT_STR_EQ(listed_root, long_root);

    yyjson_doc_free(doc);
    free(json);
    free(json_response);
    free(tree);
    free(tree_response);
    cbm_mcp_server_free(srv);
    restore_cache_dir(saved_cache_copy);
    free(saved_cache_copy);
    cleanup_project_db(cache, db_file);
    cbm_rmdir(cache);
    free(long_root);
    PASS();
}

TEST(tool_index_status_no_project) {
    cbm_mcp_server_t *srv = setup_mcp_with_data();

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":15,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"index_status\",\"arguments\":{}}}");
    ASSERT_NOT_NULL(resp);
    /* Should return error or empty status */
    ASSERT_NOT_NULL(strstr(resp, "\"result\""));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

/* index_status
 * intentionally caps each coverage category at 500 entries, so a later path is
 * absent even though the authoritative index_coverage table contains it.  The
 * targeted coverage tool must query that table rather than scan the capped
 * presentation response. */
TEST(tool_check_index_coverage_finds_path_beyond_status_cap) {
    enum { ROW_COUNT = 502 };
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(st);

    const char *project = "coverage-cap-regression";
    ASSERT_EQ(cbm_store_upsert_project(st, project, "/tmp/coverage-cap-regression"), CBM_STORE_OK);
    cbm_mcp_server_set_project(srv, project);

    char (*paths)[64] = calloc(ROW_COUNT, sizeof(*paths));
    cbm_coverage_row_t *rows = calloc(ROW_COUNT, sizeof(*rows));
    ASSERT_NOT_NULL(paths);
    ASSERT_NOT_NULL(rows);
    for (int i = 0; i < ROW_COUNT; i++) {
        snprintf(paths[i], sizeof(paths[i]), "src/partial-%04d.c", i);
        rows[i].rel_path = paths[i];
        rows[i].kind = "parse_partial";
        rows[i].detail = i == ROW_COUNT - 1 ? "777-790" : "1-2";
        ASSERT_EQ(cbm_store_upsert_file_hash(st, project, paths[i], "fixture", i + 1, 10),
                  CBM_STORE_OK);
    }
    ASSERT_EQ(cbm_store_coverage_replace(st, project, rows, ROW_COUNT), CBM_STORE_OK);

    char *status = cbm_mcp_handle_tool(
        srv, "index_status",
        "{\"project\":\"coverage-cap-regression\",\"diagnostics\":\"full\",\"format\":\"json\"}");
    ASSERT_NOT_NULL(status);
    char *status_inner = extract_text_content(status);
    ASSERT_NOT_NULL(status_inner);
    ASSERT_NOT_NULL(strstr(status_inner, "\"truncated\":true"));
    ASSERT_NULL(strstr(status_inner, "src/partial-0501.c"));
    free(status_inner);
    free(status);

    char *coverage = cbm_mcp_handle_tool(
        srv, "check_index_coverage",
        "{\"project\":\"coverage-cap-regression\",\"paths\":[\"src/partial-0501.c\"],"
        "\"format\":\"json\"}");
    ASSERT_NOT_NULL(coverage);
    char *coverage_inner = extract_text_content(coverage);
    ASSERT_NOT_NULL(coverage_inner);
    ASSERT_NOT_NULL(strstr(coverage_inner, "src/partial-0501.c"));
    ASSERT_NOT_NULL(strstr(coverage_inner, "\"status\":\"partial\""));
    ASSERT_NOT_NULL(strstr(coverage_inner, "\"start\":777"));
    ASSERT_NOT_NULL(strstr(coverage_inner, "\"end\":790"));
    ASSERT_NULL(strstr(coverage_inner, "\"detail\":\"777-790\""));

    free(coverage_inner);
    free(coverage);
    free(rows);
    free(paths);
    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_check_index_coverage_pages_exact_paths_and_restores_raw_diagnostics) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);
    const char *project = "coverage-path-page";
    ASSERT_EQ(cbm_store_upsert_project(store, project, "/tmp/coverage-path-page"), CBM_STORE_OK);
    cbm_mcp_server_set_project(srv, project);
    cbm_coverage_row_t row = {
        .rel_path = "path-00.c", .kind = "parse_partial", .detail = "11-19,27"};
    ASSERT_EQ(cbm_store_upsert_file_hash(store, project, "path-00.c", "fixture", 1, 1),
              CBM_STORE_OK);
    ASSERT_EQ(cbm_store_coverage_replace(store, project, &row, 1), CBM_STORE_OK);
    cbm_coverage_row_t *stored_rows = NULL;
    int stored_count = 0;
    ASSERT_EQ(cbm_store_coverage_get_path(store, project, "path-00.c", &stored_rows, &stored_count),
              CBM_STORE_OK);
    ASSERT_EQ(stored_count, 1);
    cbm_store_free_coverage(stored_rows, stored_count);

    char args[4096];
    size_t used =
        (size_t)snprintf(args, sizeof(args), "{\"project\":\"coverage-path-page\",\"paths\":[");
    for (int i = 0; i < 25; i++) {
        used += (size_t)snprintf(args + used, sizeof(args) - used, "%s\"path-%02d.c\"",
                                 i ? "," : "", i);
    }
    (void)snprintf(args + used, sizeof(args) - used, "],\"format\":\"json\"}");

    char *response = cbm_mcp_handle_tool(srv, "check_index_coverage", args);
    ASSERT_NOT_NULL(response);
    char *inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    yyjson_doc *doc = yyjson_read(inner, strlen(inner), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *root = yyjson_doc_get_root(doc);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(root, "path_total")), 25);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(root, "path_returned")), 20);
    ASSERT_TRUE(yyjson_get_bool(yyjson_obj_get(root, "path_has_more")));
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(root, "path_next_offset")), 20);
    ASSERT_EQ(yyjson_arr_size(yyjson_obj_get(root, "paths")), 20);
    ASSERT_NOT_NULL(strstr(inner, "\"start\":11"));
    ASSERT_NULL(strstr(inner, "\"detail\":\"11-19,27\""));
    ASSERT_NULL(strstr(inner, "path-20.c"));
    yyjson_doc_free(doc);
    free(inner);
    free(response);

    used = (size_t)snprintf(args, sizeof(args), "{\"project\":\"coverage-path-page\",\"paths\":[");
    for (int i = 0; i < 25; i++) {
        used += (size_t)snprintf(args + used, sizeof(args) - used, "%s\"path-%02d.c\"",
                                 i ? "," : "", i);
    }
    (void)snprintf(args + used, sizeof(args) - used,
                   "],\"path_offset\":20,\"diagnostics\":\"full\",\"format\":\"json\"}");
    response = cbm_mcp_handle_tool(srv, "check_index_coverage", args);
    ASSERT_NOT_NULL(response);
    inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    doc = yyjson_read(inner, strlen(inner), 0);
    ASSERT_NOT_NULL(doc);
    root = yyjson_doc_get_root(doc);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(root, "path_returned")), 5);
    ASSERT_FALSE(yyjson_get_bool(yyjson_obj_get(root, "path_has_more")));
    ASSERT_EQ(yyjson_arr_size(yyjson_obj_get(root, "paths")), 5);
    ASSERT_NOT_NULL(strstr(inner, "path-20.c"));
    yyjson_doc_free(doc);
    free(inner);
    free(response);

    char *full =
        cbm_mcp_handle_tool(srv, "check_index_coverage",
                            "{\"project\":\"coverage-path-page\",\"paths\":[\"path-00.c\"],"
                            "\"diagnostics\":\"full\",\"format\":\"json\"}");
    ASSERT_NOT_NULL(full);
    char *full_inner = extract_text_content(full);
    ASSERT_NOT_NULL(full_inner);
    ASSERT_NOT_NULL(strstr(full_inner, "\"detail\":\"11-19,27\""));
    free(full_inner);
    free(full);

    cbm_mcp_server_free(srv);
    PASS();
}

/* The range string can carry a trailing ",+<N>" marker saying the producer hit
 * its own cap and threw ranges away. The reader must emit every range in front
 * of the marker, must not turn the marker itself into a range, and must say
 * "ranges_truncated" so nobody reads a short list as a complete one. The reader has a
 * second cap of its own, and that one must report itself the same way. */
TEST(tool_check_index_coverage_reports_truncation_marker_issue963) {
    enum { WIDE_RANGE_COUNT = 300 };
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(st);

    const char *project = "coverage-marker";
    ASSERT_EQ(cbm_store_upsert_project(st, project, "/tmp/coverage-marker"), CBM_STORE_OK);
    cbm_mcp_server_set_project(srv, project);

    /* 300 one-line ranges — past the reader's own 256 limit. */
    char *wide = calloc(1, WIDE_RANGE_COUNT * 12 + 1);
    ASSERT_NOT_NULL(wide);
    size_t off = 0;
    for (int i = 0; i < WIDE_RANGE_COUNT; i++) {
        off += (size_t)snprintf(wide + off, WIDE_RANGE_COUNT * 12 + 1 - off, "%s%d-%d",
                                i ? "," : "", i * 3 + 1, i * 3 + 1);
    }

    cbm_coverage_row_t rows[3] = {
        {.rel_path = "src/marked.c", .kind = "parse_partial", .detail = "3-4,9-9,+12"},
        {.rel_path = "src/plain.c", .kind = "parse_partial", .detail = "3-4,9-9"},
        {.rel_path = "src/wide.c", .kind = "parse_partial", .detail = wide},
    };
    for (int i = 0; i < 3; i++) {
        ASSERT_EQ(cbm_store_upsert_file_hash(st, project, rows[i].rel_path, "fixture", i + 1, 10),
                  CBM_STORE_OK);
    }
    ASSERT_EQ(cbm_store_coverage_replace(st, project, rows, 3), CBM_STORE_OK);

    /* The marked file: both real ranges survive, the marker is flagged, and the
     * "12" from the marker never becomes a range of its own. */
    char *marked = cbm_mcp_handle_tool(
        srv, "check_index_coverage",
        "{\"project\":\"coverage-marker\",\"paths\":[\"src/marked.c\"],\"format\":\"json\"}");
    ASSERT_NOT_NULL(marked);
    char *marked_inner = extract_text_content(marked);
    ASSERT_NOT_NULL(marked_inner);
    ASSERT_NOT_NULL(strstr(marked_inner, "\"start\":3"));
    ASSERT_NOT_NULL(strstr(marked_inner, "\"start\":9"));
    ASSERT_NULL(strstr(marked_inner, "\"start\":12"));
    ASSERT_NOT_NULL(strstr(marked_inner, "\"ranges_truncated\":true"));
    free(marked_inner);
    free(marked);

    /* The same ranges without a marker must NOT be reported as truncated. */
    char *plain = cbm_mcp_handle_tool(
        srv, "check_index_coverage",
        "{\"project\":\"coverage-marker\",\"paths\":[\"src/plain.c\"],\"format\":\"json\"}");
    ASSERT_NOT_NULL(plain);
    char *plain_inner = extract_text_content(plain);
    ASSERT_NOT_NULL(plain_inner);
    ASSERT_NOT_NULL(strstr(plain_inner, "\"start\":3"));
    ASSERT_NULL(strstr(plain_inner, "\"ranges_truncated\":true"));
    free(plain_inner);
    free(plain);

    /* The reader's own limit stops the list early, so it must say so even
     * though the producer sent no marker. */
    char *widest = cbm_mcp_handle_tool(
        srv, "check_index_coverage",
        "{\"project\":\"coverage-marker\",\"paths\":[\"src/wide.c\"],\"format\":\"json\"}");
    ASSERT_NOT_NULL(widest);
    char *wide_inner = extract_text_content(widest);
    ASSERT_NOT_NULL(wide_inner);
    ASSERT_NOT_NULL(strstr(wide_inner, "\"ranges_truncated\":true"));
    free(wide_inner);
    free(widest);

    free(wide);
    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_check_index_coverage_reports_paths_scopes_and_ranges) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(st);

    ASSERT_EQ(cbm_store_upsert_file_hash(st, "test-project", "main.cpp", "", 0, 0), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_upsert_file_hash(st, "test-project", "src/skip.c", "", 0, 0), CBM_STORE_OK);
    cbm_coverage_row_t rows[] = {
        {.rel_path = "main.cpp", .kind = "parse_partial", .detail = "3-4,9"},
        {.rel_path = "generated", .kind = "not_indexed_dir", .detail = "excluded subtree"},
        {.rel_path = "src/skip.c", .kind = "oversized", .detail = "file exceeds cap"},
    };
    ASSERT_EQ(cbm_store_coverage_replace(st, "test-project", rows, 3), CBM_STORE_OK);

    char *coverage =
        cbm_mcp_handle_tool(srv, "check_index_coverage",
                            "{\"project\":\"test-project\","
                            "\"paths\":[\"main.cpp\",\"generated/pkg/a.c\",\"../escape.c\"],"
                            "\"scopes\":[\".\"],\"format\":\"json\"}");
    ASSERT_NOT_NULL(coverage);
    char *inner = extract_text_content(coverage);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"path\":\"main.cpp\""));
    ASSERT_NOT_NULL(strstr(inner, "\"status\":\"partial\""));
    ASSERT_NOT_NULL(strstr(inner, "\"start\":3"));
    ASSERT_NOT_NULL(strstr(inner, "\"end\":4"));
    ASSERT_NOT_NULL(strstr(inner, "\"start\":9"));
    ASSERT_NOT_NULL(strstr(inner, "generated/pkg/a.c"));
    ASSERT_NOT_NULL(strstr(inner, "not_indexed_dir"));
    ASSERT_NOT_NULL(strstr(inner, "outside_project"));
    ASSERT_NOT_NULL(strstr(inner, "src/skip.c"));
    ASSERT_NOT_NULL(strstr(inner, "file exceeds cap"));
    ASSERT_NOT_NULL(strstr(inner, "best_effort"));

    free(inner);
    free(coverage);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(tool_check_index_coverage_preserves_multiple_scope_labels) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    char *coverage = cbm_mcp_handle_tool(srv, "check_index_coverage",
                                         "{\"project\":\"test-project\","
                                         "\"scopes\":[\"alpha/one\",\"bravo/two\",\"charl/tri\"],"
                                         "\"format\":\"json\"}");
    ASSERT_NOT_NULL(coverage);
    char *inner = extract_text_content(coverage);
    ASSERT_NOT_NULL(inner);
    yyjson_doc *doc = yyjson_read(inner, strlen(inner), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *scopes = yyjson_obj_get(yyjson_doc_get_root(doc), "scopes");
    ASSERT_NOT_NULL(scopes);
    ASSERT_TRUE(yyjson_is_arr(scopes));
    ASSERT_EQ(yyjson_arr_size(scopes), 3);

    const char *expected[] = {"alpha/one", "bravo/two", "charl/tri"};
    for (size_t i = 0; i < 3; i++) {
        yyjson_val *scope = yyjson_obj_get(yyjson_arr_get(scopes, i), "scope");
        ASSERT_NOT_NULL(scope);
        ASSERT_TRUE(yyjson_is_str(scope));
        ASSERT_STR_EQ(yyjson_get_str(scope), expected[i]);
    }

    yyjson_doc_free(doc);
    free(inner);
    free(coverage);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

static int write_coverage_meta(cbm_store_t *store, const char *generation,
                               const char *recording_status) {
    cbm_coverage_meta_t meta = {
        .generation = generation,
        .index_mode = "fast",
        .recorded_at = "2026-07-12T00:00:00Z",
        .recording_status = recording_status,
        .ignored_files_stored = 0,
        .ignored_files_total = 0,
        .coverage_version = 1,
        .hash_records_complete = true,
    };
    return cbm_store_coverage_replace_ex(store, "test-project", NULL, 0, &meta);
}

TEST(tool_check_index_coverage_accepts_truncated_ignored_catalog_for_fresh_path_issue1613) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);
    char source_path[512];
    snprintf(source_path, sizeof(source_path), "%s/project/main.cpp", tmp);
    /* The fixture must record the hash with the SAME mtime source the indexer
     * writes with — cbm_path_info_utf8 — not struct stat. On Windows stat
     * truncates to seconds while the stored record carries FILETIME-derived
     * nanoseconds, so a stat-written fixture would never compare equal and the
     * metadata_match contract below would fail. */
    cbm_path_info_t path_info;
    ASSERT_EQ(cbm_path_info_utf8(source_path, &path_info), 0);
    /* The real content hash, as the indexer records it: a path counts as
     * current only when its bytes are verified (#2585). */
    char content[4096];
    FILE *source = fopen(source_path, "rb");
    ASSERT_NOT_NULL(source);
    size_t content_len = fread(content, 1, sizeof(content), source);
    fclose(source);
    char sha[CBM_SHA256_HEX_LEN + 1];
    cbm_sha256_hex(content, content_len, sha);
    ASSERT_EQ(cbm_store_upsert_file_hash(store, "test-project", "main.cpp", sha, path_info.mtime_ns,
                                         path_info.size),
              CBM_STORE_OK);
    cbm_project_t project = {0};
    ASSERT_EQ(cbm_store_get_project(store, "test-project", &project), CBM_STORE_OK);
    cbm_coverage_meta_t meta = {
        .generation = project.indexed_at,
        .index_mode = "fast",
        .recorded_at = "2026-07-12T00:00:00Z",
        .recording_status = "truncated",
        .ignored_files_stored = 2000,
        .ignored_files_total = 2001,
        .coverage_version = 1,
        .hash_records_complete = true,
    };
    ASSERT_EQ(cbm_store_coverage_replace_ex(store, "test-project", NULL, 0, &meta), CBM_STORE_OK);
    cbm_project_free_fields(&project);

    char *response = cbm_mcp_handle_tool(
        srv, "check_index_coverage",
        "{\"project\":\"test-project\",\"paths\":[\"main.cpp\"],\"scopes\":[\".\"],"
        "\"format\":\"json\"}");
    ASSERT_NOT_NULL(response);
    char *inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    yyjson_doc *doc = yyjson_read(inner, strlen(inner), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *path = yyjson_arr_get(yyjson_obj_get(root, "paths"), 0);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(path, "status")), "no_recorded_issue");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(path, "freshness")), "metadata_match");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(path, "recommended_action")),
                  "use_graph_with_best_effort_caveat");
    yyjson_val *scope = yyjson_arr_get(yyjson_obj_get(root, "scopes"), 0);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(scope, "status")), "coverage_unavailable");

    yyjson_doc_free(doc);
    free(inner);
    free(response);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* #1714: coverage freshness must compare mtime_ns at the SAME precision the
 * indexer records it. The pipeline records cbm_path_info_utf8's value (which
 * on Windows derives from FILETIME — nanosecond), while the freshness reader
 * used to recompute from struct stat, which on Windows truncates to seconds
 * (st_mtime). A byte-identical file therefore never matched and every path was
 * reported metadata_changed. The reader now uses the indexer's own source. */
TEST(tool_check_index_coverage_freshness_uses_indexer_mtime_source_issue1714) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);

    char source_path[512];
    snprintf(source_path, sizeof(source_path), "%s/project/main.cpp", tmp);
    cbm_path_info_t info;
    ASSERT_EQ(cbm_path_info_utf8(source_path, &info), 0);

    /* The hash exactly as the indexer writes it: same source, ns precision. */
    ASSERT_EQ(
        cbm_store_upsert_file_hash(store, "test-project", "main.cpp", "", info.mtime_ns, info.size),
        CBM_STORE_OK);

    /* format=json, like every other coverage test here: the DEFAULT response is
     * the compact table, in which a field name never appears. Keeping the
     * assertion on the JSON field is what makes it exact — a bare strstr for
     * "metadata_match" would also be satisfied by a neighbouring column or by
     * another path's row. */
    char *response = cbm_mcp_handle_tool(srv, "check_index_coverage",
                                         "{\"project\":\"test-project\",\"paths\":[\"main.cpp\"],"
                                         "\"format\":\"json\"}");
    ASSERT_NOT_NULL(response);
    ASSERT_NOT_NULL(strstr(response, "\"freshness\":\"metadata_match\""));
    free(response);

    /* A hash stored at seconds precision — what a stat-based reader previously
     * compared against — must NOT match an unchanged file: the comparison must
     * stay nanosecond-exact, or part of mtime resolution is silently dropped. */
    int64_t seconds_mtime_ns =
        (info.mtime_ns / (int64_t)CBM_NSEC_PER_SEC) * (int64_t)CBM_NSEC_PER_SEC;
    if (seconds_mtime_ns != info.mtime_ns) {
        ASSERT_EQ(cbm_store_upsert_file_hash(store, "test-project", "main.cpp", "",
                                             seconds_mtime_ns, info.size),
                  CBM_STORE_OK);
        response = cbm_mcp_handle_tool(srv, "check_index_coverage",
                                       "{\"project\":\"test-project\",\"paths\":[\"main.cpp\"],"
                                       "\"format\":\"json\"}");
        ASSERT_NOT_NULL(response);
        ASSERT_NOT_NULL(strstr(response, "\"freshness\":\"metadata_changed\""));
        free(response);
    }

    cleanup_snippet_dir(tmp);
    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_check_index_coverage_rejects_stale_generation) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);
    ASSERT_EQ(write_coverage_meta(store, "stale-generation", "complete"), CBM_STORE_OK);

    char *response = cbm_mcp_handle_tool(srv, "check_index_coverage",
                                         "{\"project\":\"test-project\",\"paths\":[\"main.cpp\"],"
                                         "\"format\":\"json\"}");
    ASSERT_NOT_NULL(response);
    char *inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"generation_matches\":false"));
    ASSERT_NOT_NULL(strstr(inner, "\"status\":\"coverage_unavailable\""));
    ASSERT_NOT_NULL(strstr(inner, "\"recommended_action\":\"read_source_and_reindex\""));

    free(inner);
    free(response);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(tool_check_index_coverage_requires_source_when_file_metadata_changed) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);
    cbm_project_t project = {0};
    ASSERT_EQ(cbm_store_get_project(store, "test-project", &project), CBM_STORE_OK);
    ASSERT_EQ(write_coverage_meta(store, project.indexed_at, "complete"), CBM_STORE_OK);
    cbm_project_free_fields(&project);
    ASSERT_EQ(cbm_store_upsert_file_hash(store, "test-project", "main.cpp", "fixture", 0, 0),
              CBM_STORE_OK);

    char *response = cbm_mcp_handle_tool(srv, "check_index_coverage",
                                         "{\"project\":\"test-project\",\"paths\":[\"main.cpp\"],"
                                         "\"format\":\"json\"}");
    ASSERT_NOT_NULL(response);
    char *inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"generation_matches\":true"));
    ASSERT_NOT_NULL(strstr(inner, "\"freshness\":\"metadata_changed\""));
    ASSERT_NOT_NULL(strstr(inner, "\"recommended_action\":\"read_source_and_reindex\""));

    free(inner);
    free(response);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* #2585 fixtures: record main.cpp's hash row with its real size and either its
 * real or a shifted mtime, and either its real content hash or another
 * file's. This reaches each freshness state without touching file times, which
 * some platforms cannot set precisely. */
static int record_main_cpp_hash(cbm_store_t *store, const char *tmp, bool real_content,
                                bool real_mtime) {
    char path[512];
    snprintf(path, sizeof(path), "%s/project/main.cpp", tmp);
    cbm_path_info_t info;
    if (cbm_path_info_utf8(path, &info) != 0) {
        return CBM_STORE_ERR;
    }
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        return CBM_STORE_ERR;
    }
    char bytes[4096];
    size_t len = fread(bytes, 1, sizeof(bytes), fp);
    fclose(fp);
    char sha[CBM_SHA256_HEX_LEN + 1];
    if (real_content) {
        cbm_sha256_hex(bytes, len, sha);
    } else {
        cbm_sha256_hex("other bytes", strlen("other bytes"), sha);
    }
    int64_t mtime_ns = real_mtime ? info.mtime_ns : info.mtime_ns - (int64_t)CBM_NSEC_PER_SEC;
    return cbm_store_upsert_file_hash(store, "test-project", "main.cpp", sha, mtime_ns, info.size);
}

static yyjson_val *coverage_first_path(cbm_mcp_server_t *srv, yyjson_doc **doc, char **inner) {
    char *response = cbm_mcp_handle_tool(srv, "check_index_coverage",
                                         "{\"project\":\"test-project\",\"paths\":[\"main.cpp\"],"
                                         "\"format\":\"json\"}");
    *inner = response ? extract_text_content(response) : NULL;
    free(response);
    *doc = *inner ? yyjson_read(*inner, strlen(*inner), 0) : NULL;
    return *doc ? yyjson_arr_get(yyjson_obj_get(yyjson_doc_get_root(*doc), "paths"), 0) : NULL;
}

/* #2585: freshness judged by mtime and size passed a same-size edit whose
 * timestamp was preserved, and stayed stale after identical bytes were
 * rewritten. With a recorded content hash it now reports the bytes. */
TEST(tool_check_index_coverage_freshness_verifies_content_issue2585) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);
    cbm_project_t project = {0};
    ASSERT_EQ(cbm_store_get_project(store, "test-project", &project), CBM_STORE_OK);
    ASSERT_EQ(write_coverage_meta(store, project.indexed_at, "complete"), CBM_STORE_OK);
    cbm_project_free_fields(&project);

    static const struct {
        bool real_content;
        bool real_mtime;
        const char *freshness;
        const char *action;
    } cases[] = {
        /* Same metadata, different bytes: previously metadata_match. */
        {false, true, "content_changed", "read_source_and_reindex"},
        {true, true, "metadata_match", "use_graph_with_best_effort_caveat"},
        /* Stale metadata, identical bytes: previously metadata_changed. */
        {true, false, "content_match", "use_graph_with_best_effort_caveat"},
        {false, false, "metadata_changed", "read_source_and_reindex"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        ASSERT_EQ(record_main_cpp_hash(store, tmp, cases[i].real_content, cases[i].real_mtime),
                  CBM_STORE_OK);
        yyjson_doc *doc = NULL;
        char *inner = NULL;
        yyjson_val *path = coverage_first_path(srv, &doc, &inner);
        ASSERT_NOT_NULL(path);
        ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(path, "freshness")), cases[i].freshness);
        ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(path, "recommended_action")), cases[i].action);
        ASSERT_TRUE(yyjson_get_bool(yyjson_obj_get(path, "content_verified")));
        yyjson_doc_free(doc);
        free(inner);
    }

    /* A row without a usable content hash keeps the metadata verdict and says
     * the content was not verified. */
    ASSERT_EQ(cbm_store_upsert_file_hash(store, "test-project", "main.cpp", "fixture", 0, 0),
              CBM_STORE_OK);
    yyjson_doc *doc = NULL;
    char *inner = NULL;
    yyjson_val *path = coverage_first_path(srv, &doc, &inner);
    ASSERT_NOT_NULL(path);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(path, "freshness")), "metadata_changed");
    ASSERT_FALSE(yyjson_get_bool(yyjson_obj_get(path, "content_verified")));
    yyjson_doc_free(doc);
    free(inner);

    /* Matching metadata alone is not evidence the bytes are current: without
     * a usable hash, the path must not be recommended as if it were. */
    char main_cpp[512];
    snprintf(main_cpp, sizeof(main_cpp), "%s/project/main.cpp", tmp);
    cbm_path_info_t info;
    ASSERT_EQ(cbm_path_info_utf8(main_cpp, &info), 0);
    ASSERT_EQ(cbm_store_upsert_file_hash(store, "test-project", "main.cpp", "fixture",
                                         info.mtime_ns, info.size),
              CBM_STORE_OK);
    path = coverage_first_path(srv, &doc, &inner);
    ASSERT_NOT_NULL(path);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(path, "freshness")), "metadata_match");
    ASSERT_FALSE(yyjson_get_bool(yyjson_obj_get(path, "content_verified")));
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(path, "recommended_action")),
                  "read_source_and_reindex");
    yyjson_doc_free(doc);
    free(inner);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

static char *snippet_process_order(cbm_mcp_server_t *srv, yyjson_doc **doc) {
    char *response = cbm_mcp_handle_tool(
        srv, "get_code_snippet",
        "{\"project\":\"test-project\","
        "\"qualified_name\":\"test-project.cmd.server.main.ProcessOrder\",\"format\":\"json\"}");
    char *inner = response ? extract_text_content(response) : NULL;
    free(response);
    *doc = inner ? yyjson_read(inner, strlen(inner), 0) : NULL;
    return inner;
}

/* #2585 (and #1750): the snippet's line range is the indexed range. When the
 * file's bytes are not the indexed bytes, the same range can hold another
 * symbol's code, so the source is withheld rather than misattributed. */
TEST(tool_get_code_snippet_withholds_source_whose_content_drifted_issue2585) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);

    /* Same metadata, different bytes: mtime/size cannot see this, and the
     * indexed range would be sliced from bytes that were never indexed. */
    ASSERT_EQ(record_main_cpp_hash(store, tmp, false, true), CBM_STORE_OK);
    yyjson_doc *doc = NULL;
    char *inner = snippet_process_order(srv, &doc);
    ASSERT_NOT_NULL(doc);
    yyjson_val *root = yyjson_doc_get_root(doc);
    ASSERT_NULL(strstr(yyjson_get_str(yyjson_obj_get(root, "source")), "func"));
    ASSERT_TRUE(yyjson_get_bool(yyjson_obj_get(root, "source_drift")));
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(root, "freshness")), "content_changed");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(root, "recommended_action")), "reindex_then_retry");
    ASSERT_TRUE(yyjson_get_bool(yyjson_obj_get(root, "content_verified")));
    yyjson_doc_free(doc);
    free(inner);

    /* The indexed bytes, with current or stale metadata, are served. */
    for (int real_mtime = 1; real_mtime >= 0; real_mtime--) {
        ASSERT_EQ(record_main_cpp_hash(store, tmp, true, real_mtime == 1), CBM_STORE_OK);
        inner = snippet_process_order(srv, &doc);
        ASSERT_NOT_NULL(doc);
        root = yyjson_doc_get_root(doc);
        ASSERT_NOT_NULL(
            strstr(yyjson_get_str(yyjson_obj_get(root, "source")), "void ProcessOrder"));
        ASSERT_NULL(yyjson_obj_get(root, "source_drift"));
        ASSERT_TRUE(yyjson_get_bool(yyjson_obj_get(root, "content_verified")));
        yyjson_doc_free(doc);
        free(inner);
    }

    /* Without a usable hash the previous behavior holds, marked unverified. */
    ASSERT_EQ(cbm_store_upsert_file_hash(store, "test-project", "main.cpp", "", 0, 0),
              CBM_STORE_OK);
    inner = snippet_process_order(srv, &doc);
    ASSERT_NOT_NULL(doc);
    root = yyjson_doc_get_root(doc);
    ASSERT_NOT_NULL(strstr(yyjson_get_str(yyjson_obj_get(root, "source")), "void ProcessOrder"));
    ASSERT_FALSE(yyjson_get_bool(yyjson_obj_get(root, "content_verified")));
    yyjson_doc_free(doc);
    free(inner);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* #2585: metadata.generation names the coverage-recording run and does not
 * change on incremental re-index, so it cannot tell two publications apart.
 * store_generation does, and every response that carries it agrees. */
TEST(tool_responses_carry_store_generation_issue2585) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);
    ASSERT_EQ(write_coverage_meta(store, "coverage-run-1", "complete"), CBM_STORE_OK);
    ASSERT_EQ(record_main_cpp_hash(store, tmp, true, true), CBM_STORE_OK);

    char before[96];
    ASSERT_EQ(cbm_store_generation(store, before, sizeof(before)), CBM_STORE_OK);
    yyjson_doc *cdoc = NULL;
    char *cinner = NULL;
    ASSERT_NOT_NULL(coverage_first_path(srv, &cdoc, &cinner));
    yyjson_val *meta = yyjson_obj_get(yyjson_doc_get_root(cdoc), "metadata");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(meta, "store_generation")), before);
    yyjson_doc *sdoc = NULL;
    char *sinner = snippet_process_order(srv, &sdoc);
    ASSERT_NOT_NULL(sdoc);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(sdoc), "store_generation")),
                  before);
    yyjson_doc_free(cdoc);
    free(cinner);
    yyjson_doc_free(sdoc);
    free(sinner);

    /* An index run advances the store generation, not the coverage one. */
    char project_dir[512];
    snprintf(project_dir, sizeof(project_dir), "%s/project", tmp);
    ASSERT_EQ(cbm_store_upsert_project(store, "test-project", project_dir), CBM_STORE_OK);
    char after[96];
    ASSERT_EQ(cbm_store_generation(store, after, sizeof(after)), CBM_STORE_OK);
    ASSERT_STR_NEQ(after, before);
    ASSERT_NOT_NULL(coverage_first_path(srv, &cdoc, &cinner));
    meta = yyjson_obj_get(yyjson_doc_get_root(cdoc), "metadata");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(meta, "store_generation")), after);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(meta, "generation")), "coverage-run-1");
    yyjson_doc_free(cdoc);
    free(cinner);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(tool_check_index_coverage_surfaces_lookup_errors) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);
    cbm_project_t project = {0};
    ASSERT_EQ(cbm_store_get_project(store, "test-project", &project), CBM_STORE_OK);
    ASSERT_EQ(write_coverage_meta(store, project.indexed_at, "complete"), CBM_STORE_OK);
    cbm_project_free_fields(&project);
    ASSERT_EQ(
        cbm_store_exec(store, "ALTER TABLE index_coverage RENAME COLUMN detail TO broken_detail;"),
        CBM_STORE_OK);

    char *response = cbm_mcp_handle_tool(
        srv, "check_index_coverage",
        "{\"project\":\"test-project\",\"paths\":[\"main.cpp\"],\"scopes\":[\".\"],"
        "\"format\":\"json\"}");
    ASSERT_NOT_NULL(response);
    char *inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"coverage_lookup\":\"error\""));
    ASSERT_NOT_NULL(strstr(inner, "\"status\":\"coverage_unavailable\""));
    ASSERT_NULL(strstr(inner, "\"status\":\"no_recorded_issue\""));

    free(inner);
    free(response);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(tool_index_status_includes_git_metadata) {
    /* The git context block moved behind verbose:true (lean-default contract,
     * TOON round 2) — this test pins the verbose path's content; the default-
     * omission guard lives in tool_lean_defaults_schema_and_status. */
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":16,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"index_status\","
                                   "\"arguments\":{\"project\":\"test-project\",\"verbose\":true,"
                                   "\"format\":\"json\"}}}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"root_path\""));
    ASSERT_NOT_NULL(strstr(inner, "\"git\""));
    ASSERT_NOT_NULL(strstr(inner, "\"is_git\":false"));
    ASSERT_NOT_NULL(strstr(inner, "\"root_exists\":true"));

    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* BT-240 RED: a live checkout SHA is not proof of the generation that produced
 * graph content. Older databases lack an indexed-checkout identity, so verbose
 * status must fail closed as unknown while exposing graph generation
 * separately. */
TEST(tool_index_status_fails_closed_without_indexed_checkout_identity) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    char *resp = cbm_mcp_handle_tool(
        srv, "index_status", "{\"project\":\"test-project\",\"verbose\":true,\"format\":\"json\"}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"freshness\""));
    ASSERT_NOT_NULL(strstr(inner, "\"verdict\":\"unknown\""));
    ASSERT_NOT_NULL(strstr(inner, "\"indexed_generation\""));
    ASSERT_NOT_NULL(strstr(inner, "\"indexed_checkout_sha\":null"));
    ASSERT_NOT_NULL(strstr(inner, "indexed_checkout_unavailable"));

    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* BT-240 lean-default guard: the freshness verdict is diagnostics — a
 * report-only signal that never auto-indexes — so it must stay out of the
 * common (non-verbose) status call. */
TEST(tool_index_status_omits_freshness_by_default) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    char *resp = cbm_mcp_handle_tool(srv, "index_status",
                                     "{\"project\":\"test-project\",\"format\":\"json\"}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"status\""));
    ASSERT_NULL(strstr(inner, "\"freshness\""));
    ASSERT_NULL(strstr(inner, "indexed_checkout_sha"));
    /* BT-240 increment 3: the worktree-status snapshot is part of the
     * verbose-only freshness block and must not leak into the default call. */
    ASSERT_NULL(strstr(inner, "status_available"));
    ASSERT_NULL(strstr(inner, "tracked_changes"));
    ASSERT_NULL(strstr(inner, "untracked_source"));

    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* ── BT-240: freshness verdict against the recorded indexed checkout ──
 * These shell out to git via cbm_popen (the same isolated spawn production
 * git_context uses) rather than system(), so they run on every platform that
 * has git on PATH — Windows CI included. A genuinely missing git is the only
 * skip. */

static int mcp_git_run(const char *dir, const char *args) {
    char cmd[1024];
    const char *null_dev = "NUL";
    snprintf(cmd, sizeof(cmd), "git -C \"%s\" %s 2>%s", dir, args, null_dev);
    FILE *fp = cbm_popen(cmd, "r");
    if (!fp) {
        return -1;
    }
    char drain[256];
    while (fgets(drain, sizeof(drain), fp)) {}
    return cbm_pclose(fp);
}

static int mcp_make_git_repo(const char *dir) {
    if (th_mkdir_p(dir) != 0)
        return -1;
    if (mcp_git_run(dir, "init -q") != 0)
        return -1;
    if (mcp_git_run(dir, "config user.email test@example.com") != 0)
        return -1;
    if (mcp_git_run(dir, "config user.name Test") != 0)
        return -1;
    if (th_write_file(TH_PATH(dir, ".keep"), "") != 0)
        return -1;
    if (mcp_git_run(dir, "add -A") != 0)
        return -1;
    if (mcp_git_run(dir, "commit -qm init") != 0)
        return -1;
    return 0;
}

/* Helper: build a server whose project root is the given git repo and whose
 * coverage metadata records indexed_checkout_sha = sha (may be NULL). */
static cbm_mcp_server_t *mcp_freshness_server(const char *repo, const char *sha) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    if (!srv)
        return NULL;
    cbm_store_t *st = cbm_mcp_server_store(srv);
    if (!st) {
        cbm_mcp_server_free(srv);
        return NULL;
    }
    cbm_mcp_server_set_project(srv, "fresh-project");
    cbm_store_upsert_project(st, "fresh-project", repo);
    cbm_coverage_meta_t meta = {
        .generation = "fresh-generation",
        .index_mode = "fast",
        .recorded_at = "2026-08-11T00:00:00Z",
        .recording_status = "complete",
        .coverage_version = 1,
        .hash_records_complete = true,
        .indexed_checkout_sha = sha,
    };
    if (cbm_store_coverage_replace_ex(st, "fresh-project", NULL, 0, &meta) != CBM_STORE_OK) {
        cbm_mcp_server_free(srv);
        return NULL;
    }
    return srv;
}

TEST(tool_index_status_freshness_verdict_current_when_indexed_checkout_matches) {
    char *repo = th_mktempdir("cbm_fresh_git");
    if (!repo)
        FAIL("th_mktempdir returned NULL");
    if (mcp_make_git_repo(repo) != 0) {
        th_rmtree(repo);
        SKIP_PLATFORM("git not available to init a repo");
    }
    cbm_git_context_t ctx = {0};
    if (cbm_git_context_resolve(repo, &ctx) != 0 || !ctx.head_sha || !ctx.head_sha[0]) {
        cbm_git_context_free(&ctx);
        th_rmtree(repo);
        SKIP_PLATFORM("git head not resolvable");
    }
    char *head = strdup(ctx.head_sha);
    cbm_git_context_free(&ctx);

    cbm_mcp_server_t *srv = mcp_freshness_server(repo, head);
    if (!srv) {
        free(head);
        th_rmtree(repo);
        FAIL("mcp_freshness_server failed");
    }

    char *resp =
        cbm_mcp_handle_tool(srv, "index_status",
                            "{\"project\":\"fresh-project\",\"verbose\":true,\"format\":\"json\"}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"verdict\":\"current\""));
    ASSERT_NOT_NULL(strstr(inner, "indexed_checkout_current"));
    ASSERT_NOT_NULL(strstr(inner, "\"indexed_checkout_sha\":\""));
    ASSERT_NOT_NULL(strstr(inner, "\"checkout_sha\":\""));
    ASSERT_NOT_NULL(strstr(inner, "\"recommended_action\":\"use_graph\""));
    ASSERT_NOT_NULL(strstr(inner, "\"status_available\":true"));
    ASSERT_NOT_NULL(strstr(inner, "\"tracked_changes\":"));
    ASSERT_NOT_NULL(strstr(inner, "\"untracked_source\":"));
    ASSERT_NOT_NULL(strstr(inner, "\"count\":0"));

    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    free(head);
    th_rmtree(repo);
    PASS();
}

TEST(tool_index_status_freshness_verdict_stale_when_indexed_checkout_mismatches) {
    char *repo = th_mktempdir("cbm_fresh_git");
    if (!repo)
        FAIL("th_mktempdir returned NULL");
    if (mcp_make_git_repo(repo) != 0) {
        th_rmtree(repo);
        SKIP_PLATFORM("git not available to init a repo");
    }

    /* A stale recorded identity that does not equal the live HEAD. */
    cbm_mcp_server_t *srv = mcp_freshness_server(repo, "0000000000000000000000000000000000000000");
    if (!srv) {
        th_rmtree(repo);
        FAIL("mcp_freshness_server failed");
    }

    char *resp =
        cbm_mcp_handle_tool(srv, "index_status",
                            "{\"project\":\"fresh-project\",\"verbose\":true,\"format\":\"json\"}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"verdict\":\"stale\""));
    ASSERT_NOT_NULL(strstr(inner, "indexed_checkout_mismatch"));
    ASSERT_NOT_NULL(
        strstr(inner, "\"indexed_checkout_sha\":\"0000000000000000000000000000000000000000\""));
    ASSERT_NOT_NULL(strstr(inner, "\"checkout_sha\":\""));
    ASSERT_NOT_NULL(strstr(inner, "\"recommended_action\":\"reindex_to_match_checkout\""));

    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    th_rmtree(repo);
    PASS();
}

/* BT-240 increment 3: a modified tracked file makes the verdict stale even
 * when the indexed SHA matches the live HEAD, with the sample surfaced. */
TEST(tool_index_status_freshness_verdict_stale_when_tracked_changes) {
    char *repo = th_mktempdir("cbm_fresh_git");
    if (!repo)
        FAIL("th_mktempdir returned NULL");
    if (mcp_make_git_repo(repo) != 0) {
        th_rmtree(repo);
        SKIP_PLATFORM("git not available to init a repo");
    }
    if (th_write_file(TH_PATH(repo, "tracked.txt"), "v1") != 0 ||
        mcp_git_run(repo, "add -f -- tracked.txt") != 0 ||
        mcp_git_run(repo, "commit -q -m add-tracked") != 0) {
        th_rmtree(repo);
        FAIL("failed to commit tracked file");
    }

    cbm_git_context_t ctx = {0};
    if (cbm_git_context_resolve(repo, &ctx) != 0 || !ctx.head_sha || !ctx.head_sha[0]) {
        cbm_git_context_free(&ctx);
        th_rmtree(repo);
        SKIP_PLATFORM("git head not resolvable");
    }
    char *head = strdup(ctx.head_sha);
    cbm_git_context_free(&ctx);

    if (th_write_file(TH_PATH(repo, "tracked.txt"), "v2") != 0) {
        free(head);
        th_rmtree(repo);
        FAIL("failed to modify tracked file");
    }

    cbm_mcp_server_t *srv = mcp_freshness_server(repo, head);
    if (!srv) {
        free(head);
        th_rmtree(repo);
        FAIL("mcp_freshness_server failed");
    }

    char *resp =
        cbm_mcp_handle_tool(srv, "index_status",
                            "{\"project\":\"fresh-project\",\"verbose\":true,\"format\":\"json\"}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"verdict\":\"stale\""));
    ASSERT_NOT_NULL(strstr(inner, "tracked_changes_present"));
    ASSERT_NOT_NULL(strstr(inner, "\"tracked_changes\":"));
    ASSERT_NOT_NULL(strstr(inner, "\"count\":1"));
    ASSERT_NOT_NULL(strstr(inner, "\"paths\":[\"tracked.txt\"]"));
    ASSERT_NOT_NULL(strstr(inner, "\"truncated\":false"));
    ASSERT_NULL(strstr(inner, "indexed_checkout_current"));

    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    free(head);
    th_rmtree(repo);
    PASS();
}

/* BT-240 increment 3: untracked sources prevent "current" — verdict is
 * unknown (no stale reason), with the untracked_not_indexed reason. */
TEST(tool_index_status_freshness_verdict_unknown_when_untracked_only) {
    char *repo = th_mktempdir("cbm_fresh_git");
    if (!repo)
        FAIL("th_mktempdir returned NULL");
    if (mcp_make_git_repo(repo) != 0) {
        th_rmtree(repo);
        SKIP_PLATFORM("git not available to init a repo");
    }
    if (th_write_file(TH_PATH(repo, "newfile.txt"), "n") != 0) {
        th_rmtree(repo);
        FAIL("failed to create untracked file");
    }

    cbm_git_context_t ctx = {0};
    if (cbm_git_context_resolve(repo, &ctx) != 0 || !ctx.head_sha || !ctx.head_sha[0]) {
        cbm_git_context_free(&ctx);
        th_rmtree(repo);
        SKIP_PLATFORM("git head not resolvable");
    }
    char *head = strdup(ctx.head_sha);
    cbm_git_context_free(&ctx);

    cbm_mcp_server_t *srv = mcp_freshness_server(repo, head);
    if (!srv) {
        free(head);
        th_rmtree(repo);
        FAIL("mcp_freshness_server failed");
    }

    char *resp =
        cbm_mcp_handle_tool(srv, "index_status",
                            "{\"project\":\"fresh-project\",\"verbose\":true,\"format\":\"json\"}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"verdict\":\"unknown\""));
    ASSERT_NOT_NULL(strstr(inner, "untracked_not_indexed"));
    ASSERT_NOT_NULL(strstr(inner, "\"untracked_source\":"));
    ASSERT_NOT_NULL(strstr(inner, "\"count\":1"));
    ASSERT_NULL(strstr(inner, "indexed_checkout_current"));

    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    free(head);
    th_rmtree(repo);
    PASS();
}

/* BT-240 increment 3: tracked changes win over untracked — both reasons are
 * present but the verdict is stale, never unknown. */
TEST(tool_index_status_freshness_verdict_stale_when_tracked_and_untracked) {
    char *repo = th_mktempdir("cbm_fresh_git");
    if (!repo)
        FAIL("th_mktempdir returned NULL");
    if (mcp_make_git_repo(repo) != 0) {
        th_rmtree(repo);
        SKIP_PLATFORM("git not available to init a repo");
    }
    if (th_write_file(TH_PATH(repo, "tracked.txt"), "v1") != 0 ||
        mcp_git_run(repo, "add -f -- tracked.txt") != 0 ||
        mcp_git_run(repo, "commit -q -m add-tracked") != 0) {
        th_rmtree(repo);
        FAIL("failed to commit tracked file");
    }

    cbm_git_context_t ctx = {0};
    if (cbm_git_context_resolve(repo, &ctx) != 0 || !ctx.head_sha || !ctx.head_sha[0]) {
        cbm_git_context_free(&ctx);
        th_rmtree(repo);
        SKIP_PLATFORM("git head not resolvable");
    }
    char *head = strdup(ctx.head_sha);
    cbm_git_context_free(&ctx);

    if (th_write_file(TH_PATH(repo, "tracked.txt"), "v2") != 0 ||
        th_write_file(TH_PATH(repo, "untracked.txt"), "n") != 0) {
        free(head);
        th_rmtree(repo);
        FAIL("failed to prepare mixed worktree");
    }

    cbm_mcp_server_t *srv = mcp_freshness_server(repo, head);
    if (!srv) {
        free(head);
        th_rmtree(repo);
        FAIL("mcp_freshness_server failed");
    }

    char *resp =
        cbm_mcp_handle_tool(srv, "index_status",
                            "{\"project\":\"fresh-project\",\"verbose\":true,\"format\":\"json\"}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"verdict\":\"stale\""));
    ASSERT_NOT_NULL(strstr(inner, "tracked_changes_present"));
    ASSERT_NOT_NULL(strstr(inner, "untracked_not_indexed"));

    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    free(head);
    th_rmtree(repo);
    PASS();
}

/* BT-240 increment 3: a non-git root with a recorded identity cannot prove
 * current — status availability must be false and the verdict unknown. */
TEST(tool_index_status_freshness_status_unavailable_non_git) {
    char *repo = th_mktempdir("cbm_fresh_non_git");
    if (!repo)
        FAIL("th_mktempdir returned NULL");

    /* Record an identity even though the root is not a git repository. */
    cbm_mcp_server_t *srv = mcp_freshness_server(repo, "0123456789012345678901234567890123456789");
    if (!srv) {
        th_rmtree(repo);
        FAIL("mcp_freshness_server failed");
    }

    char *resp =
        cbm_mcp_handle_tool(srv, "index_status",
                            "{\"project\":\"fresh-project\",\"verbose\":true,\"format\":\"json\"}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"status_available\":false"));
    ASSERT_NOT_NULL(strstr(inner, "status_unavailable"));
    ASSERT_NOT_NULL(strstr(inner, "\"verdict\":\"unknown\""));
    ASSERT_NULL(strstr(inner, "indexed_checkout_current"));
    ASSERT_NOT_NULL(strstr(inner, "\"tracked_changes\":"));
    ASSERT_NOT_NULL(strstr(inner, "\"untracked_source\":"));
    ASSERT_NOT_NULL(strstr(inner, "\"count\":0"));

    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    th_rmtree(repo);
    PASS();
}

/* BT-240 increment 3: sample cap at the MCP layer — many untracked sources
 * surface the true count, a bounded paths array and truncated=true. */
TEST(tool_index_status_freshness_sample_cap_truncates) {
    char *repo = th_mktempdir("cbm_fresh_git");
    if (!repo)
        FAIL("th_mktempdir returned NULL");
    if (mcp_make_git_repo(repo) != 0) {
        th_rmtree(repo);
        SKIP_PLATFORM("git not available to init a repo");
    }
    enum { N_FILES = 17, MCP_SAMPLE_MAX = 16 };
    for (int i = 0; i < N_FILES; i++) {
        char path[1024];
        snprintf(path, sizeof(path), "%s/u%02d.txt", repo, i);
        if (th_write_file(path, "u") != 0) {
            th_rmtree(repo);
            FAIL("failed to create untracked file");
        }
    }

    cbm_git_context_t ctx = {0};
    if (cbm_git_context_resolve(repo, &ctx) != 0 || !ctx.head_sha || !ctx.head_sha[0]) {
        cbm_git_context_free(&ctx);
        th_rmtree(repo);
        SKIP_PLATFORM("git head not resolvable");
    }
    char *head = strdup(ctx.head_sha);
    cbm_git_context_free(&ctx);

    cbm_mcp_server_t *srv = mcp_freshness_server(repo, head);
    if (!srv) {
        free(head);
        th_rmtree(repo);
        FAIL("mcp_freshness_server failed");
    }

    char *resp =
        cbm_mcp_handle_tool(srv, "index_status",
                            "{\"project\":\"fresh-project\",\"verbose\":true,\"format\":\"json\"}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"untracked_source\":"));
    ASSERT_NOT_NULL(strstr(inner, "\"count\":17"));
    ASSERT_NOT_NULL(strstr(inner, "\"truncated\":true"));
    static const char EXPECTED_PATHS[] =
        "\"paths\":[\"u00.txt\",\"u01.txt\",\"u02.txt\",\"u03.txt\",\"u04.txt\",\"u05.txt\","
        "\"u06.txt\",\"u07.txt\",\"u08.txt\",\"u09.txt\",\"u10.txt\",\"u11.txt\",\"u12.txt\","
        "\"u13.txt\",\"u14.txt\",\"u15.txt\"]";
    ASSERT_NOT_NULL(strstr(inner, EXPECTED_PATHS));

    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    free(head);
    th_rmtree(repo);
    PASS();
}

/* #2816: stored recursion must remain visible even when the CALLS graph has
 * no self-edges. Removing metadata emission must fail these assertions. */
TEST(tool_trace_path_recursion_metadata_issue2816) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "recursion-proj";
    cbm_mcp_server_set_project(srv, proj);
    ASSERT_EQ(cbm_store_upsert_project(st, proj, "/tmp/recursion"), CBM_STORE_OK);
    const struct {
        const char *name;
        const char *props;
        const char *self;
    } cases[] = {
        {"countdown", "{\"self_recursive\":true}", "true"},
        {"visit", "{\"self_recursive\":true}", "true"},
        {"leaf", "{\"self_recursive\":false}", "false"},
        {"legacy", "{}", "null"},
        {"invalid", "{\"self_recursive\":\"true\"}", "null"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char qn[128];
        snprintf(qn, sizeof(qn), "%s.%s", proj, cases[i].name);
        cbm_node_t n = {.project = proj,
                        .label = i == 1 ? "Method" : "Function",
                        .name = cases[i].name,
                        .qualified_name = qn,
                        .file_path = "recursion.cpp",
                        .start_line = 1,
                        .end_line = 5,
                        .properties_json = cases[i].props};
        ASSERT_GT(cbm_store_upsert_node(st, &n), 0);
        for (int json = 0; json < 2; json++) {
            for (int inbound = 0; inbound < 2; inbound++) {
                char args[512];
                snprintf(args, sizeof(args),
                         "{\"project\":\"%s\",\"function_name\":\"%s\","
                         "\"direction\":\"%s\",\"format\":\"%s\"}",
                         proj, cases[i].name, inbound ? "inbound" : "outbound",
                         json ? "json" : "tree");
                char *response = cbm_mcp_handle_tool(srv, "trace_path", args);
                char *inner = extract_text_content(response);
                ASSERT_NOT_NULL(inner);
                char expected[128];
                snprintf(expected, sizeof(expected),
                         json ? "\"self_recursive\":%s" : "self_recursive: %s\n", cases[i].self);
                ASSERT_NOT_NULL(strstr(inner, expected));
                ASSERT_NOT_NULL(strstr(inner, json ? "\"self_call_policy\":\"omitted\""
                                                   : "self_call_policy: omitted\n"));
                snprintf(expected, sizeof(expected), json ? "\"%s_total\":0" : "%s_total: 0\n",
                         inbound ? "callers" : "callees");
                ASSERT_NOT_NULL(strstr(inner, expected));
                free(inner);
                free(response);
            }
        }
    }
    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_trace_path_recursion_union_and_edges_issue2816) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "recursion-union";
    cbm_mcp_server_set_project(srv, proj);
    ASSERT_EQ(cbm_store_upsert_project(st, proj, "/tmp/recursion-union"), CBM_STORE_OK);
    cbm_node_t def = {.project = proj,
                      .label = "Function",
                      .name = "countdown",
                      .qualified_name = "recursion-union.impl.countdown",
                      .file_path = "impl.cpp",
                      .start_line = 1,
                      .end_line = 10,
                      .properties_json = "{\"self_recursive\":false}"};
    int64_t def_id = cbm_store_upsert_node(st, &def);
    ASSERT_GT(def_id, 0);
    cbm_node_t stub = def;
    stub.qualified_name = "recursion-union.stub.countdown";
    stub.file_path = "stub.h";
    stub.end_line = 1;
    stub.properties_json = "{\"self_recursive\":true}";
    ASSERT_GT(cbm_store_upsert_node(st, &stub), 0);
    cbm_node_t leaf = def;
    leaf.name = "leaf";
    leaf.qualified_name = "recursion-union.impl.leaf";
    leaf.properties_json = "{\"self_recursive\":true}";
    int64_t leaf_id = cbm_store_upsert_node(st, &leaf);
    ASSERT_GT(leaf_id, 0);
    cbm_edge_t edge = {.project = proj, .source_id = def_id, .target_id = leaf_id, .type = "CALLS"};
    ASSERT_GT(cbm_store_insert_edge(st, &edge), 0);
    const char *expected_flags[] = {"true", "null", "false", "true"};
    for (int state = 0; state < 4; state++) {
        def.properties_json =
            state == 3 ? "{\"self_recursive\":true}" : "{\"self_recursive\":false}";
        stub.properties_json = state == 0   ? "{\"self_recursive\":true}"
                               : state == 2 ? "{\"self_recursive\":false}"
                                            : "{}";
        ASSERT_GT(cbm_store_upsert_node(st, &def), 0);
        ASSERT_GT(cbm_store_upsert_node(st, &stub), 0);
        for (int json = 0; json < 2; json++) {
            char args[512];
            snprintf(args, sizeof(args),
                     "{\"project\":\"%s\",\"function_name\":\"countdown\","
                     "\"direction\":\"outbound\",\"format\":\"%s\"}",
                     proj, json ? "json" : "tree");
            char *response = cbm_mcp_handle_tool(srv, "trace_path", args);
            char *inner = extract_text_content(response);
            ASSERT_NOT_NULL(inner);
            ASSERT_NOT_NULL(strstr(inner, json ? "\"callees_total\":1" : "callees_total: 1\n"));
            ASSERT_NOT_NULL(strstr(inner, json ? "\"leaf\"" : ".leaf"));
            char expected[128];
            snprintf(expected, sizeof(expected),
                     json ? "\"self_recursive\":%s" : "self_recursive: %s\n",
                     expected_flags[state]);
            ASSERT_NOT_NULL(strstr(inner, expected));
            free(inner);
            free(response);
        }
    }
    /* Recursion is root metadata, but the omission policy concerns CALLS only. */
    char *response =
        cbm_mcp_handle_tool(srv, "trace_path",
                            "{\"project\":\"recursion-union\",\"function_name\":\"countdown\","
                            "\"edge_types\":[\"IMPORTS\"],\"format\":\"json\"}");
    char *inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"self_recursive\":true"));
    ASSERT_NULL(strstr(inner, "self_call_policy"));
    free(inner);
    free(response);
    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_trace_path_recursion_survives_budget_floor_issue2816) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "recursion-budget";
    cbm_mcp_server_set_project(srv, proj);
    ASSERT_EQ(cbm_store_upsert_project(st, proj, "/tmp/recursion-budget"), CBM_STORE_OK);
    char huge[4096];
    memset(huge, 'x', sizeof(huge) - 1);
    huge[sizeof(huge) - 1] = '\0';
    cbm_node_t n = {.project = proj,
                    .label = "Function",
                    .name = "countdown",
                    .qualified_name = "recursion-budget.countdown",
                    .file_path = "recursion.cpp",
                    .start_line = 1,
                    .end_line = 10,
                    .properties_json = "{\"self_recursive\":true}"};
    int64_t root_id = cbm_store_upsert_node(st, &n);
    ASSERT_GT(root_id, 0);
    n.name = huge;
    n.qualified_name = huge;
    int64_t callee_id = cbm_store_upsert_node(st, &n);
    ASSERT_GT(callee_id, 0);
    cbm_edge_t edge = {
        .project = proj, .source_id = root_id, .target_id = callee_id, .type = "CALLS"};
    ASSERT_GT(cbm_store_insert_edge(st, &edge), 0);
    for (int json = 0; json < 2; json++) {
        char args[512];
        snprintf(args, sizeof(args),
                 "{\"project\":\"%s\",\"function_name\":\"countdown\","
                 "\"direction\":\"outbound\",\"format\":\"%s\",\"max_output_tokens\":128}",
                 proj, json ? "json" : "tree");
        char *response = cbm_mcp_handle_tool(srv, "trace_path", args);
        char *inner = extract_text_content(response);
        ASSERT_NOT_NULL(inner);
        ASSERT_NOT_NULL(strstr(inner, "output_budget"));
        ASSERT_NULL(strstr(inner, huge));
        ASSERT_NOT_NULL(strstr(inner, json ? "\"self_recursive\":true" : "self_recursive: true\n"));
        ASSERT_NOT_NULL(strstr(inner, json ? "\"self_call_policy\":\"omitted\""
                                           : "self_call_policy: omitted\n"));
        free(inner);
        free(response);
    }
    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_trace_call_path_not_found) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":20,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"trace_call_path\","
                                   "\"arguments\":{\"function_name\":\"NonExistent\","
                                   "\"project\":\"nonexistent\"}}}");
    ASSERT_NOT_NULL(resp);
    /* Should return error about project not found */
    ASSERT_NOT_NULL(strstr(resp, "not found"));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

/* Regression for #1425: a project name that fails validation must produce a
 * clean "not found" error and NOTHING else. project_db_path() yields "" for
 * such names, which SQLite would open as an anonymous temp db, find corrupt
 * and leave a trace of in the working directory. */
TEST(tool_call_invalid_project_name_leaves_no_corrupt_litter_issue1425) {
    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/mcp-litter-XXXXXX");
    if (!cbm_mkdtemp(tmpdir))
        FAIL("cbm_mkdtemp failed");
    char oldcwd[CBM_SZ_1K];
    if (!cbm_getcwd(oldcwd, sizeof(oldcwd)))
        FAIL("getcwd failed");
    if (cbm_chdir(tmpdir) != 0)
        FAIL("chdir failed");

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":30,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"search_graph\","
                                   "\"arguments\":{\"name_pattern\":\"x\","
                                   "\"project\":\"bad name\"}}}");
    bool clean_error = resp && strstr(resp, "not found") != NULL;
    free(resp);
    cbm_mcp_server_free(srv);

    int litter = 0;
    cbm_dir_t *dir = cbm_opendir(tmpdir);
    if (dir) {
        cbm_dirent_t *entry;
        while ((entry = cbm_readdir(dir)) != NULL) {
            if (strstr(entry->name, ".corrupt.")) {
                litter++;
            }
        }
        cbm_closedir(dir);
    }
    if (cbm_chdir(oldcwd) != 0)
        FAIL("chdir back failed");
    th_rmtree(tmpdir);
    if (!clean_error)
        FAIL("invalid project name must produce a clean not-found error");
    if (litter != 0)
        FAIL("invalid project name must not leave files in the working directory (#1425)");
    PASS();
}

TEST(tool_trace_missing_function_name) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":21,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"trace_call_path\","
                                   "\"arguments\":{}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "required"));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

/* Regression: two same-named definitions with equal rank must be reported
 * ambiguous, not silently traced (trace_path previously took nodes[0]). */
TEST(tool_trace_call_path_ambiguous) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "amb-proj";
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/amb");
    cbm_node_t a = {.project = proj,
                    .label = "Function",
                    .name = "amb",
                    .qualified_name = "amb-proj.a.amb",
                    .file_path = "a.c",
                    .start_line = 10,
                    .end_line = 20};
    cbm_node_t b = {.project = proj,
                    .label = "Function",
                    .name = "amb",
                    .qualified_name = "amb-proj.b.amb",
                    .file_path = "b.c",
                    .start_line = 10,
                    .end_line = 20}; /* equal span -> genuine tie */
    ASSERT_GT(cbm_store_upsert_node(st, &a), 0);
    ASSERT_GT(cbm_store_upsert_node(st, &b), 0);

    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":61,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"trace_call_path\","
             "\"arguments\":{\"function_name\":\"amb\",\"project\":\"amb-proj\"}}}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "ambiguous"));
    ASSERT_NOT_NULL(strstr(inner, "suggestions"));
    ASSERT_NULL(strstr(inner, "\"callees\""));
    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    PASS();
}

/* Tie rule for the C-macro namespace (PR C1): a typedef and its rename macro
 * (`typedef struct state_s\n    state_t;` + `#define state_t NS(state_t)`) are
 * two nodes with one name, `<module>.state_t` and `<module>.state_t#macro`, and
 * here the same line span. The name resolves to the definition: without the
 * macro ranking below it, the two tie and trace_path answers "ambiguous". */
TEST(tool_trace_path_definition_beats_c_macro_c1) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "tie-proj";
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/tie");
    cbm_node_t type = {.project = proj,
                       .label = "Type",
                       .name = "state_t",
                       .qualified_name = "tie-proj.xxhash.state_t",
                       .file_path = "xxhash.h",
                       .start_line = 653,
                       .end_line = 654};
    cbm_node_t macro = {.project = proj,
                        .label = "Macro",
                        .name = "state_t",
                        .qualified_name = "tie-proj.xxhash.state_t#macro",
                        .file_path = "xxhash.h",
                        .start_line = 429,
                        .end_line = 430}; /* equal span: a tie without the rule */
    ASSERT_GT(cbm_store_upsert_node(st, &type), 0);
    ASSERT_GT(cbm_store_upsert_node(st, &macro), 0);

    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":62,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"trace_call_path\","
             "\"arguments\":{\"function_name\":\"state_t\",\"project\":\"tie-proj\"}}}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NULL(strstr(inner, "ambiguous"));
    ASSERT_NULL(strstr(inner, "suggestions"));
    ASSERT_NULL(strstr(inner, "function not found"));
    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    PASS();
}

/* Multi-seed union hop semantics: bfs_union_same_name deduped visited nodes
 * keep-FIRST-seen, so a node reached at hop 2 from the first seed kept hop 2
 * even when the second seed reaches it at hop 1. hop feeds risk_labels and
 * (soon) pagination watermarks — it must be the MINIMUM across seeds, matching
 * the single-BFS MIN(hop) semantics (#797). */
TEST(tool_trace_union_records_min_hop_across_seeds) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "dualproj";
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/dual");

    /* One real definition + one body-less stub (start==end) — the #546/#650
     * shape pick_resolved_node resolves WITHOUT ambiguity while
     * bfs_union_same_name still traverses both. Seed A (real def, lower id,
     * traversed first) reaches tgt only via mid (hop 2); the stub seed B
     * reaches tgt directly (hop 1). */
    cbm_node_t sa = {.project = proj,
                     .label = "Function",
                     .name = "dual",
                     .qualified_name = "dualproj.a.dual",
                     .file_path = "a.c",
                     .start_line = 1,
                     .end_line = 50};
    cbm_node_t sb = {.project = proj,
                     .label = "Function",
                     .name = "dual",
                     .qualified_name = "dualproj.b.dual",
                     .file_path = "b.h",
                     .start_line = 1,
                     .end_line = 1};
    cbm_node_t mid = {.project = proj,
                      .label = "Function",
                      .name = "mid",
                      .qualified_name = "dualproj.c.mid",
                      .file_path = "c.c",
                      .start_line = 1,
                      .end_line = 5};
    cbm_node_t tgt = {.project = proj,
                      .label = "Function",
                      .name = "tgt",
                      .qualified_name = "dualproj.c.tgt",
                      .file_path = "c.c",
                      .start_line = 10,
                      .end_line = 15};
    int64_t ida = cbm_store_upsert_node(st, &sa);
    int64_t idb = cbm_store_upsert_node(st, &sb);
    int64_t idm = cbm_store_upsert_node(st, &mid);
    int64_t idt = cbm_store_upsert_node(st, &tgt);
    ASSERT_GT(ida, 0);
    ASSERT_GT(idb, 0);
    ASSERT_GT(idm, 0);
    ASSERT_GT(idt, 0);
    cbm_edge_t e1 = {.project = proj, .source_id = ida, .target_id = idm, .type = "CALLS"};
    cbm_edge_t e2 = {.project = proj, .source_id = idm, .target_id = idt, .type = "CALLS"};
    cbm_edge_t e3 = {.project = proj, .source_id = idb, .target_id = idt, .type = "CALLS"};
    ASSERT_GT(cbm_store_insert_edge(st, &e1), 0);
    ASSERT_GT(cbm_store_insert_edge(st, &e2), 0);
    ASSERT_GT(cbm_store_insert_edge(st, &e3), 0);

    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":62,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"trace_call_path\","
             "\"arguments\":{\"function_name\":\"dual\",\"project\":\"dualproj\","
             "\"direction\":\"outbound\",\"depth\":3}}}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    /* tgt is one hop from seed B — the union must record hop 1, not seed A's 2. */
    ASSERT_NOT_NULL(strstr(inner, "dualproj.c.tgt 1"));
    ASSERT_NULL(strstr(inner, "dualproj.c.tgt 2"));
    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    PASS();
}

/* include_overrides fixture (#1271): run_local calls two contracts.
 * LocalProcessor.process is overridden by Alpha and Beta, and Alpha's by
 * Gamma -- two levels, since an OVERRIDE edge points at the nearest declaring
 * ancestor only. A test-file Mock overrides the contract too, and so does a
 * Variable. Sink.write has one
 * implementation. Other.process is never called, so its implementation never
 * appears. */
static int64_t ov_node(cbm_store_t *store, const char *project, const char *label, const char *name,
                       const char *qn, const char *file) {
    cbm_node_t n = {.project = project,
                    .label = label,
                    .name = name,
                    .qualified_name = qn,
                    .file_path = file,
                    .start_line = 1,
                    .end_line = 3};
    return cbm_store_upsert_node(store, &n);
}

static bool ov_edge(cbm_store_t *store, const char *project, int64_t src, int64_t dst,
                    const char *type) {
    cbm_edge_t e = {.project = project, .source_id = src, .target_id = dst, .type = type};
    return src > 0 && dst > 0 && cbm_store_insert_edge(store, &e) > 0;
}

static cbm_mcp_server_t *ov_fixture(void) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    if (!srv) {
        return NULL;
    }
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *p = "dispatch-fixture";
    cbm_mcp_server_set_project(srv, p);
    if (cbm_store_upsert_project(st, p, "/tmp/dispatch-fixture") != CBM_STORE_OK) {
        cbm_mcp_server_free(srv);
        return NULL;
    }
    const char *src = "src/fixture.cpp";
    int64_t caller = ov_node(st, p, "Function", "run_local", "dispatch_fixture.run_local", src);
    int64_t contract =
        ov_node(st, p, "Method", "process", "dispatch_fixture.LocalProcessor.process", src);
    int64_t sink = ov_node(st, p, "Method", "write", "dispatch_fixture.Sink.write", src);
    int64_t alpha =
        ov_node(st, p, "Method", "process", "dispatch_fixture.LocalAlphaProcessor.process", src);
    int64_t beta =
        ov_node(st, p, "Method", "process", "dispatch_fixture.LocalBetaProcessor.process", src);
    int64_t gamma =
        ov_node(st, p, "Method", "process", "dispatch_fixture.LocalGammaProcessor.process", src);
    int64_t mock =
        ov_node(st, p, "Method", "process", "dispatch_fixture.tests.MockProcessor.process",
                "tests/test_fixture.cpp");
    int64_t var =
        ov_node(st, p, "Variable", "process", "dispatch_fixture.env.process", "src/env.cpp");
    int64_t file_sink = ov_node(st, p, "Method", "write", "dispatch_fixture.FileSink.write", src);
    int64_t other = ov_node(st, p, "Method", "process", "dispatch_fixture.Other.process", src);
    int64_t other_impl =
        ov_node(st, p, "Method", "process", "dispatch_fixture.OtherImpl.process", src);
    bool ok =
        ov_edge(st, p, caller, contract, "CALLS") && ov_edge(st, p, caller, sink, "CALLS") &&
        ov_edge(st, p, alpha, contract, "OVERRIDE") && ov_edge(st, p, beta, contract, "OVERRIDE") &&
        ov_edge(st, p, gamma, alpha, "OVERRIDE") && ov_edge(st, p, mock, contract, "OVERRIDE") &&
        ov_edge(st, p, var, contract, "OVERRIDE") && ov_edge(st, p, file_sink, sink, "OVERRIDE") &&
        ov_edge(st, p, other_impl, other, "OVERRIDE");
    if (!ok) {
        cbm_mcp_server_free(srv);
        return NULL;
    }
    return srv;
}

/* One trace_path call on the fixture's run_local; `extra` is appended to the
 * arguments object. Returns the tool's text content. */
static char *ov_trace(cbm_mcp_server_t *srv, const char *extra) {
    char args[640];
    snprintf(args, sizeof(args),
             "{\"project\":\"dispatch-fixture\",\"function_name\":\"run_local\","
             "\"direction\":\"outbound\",\"depth\":1%s}",
             extra);
    char *response = cbm_mcp_handle_tool(srv, "trace_path", args);
    char *inner = extract_text_content(response);
    free(response);
    return inner;
}

/* The implementations listed for one contract in a JSON possible_callees. */
static yyjson_val *ov_implementations(yyjson_val *possible, const char *contract) {
    size_t i;
    size_t max;
    yyjson_val *entry;
    yyjson_arr_foreach(possible, i, max, entry) {
        const char *name = yyjson_get_str(yyjson_obj_get(entry, "contract"));
        if (name && strcmp(name, contract) == 0) {
            return yyjson_obj_get(entry, "implementations");
        }
    }
    return NULL;
}

static bool ov_lists(yyjson_val *implementations, const char *qn) {
    size_t i;
    size_t max;
    yyjson_val *impl;
    yyjson_arr_foreach(implementations, i, max, impl) {
        if (yyjson_is_str(impl) && strcmp(yyjson_get_str(impl), qn) == 0) {
            return true;
        }
    }
    return false;
}

/* include_overrides lists possible runtime implementations apart from the
 * declared CALLS targets, which stay what they are; nothing is written to the
 * index, and without the flag the response is the one before it existed. */
TEST(tool_trace_path_possible_callees_stay_apart_from_calls) {
    cbm_mcp_server_t *srv = ov_fixture();
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    char *inner = ov_trace(srv, ",\"include_overrides\":true,\"format\":\"json\"");
    ASSERT_NOT_NULL(inner);
    yyjson_doc *doc = yyjson_read(inner, strlen(inner), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *root = yyjson_doc_get_root(doc);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(root, "callees_total")), 2);
    yyjson_val *possible = yyjson_obj_get(root, "possible_callees");
    ASSERT_TRUE(yyjson_is_arr(possible));
    ASSERT_EQ(yyjson_arr_size(possible), 2);
    yyjson_val *processors =
        ov_implementations(possible, "dispatch_fixture.LocalProcessor.process");
    ASSERT_NOT_NULL(processors);
    ASSERT_TRUE(ov_lists(processors, "dispatch_fixture.LocalAlphaProcessor.process"));
    ASSERT_TRUE(ov_lists(processors, "dispatch_fixture.LocalBetaProcessor.process"));
    yyjson_val *sinks = ov_implementations(possible, "dispatch_fixture.Sink.write");
    ASSERT_NOT_NULL(sinks);
    ASSERT_EQ(yyjson_arr_size(sinks), 1);
    ASSERT_TRUE(ov_lists(sinks, "dispatch_fixture.FileSink.write"));
    ASSERT_NULL(strstr(inner, "dispatch_fixture.OtherImpl.process"));
    ASSERT_EQ(cbm_store_count_edges_by_type(st, "dispatch-fixture", "CALLS"), 2);
    ASSERT_EQ(cbm_store_count_edges_by_type(st, "dispatch-fixture", "OVERRIDE"), 7);
    yyjson_doc_free(doc);
    free(inner);

    char *by_default = ov_trace(srv, ",\"format\":\"json\"");
    char *off = ov_trace(srv, ",\"include_overrides\":false,\"format\":\"json\"");
    ASSERT_NOT_NULL(by_default);
    ASSERT_NOT_NULL(off);
    ASSERT_NULL(strstr(by_default, "possible_callees"));
    ASSERT_STR_EQ(by_default, off);
    free(by_default);
    free(off);
    char *tree_default = ov_trace(srv, "");
    ASSERT_NOT_NULL(tree_default);
    ASSERT_NULL(strstr(tree_default, "possible_callees"));
    free(tree_default);
    cbm_mcp_server_free(srv);
    PASS();
}

/* An OVERRIDE edge names the nearest declaring ancestor only, so the walk is
 * transitive: Gamma overrides Alpha, which overrides the contract, and Gamma
 * is a possible callee of the contract too. */
TEST(tool_trace_path_possible_callees_follow_the_hierarchy) {
    cbm_mcp_server_t *srv = ov_fixture();
    ASSERT_NOT_NULL(srv);
    char *inner = ov_trace(srv, ",\"include_overrides\":true,\"format\":\"json\"");
    ASSERT_NOT_NULL(inner);
    yyjson_doc *doc = yyjson_read(inner, strlen(inner), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *possible = yyjson_obj_get(yyjson_doc_get_root(doc), "possible_callees");
    yyjson_val *processors =
        ov_implementations(possible, "dispatch_fixture.LocalProcessor.process");
    ASSERT_NOT_NULL(processors);
    ASSERT_TRUE(ov_lists(processors, "dispatch_fixture.LocalGammaProcessor.process"));
    ASSERT_EQ(yyjson_arr_size(processors), 3);
    yyjson_doc_free(doc);
    free(inner);
    cbm_mcp_server_free(srv);
    PASS();
}

/* Test-file implementations follow include_tests like every trace row; an
 * OVERRIDE edge from something that is not callable (a variable) is
 * never a possible callee. */
TEST(tool_trace_path_possible_callees_filter_tests_and_non_callables) {
    cbm_mcp_server_t *srv = ov_fixture();
    ASSERT_NOT_NULL(srv);
    const char *mock = "dispatch_fixture.tests.MockProcessor.process";
    const char *var = "dispatch_fixture.env.process";
    char *inner = ov_trace(srv, ",\"include_overrides\":true,\"format\":\"json\"");
    ASSERT_NOT_NULL(inner);
    ASSERT_NULL(strstr(inner, mock));
    ASSERT_NULL(strstr(inner, var));
    free(inner);
    inner = ov_trace(srv, ",\"include_overrides\":true,\"include_tests\":true,\"format\":\"json\"");
    ASSERT_NOT_NULL(inner);
    yyjson_doc *doc = yyjson_read(inner, strlen(inner), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *possible = yyjson_obj_get(yyjson_doc_get_root(doc), "possible_callees");
    yyjson_val *processors =
        ov_implementations(possible, "dispatch_fixture.LocalProcessor.process");
    ASSERT_NOT_NULL(processors);
    ASSERT_TRUE(ov_lists(processors, mock));
    ASSERT_FALSE(ov_lists(processors, var));
    ASSERT_EQ(yyjson_arr_size(processors), 4);
    yyjson_doc_free(doc);
    free(inner);
    cbm_mcp_server_free(srv);
    PASS();
}

/* The tree format lists possible callees as a tree table, one row per
 * (contract, implementation), like every other section. */
TEST(tool_trace_path_possible_callees_render_as_tree_table) {
    cbm_mcp_server_t *srv = ov_fixture();
    ASSERT_NOT_NULL(srv);
    char *tree = ov_trace(srv, ",\"include_overrides\":true");
    ASSERT_NOT_NULL(tree);
    ASSERT_NOT_NULL(strstr(tree, "possible_callees: 4  (cols: contract implementation)\n"));
    ASSERT_NULL(strstr(tree, "possible_callees: ["));
    ASSERT_NOT_NULL(strstr(tree, "dispatch_fixture.LocalGammaProcessor.process"));
    ASSERT_NOT_NULL(strstr(tree, "dispatch_fixture.FileSink.write"));
    free(tree);
    cbm_mcp_server_free(srv);
    PASS();
}

/* Possible callees belong to the rows a page emits: with limit 1 each page
 * lists the implementations of its own callee only, so every implementation
 * is reported exactly once across the pages. */
TEST(tool_trace_path_possible_callees_follow_the_page) {
    cbm_mcp_server_t *srv = ov_fixture();
    ASSERT_NOT_NULL(srv);
    char *first = ov_trace(srv, ",\"include_overrides\":true,\"limit\":1,\"format\":\"json\"");
    ASSERT_NOT_NULL(first);
    yyjson_doc *doc = yyjson_read(first, strlen(first), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *possible = yyjson_obj_get(root, "possible_callees");
    ASSERT_TRUE(yyjson_is_arr(possible));
    ASSERT_EQ(yyjson_arr_size(possible), 1);
    ASSERT_NOT_NULL(ov_implementations(possible, "dispatch_fixture.LocalProcessor.process"));
    const char *cursor = yyjson_get_str(yyjson_obj_get(root, "next_cursor"));
    ASSERT_NOT_NULL(cursor);
    char extra[320];
    snprintf(extra, sizeof(extra),
             ",\"include_overrides\":true,\"limit\":1,\"format\":\"json\",\"cursor\":\"%s\"",
             cursor);
    yyjson_doc_free(doc);
    ASSERT_NULL(strstr(first, "dispatch_fixture.FileSink.write"));
    free(first);

    char *second = ov_trace(srv, extra);
    ASSERT_NOT_NULL(second);
    doc = yyjson_read(second, strlen(second), 0);
    ASSERT_NOT_NULL(doc);
    possible = yyjson_obj_get(yyjson_doc_get_root(doc), "possible_callees");
    ASSERT_TRUE(yyjson_is_arr(possible));
    ASSERT_EQ(yyjson_arr_size(possible), 1);
    yyjson_val *sinks = ov_implementations(possible, "dispatch_fixture.Sink.write");
    ASSERT_NOT_NULL(sinks);
    ASSERT_TRUE(ov_lists(sinks, "dispatch_fixture.FileSink.write"));
    ASSERT_NULL(strstr(second, "dispatch_fixture.LocalAlphaProcessor.process"));
    yyjson_doc_free(doc);
    free(second);
    cbm_mcp_server_free(srv);
    PASS();
}

/* Only a call through an instance receiver can run an override. A
 * base.m() call (C#) and a Type::m() call (C++) are bound to the named class,
 * and a call on a freshly constructed object runs that class's own method, so
 * none of them lists implementations; a call on an object does. */
TEST(tool_trace_path_possible_callees_only_for_dispatching_calls) {
    cbm_mcp_server_t *srv = ov_fixture();
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *p = "dispatch-fixture";
    const char *src = "src/fixture.cpp";
    cbm_node_t contract = {0};
    ASSERT_EQ(
        cbm_store_find_node_by_qn(st, p, "dispatch_fixture.LocalProcessor.process", &contract),
        CBM_STORE_OK);
    static const struct {
        const char *caller;
        const char *callee;
        bool lists;
    } cases[] = {
        {"reset_local", "base.process", false},
        {"scoped_local", "LocalProcessor::process", false},
        {"build_local", "new LocalProcessor().process", false},
        {"step_local", "processor.process", true},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char qn[96];
        snprintf(qn, sizeof(qn), "dispatch_fixture.%s", cases[i].caller);
        int64_t caller = ov_node(st, p, "Function", cases[i].caller, qn, src);
        ASSERT_GT(caller, 0);
        char props[128];
        snprintf(props, sizeof(props), "{\"callee\":\"%s\"}", cases[i].callee);
        cbm_edge_t call = {.project = p,
                           .source_id = caller,
                           .target_id = contract.id,
                           .type = "CALLS",
                           .properties_json = props};
        ASSERT_GT(cbm_store_insert_edge(st, &call), 0);
        char args[320];
        snprintf(args, sizeof(args),
                 "{\"project\":\"dispatch-fixture\",\"function_name\":\"%s\","
                 "\"direction\":\"outbound\",\"depth\":1,\"include_overrides\":true,"
                 "\"format\":\"json\"}",
                 cases[i].caller);
        char *response = cbm_mcp_handle_tool(srv, "trace_path", args);
        char *inner = extract_text_content(response);
        free(response);
        ASSERT_NOT_NULL(inner);
        yyjson_doc *doc = yyjson_read(inner, strlen(inner), 0);
        ASSERT_NOT_NULL(doc);
        yyjson_val *root = yyjson_doc_get_root(doc);
        ASSERT_EQ(yyjson_get_int(yyjson_obj_get(root, "callees_total")), 1);
        yyjson_val *possible = yyjson_obj_get(root, "possible_callees");
        ASSERT_TRUE(yyjson_is_arr(possible));
        ASSERT_EQ(yyjson_arr_size(possible), cases[i].lists ? 1U : 0U);
        yyjson_doc_free(doc);
        free(inner);
    }
    cbm_node_free_fields(&contract);
    cbm_mcp_server_free(srv);
    PASS();
}

/* include_overrides joins the cursor identity only when it is set. Without
 * it the token is the one main minted before the flag existed (the qhash
 * below is main's formula for this request), so default output and cursors
 * already handed out survive the upgrade; with it, the token differs. */
TEST(tool_trace_path_include_overrides_keeps_cursor_identity) {
    cbm_mcp_server_t *srv = ov_fixture();
    ASSERT_NOT_NULL(srv);
    static const char *const variants[] = {
        ",\"limit\":1,\"format\":\"json\"",
        ",\"limit\":1,\"include_overrides\":false,\"format\":\"json\"",
        ",\"limit\":1,\"include_overrides\":true,\"format\":\"json\"",
    };
    for (size_t i = 0; i < sizeof(variants) / sizeof(variants[0]); i++) {
        char *inner = ov_trace(srv, variants[i]);
        ASSERT_NOT_NULL(inner);
        yyjson_doc *doc = yyjson_read(inner, strlen(inner), 0);
        ASSERT_NOT_NULL(doc);
        const char *cursor =
            yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(doc), "next_cursor"));
        ASSERT_NOT_NULL(cursor);
        bool mains_token = strstr(cursor, ".6965863f18fa7040.") != NULL;
        ASSERT_TRUE(mains_token == (i < 2));
        yyjson_doc_free(doc);
        free(inner);
    }
    cbm_mcp_server_free(srv);
    PASS();
}

/* possible_callees is optional output: under max_output_tokens it yields
 * before any graph row and says so, in both formats. */
TEST(tool_trace_path_possible_callees_yield_first_under_budget) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *p = "override-budget";
    cbm_mcp_server_set_project(srv, p);
    ASSERT_EQ(cbm_store_upsert_project(st, p, "/tmp/override-budget"), CBM_STORE_OK);
    int64_t hub = ov_node(st, p, "Function", "hub", "override_budget.hub", "src/hub.cpp");
    int64_t base = ov_node(st, p, "Method", "run", "override_budget.Base.run", "src/hub.cpp");
    ASSERT_TRUE(ov_edge(st, p, hub, base, "CALLS"));
    enum { IMPLEMENTATIONS = 60 };
    for (int i = 0; i < IMPLEMENTATIONS; i++) {
        char qn[160];
        snprintf(qn, sizeof(qn),
                 "override_budget.implementations.with.a.rather.long.package.path.Impl%02d.run", i);
        int64_t impl = ov_node(st, p, "Method", "run", qn, "src/impls.cpp");
        ASSERT_TRUE(ov_edge(st, p, impl, base, "OVERRIDE"));
    }
    const char *formats[] = {"json", "tree"};
    for (size_t f = 0; f < sizeof(formats) / sizeof(formats[0]); f++) {
        char args[320];
        snprintf(args, sizeof(args),
                 "{\"project\":\"override-budget\",\"function_name\":\"hub\","
                 "\"direction\":\"outbound\",\"depth\":1,\"include_overrides\":true,"
                 "\"max_output_tokens\":300,\"format\":\"%s\"}",
                 formats[f]);
        char *response = cbm_mcp_handle_tool(srv, "trace_path", args);
        char *inner = extract_text_content(response);
        free(response);
        ASSERT_NOT_NULL(inner);
        ASSERT_NULL(strstr(inner, "Impl00.run"));
        ASSERT_NULL(strstr(inner, "output_budget_floor_exceeded"));
        if (strcmp(formats[f], "json") == 0) {
            yyjson_doc *doc = yyjson_read(inner, strlen(inner), 0);
            ASSERT_NOT_NULL(doc);
            yyjson_val *root = yyjson_doc_get_root(doc);
            ASSERT_NULL(yyjson_obj_get(root, "possible_callees"));
            ASSERT_TRUE(yyjson_get_bool(yyjson_obj_get(root, "possible_callees_omitted")));
            ASSERT_FALSE(yyjson_get_bool(yyjson_obj_get(root, "has_more")));
            ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(root, "truncation_reason")),
                          "output_budget");
            ASSERT_NOT_NULL(trace_grouped_row_named(yyjson_obj_get(root, "callees"), "run", NULL));
            yyjson_doc_free(doc);
        } else {
            ASSERT_NOT_NULL(strstr(inner, "possible_callees_omitted: true"));
            ASSERT_NOT_NULL(strstr(inner, "has_more: false"));
            ASSERT_NOT_NULL(strstr(inner, "override_budget.Base"));
        }
        free(inner);
    }
    cbm_mcp_server_free(srv);
    PASS();
}

/* Exactly-once trace pagination: 12 callees paged at limit=5 must yield
 * 5+5+2 rows with every callee appearing on exactly one page, exact totals
 * on every page, and a final page without a cursor. Stale and mismatched
 * cursors must fail with teaching errors, never silently restart. */
TEST(tool_trace_pagination_exactly_once) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "pageproj";
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/page");

    cbm_node_t hub = {.project = proj,
                      .label = "Function",
                      .name = "hub",
                      .qualified_name = "pageproj.h.hub",
                      .file_path = "h.c",
                      .start_line = 1,
                      .end_line = 9};
    int64_t hid = cbm_store_upsert_node(st, &hub);
    ASSERT_GT(hid, 0);
    enum { CALLEES = 12 };
    for (int i = 0; i < CALLEES; i++) {
        char nm[16];
        char qn[48];
        snprintf(nm, sizeof(nm), "c%02d", i);
        snprintf(qn, sizeof(qn), "pageproj.m.c%02d", i);
        cbm_node_t n = {.project = proj,
                        .label = "Function",
                        .name = nm,
                        .qualified_name = qn,
                        .file_path = "m.c",
                        .start_line = 1,
                        .end_line = 3};
        int64_t nid = cbm_store_upsert_node(st, &n);
        ASSERT_GT(nid, 0);
        cbm_edge_t e = {.project = proj, .source_id = hid, .target_id = nid, .type = "CALLS"};
        ASSERT_GT(cbm_store_insert_edge(st, &e), 0);
    }

    char pages[3][4096];
    char tok[192] = "";
    int npages = 0;
    for (; npages < 3; npages++) {
        char req[640];
        if (tok[0]) {
            snprintf(req, sizeof(req),
                     "{\"jsonrpc\":\"2.0\",\"id\":80,\"method\":\"tools/call\",\"params\":{"
                     "\"name\":\"trace_call_path\",\"arguments\":{\"project\":\"pageproj\","
                     "\"function_name\":\"hub\",\"direction\":\"outbound\",\"limit\":5,"
                     "\"cursor\":\"%s\"}}}",
                     tok);
        } else {
            snprintf(req, sizeof(req),
                     "{\"jsonrpc\":\"2.0\",\"id\":80,\"method\":\"tools/call\",\"params\":{"
                     "\"name\":\"trace_call_path\",\"arguments\":{\"project\":\"pageproj\","
                     "\"function_name\":\"hub\",\"direction\":\"outbound\",\"limit\":5}}}");
        }
        char *resp = cbm_mcp_server_handle(srv, req);
        ASSERT_NOT_NULL(resp);
        char *inner = extract_text_content(resp);
        free(resp);
        ASSERT_NOT_NULL(inner);
        snprintf(pages[npages], sizeof(pages[npages]), "%s", inner);
        ASSERT_NOT_NULL(strstr(inner, "callees_total: 12")); /* exact total, every page */
        const char *nx = strstr(inner, "next: ");
        if (nx) {
            const char *e = strchr(nx + 6, '\n');
            size_t tl = e ? (size_t)(e - (nx + 6)) : strlen(nx + 6);
            ASSERT_TRUE(tl < sizeof(tok));
            memcpy(tok, nx + 6, tl);
            tok[tl] = '\0';
        } else {
            tok[0] = '\0';
        }
        free(inner);
        if (!tok[0]) {
            npages++;
            break;
        }
    }
    ASSERT_EQ(npages, 3); /* 5 + 5 + 2 */
    /* Exactly-once: every callee appears on exactly ONE page. */
    for (int i = 0; i < CALLEES; i++) {
        char qn[48];
        snprintf(qn, sizeof(qn), "pageproj.m.c%02d 1\n", i);
        int seen = 0;
        for (int p = 0; p < 3; p++) {
            if (strstr(pages[p], qn)) {
                seen++;
            }
        }
        ASSERT_EQ(seen, 1);
    }
    /* Final page carries no cursor. */
    ASSERT_NULL(strstr(pages[2], "next: "));

    /* Params mismatch: replay a page-2-era cursor with a different depth. */
    const char *nx1 = strstr(pages[0], "next: ");
    ASSERT_NOT_NULL(nx1);
    char tok1[192];
    const char *e1 = strchr(nx1 + 6, '\n');
    size_t tl1 = e1 ? (size_t)(e1 - (nx1 + 6)) : strlen(nx1 + 6);
    memcpy(tok1, nx1 + 6, tl1);
    tok1[tl1] = '\0';
    char req2[640];
    snprintf(req2, sizeof(req2),
             "{\"jsonrpc\":\"2.0\",\"id\":81,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"trace_call_path\",\"arguments\":{\"project\":\"pageproj\","
             "\"function_name\":\"hub\",\"direction\":\"outbound\",\"limit\":5,\"depth\":2,"
             "\"cursor\":\"%s\"}}}",
             tok1);
    char *resp = cbm_mcp_server_handle(srv, req2);
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    free(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "cursor_params_mismatch"));
    free(inner);

    /* Corrupt/trailing cursor bytes are rejected exactly, never accepted by a
     * permissive numeric parse that resumes from an attacker-chosen suffix. */
    snprintf(req2, sizeof(req2),
             "{\"jsonrpc\":\"2.0\",\"id\":83,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"trace_call_path\",\"arguments\":{\"project\":\"pageproj\","
             "\"function_name\":\"hub\",\"direction\":\"outbound\",\"limit\":5,"
             "\"cursor\":\"%sjunk\"}}}",
             tok1);
    resp = cbm_mcp_server_handle(srv, req2);
    ASSERT_NOT_NULL(resp);
    inner = extract_text_content(resp);
    free(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "invalid_cursor"));
    free(inner);

    /* The leg is part of the continuation state, not a caller-editable hint.
     * Flipping an outbound token to inbound must fail for an outbound query. */
    char tampered[192];
    snprintf(tampered, sizeof(tampered), "%s", tok1);
    ASSERT_EQ(tampered[3], 'o');
    tampered[3] = 'i';
    snprintf(req2, sizeof(req2),
             "{\"jsonrpc\":\"2.0\",\"id\":84,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"trace_call_path\",\"arguments\":{\"project\":\"pageproj\","
             "\"function_name\":\"hub\",\"direction\":\"outbound\",\"limit\":5,"
             "\"cursor\":\"%s\"}}}",
             tampered);
    resp = cbm_mcp_server_handle(srv, req2);
    ASSERT_NOT_NULL(resp);
    inner = extract_text_content(resp);
    free(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "invalid_cursor"));
    free(inner);

    /* A validly encoded watermark must be one the server actually emitted in
     * the selected visible leg; a changed node id cannot act as an arbitrary
     * insertion point. */
    const char *node_sep = strrchr(tok1, '.');
    ASSERT_NOT_NULL(node_sep);
    size_t prefix_len = (size_t)(node_sep - tok1) + 1U;
    snprintf(tampered, sizeof(tampered), "%.*s9223372036854775807", (int)prefix_len, tok1);
    snprintf(req2, sizeof(req2),
             "{\"jsonrpc\":\"2.0\",\"id\":85,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"trace_call_path\",\"arguments\":{\"project\":\"pageproj\","
             "\"function_name\":\"hub\",\"direction\":\"outbound\",\"limit\":5,"
             "\"cursor\":\"%s\"}}}",
             tampered);
    resp = cbm_mcp_server_handle(srv, req2);
    ASSERT_NOT_NULL(resp);
    inner = extract_text_content(resp);
    free(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "invalid_cursor"));
    free(inner);

    /* Stale: an index run (upsert_project bumps the generation) invalidates
     * outstanding cursors with a loud, actionable error. */
    cbm_store_upsert_project(st, proj, "/tmp/page");
    snprintf(req2, sizeof(req2),
             "{\"jsonrpc\":\"2.0\",\"id\":82,\"method\":\"tools/call\",\"params\":{"
             "\"name\":\"trace_call_path\",\"arguments\":{\"project\":\"pageproj\","
             "\"function_name\":\"hub\",\"direction\":\"outbound\",\"limit\":5,"
             "\"cursor\":\"%s\"}}}",
             tok1);
    resp = cbm_mcp_server_handle(srv, req2);
    ASSERT_NOT_NULL(resp);
    inner = extract_text_content(resp);
    free(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "stale_cursor"));
    free(inner);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_trace_paging_filters_before_window_and_hashes_effective_args) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    const char *project = "trace-visible-page";
    cbm_mcp_server_set_project(srv, project);
    ASSERT_EQ(cbm_store_upsert_project(store, project, "/tmp/trace-visible-page"), CBM_STORE_OK);

    cbm_node_t hub = {.project = project,
                      .label = "Function",
                      .name = "hub",
                      .qualified_name = "trace-visible-page.hub",
                      .file_path = "src/hub.c",
                      .start_line = 1,
                      .end_line = 3};
    cbm_node_t hidden = {.project = project,
                         .label = "Function",
                         .name = "hidden_test",
                         .qualified_name = "trace-visible-page.hidden_test",
                         .file_path = "tests/hidden_test.c",
                         .start_line = 1,
                         .end_line = 3};
    cbm_node_t callee = {.project = project,
                         .label = "Function",
                         .name = "visible_callee",
                         .qualified_name = "trace-visible-page.visible_callee",
                         .file_path = "src/callee.c",
                         .start_line = 1,
                         .end_line = 3};
    cbm_node_t caller = {.project = project,
                         .label = "Function",
                         .name = "visible_caller",
                         .qualified_name = "trace-visible-page.visible_caller",
                         .file_path = "src/caller.c",
                         .start_line = 1,
                         .end_line = 3};
    int64_t hub_id = cbm_store_upsert_node(store, &hub);
    int64_t hidden_id = cbm_store_upsert_node(store, &hidden); /* lower id: would consume page */
    int64_t callee_id = cbm_store_upsert_node(store, &callee);
    int64_t caller_id = cbm_store_upsert_node(store, &caller);
    ASSERT_GT(hub_id, 0);
    ASSERT_GT(hidden_id, 0);
    ASSERT_GT(callee_id, 0);
    ASSERT_GT(caller_id, 0);
    cbm_edge_t edges[] = {
        {.project = project, .source_id = hub_id, .target_id = hidden_id, .type = "CALLS"},
        {.project = project, .source_id = hub_id, .target_id = callee_id, .type = "CALLS"},
        {.project = project, .source_id = caller_id, .target_id = hub_id, .type = "CALLS"},
    };
    for (size_t i = 0; i < sizeof(edges) / sizeof(edges[0]); i++) {
        ASSERT_GT(cbm_store_insert_edge(store, &edges[i]), 0);
    }

    const char *first_args = "{\"project\":\"trace-visible-page\",\"function_name\":\"hub\","
                             "\"direction\":\"both\",\"depth\":1000,\"limit\":1,"
                             "\"edge_types\":[\"CALLS\"],\"format\":\"json\"}";
    char *response = cbm_mcp_handle_tool(srv, "trace_path", first_args);
    char *inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "visible_callee"));
    ASSERT_NULL(strstr(inner, "hidden_test"));
    ASSERT_NULL(strstr(inner, "visible_caller"));
    yyjson_doc *doc = yyjson_read(inner, strlen(inner), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *next_value = yyjson_obj_get(yyjson_doc_get_root(doc), "next_cursor");
    ASSERT_NOT_NULL(next_value);
    char *next = strdup(yyjson_get_str(next_value));
    ASSERT_NOT_NULL(next);
    yyjson_doc_free(doc);
    free(inner);
    free(response);

    /* A cursor is bound to edge_types; changing the traversed graph fails
     * loudly instead of applying the watermark to unrelated rows. */
    char args[768];
    snprintf(args, sizeof(args),
             "{\"project\":\"%s\",\"function_name\":\"hub\",\"direction\":\"both\","
             "\"depth\":1000,\"limit\":1,\"edge_types\":[\"IMPORTS\"],"
             "\"format\":\"json\",\"cursor\":\"%s\"}",
             project, next);
    response = cbm_mcp_handle_tool(srv, "trace_path", args);
    inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "cursor_params_mismatch"));
    free(inner);
    free(response);

    /* Replaying the same out-of-range depth works because cursor identity is
     * based on the clamped effective value. This exact outbound boundary has
     * zero inbound rows on page one, so it also binds the last-emitted-row
     * watermark (no visited[-1]). */
    snprintf(args, sizeof(args),
             "{\"project\":\"%s\",\"function_name\":\"hub\",\"direction\":\"both\","
             "\"depth\":1000,\"limit\":1,\"edge_types\":[\"CALLS\"],"
             "\"format\":\"json\",\"cursor\":\"%s\"}",
             project, next);
    response = cbm_mcp_handle_tool(srv, "trace_path", args);
    inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "visible_caller"));
    ASSERT_NULL(strstr(inner, "visible_callee"));
    ASSERT_NULL(strstr(inner, "next_cursor"));
    free(inner);
    free(response);
    free(next);
    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_trace_budget_never_slices_identifiers) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    const char *project = "trace-byte-budget";
    cbm_mcp_server_set_project(srv, project);
    ASSERT_EQ(cbm_store_upsert_project(store, project, "/tmp/trace-byte-budget"), CBM_STORE_OK);
    cbm_coverage_meta_t coverage_meta = {.generation = "fixture",
                                         .index_mode = "full",
                                         .recorded_at = "2026-09-24T00:00:00Z",
                                         .recording_status = "complete",
                                         .coverage_version = CBM_UNRESOLVED_CALL_COVERAGE_VERSION,
                                         .unresolved_calls_complete = true,
                                         .hash_records_complete = true};
    ASSERT_EQ(cbm_store_coverage_replace_ex(store, project, NULL, 0, &coverage_meta), CBM_STORE_OK);

    cbm_node_t hub = {.project = project,
                      .label = "Function",
                      .name = "hub",
                      .qualified_name = "trace-byte-budget.hub",
                      .file_path = "src/hub.c",
                      .start_line = 1,
                      .end_line = 3};
    int64_t hub_id = cbm_store_upsert_node(store, &hub);
    ASSERT_GT(hub_id, 0);

    enum { PREFIX_LEN = 7000 };
    char *long_qn = malloc(PREFIX_LEN + sizeof(".leaf"));
    ASSERT_NOT_NULL(long_qn);
    memset(long_qn, 'p', PREFIX_LEN);
    memcpy(long_qn + PREFIX_LEN, ".leaf", sizeof(".leaf"));
    cbm_node_t leaf = {.project = project,
                       .label = "Function",
                       .name = "leaf",
                       .qualified_name = long_qn,
                       .file_path = "src/leaf.c",
                       .start_line = 4,
                       .end_line = 6};
    int64_t leaf_id = cbm_store_upsert_node(store, &leaf);
    ASSERT_GT(leaf_id, 0);
    cbm_edge_t long_edge = {
        .project = project, .source_id = hub_id, .target_id = leaf_id, .type = "CALLS"};
    ASSERT_GT(cbm_store_insert_edge(store, &long_edge), 0);

    char *tree_response =
        cbm_mcp_handle_tool(srv, "trace_path",
                            "{\"project\":\"trace-byte-budget\",\"function_name\":\"hub\","
                            "\"direction\":\"outbound\",\"max_output_tokens\":10000}");
    char *tree = extract_text_content(tree_response);
    ASSERT_NOT_NULL(tree);
    /* One long row is smaller when emitted directly than behind a one-entry
     * group. The complete identifier is still present and never byte-sliced. */
    char *long_prefix = cbm_strndup(long_qn, PREFIX_LEN);
    ASSERT_NOT_NULL(long_prefix);
    ASSERT_NOT_NULL(strstr(tree, long_qn));
    ASSERT_NOT_NULL(strstr(tree, "(cols: qn hop)"));
    ASSERT_NULL(strstr(tree, "qn = group prefix"));

    char *json_response = cbm_mcp_handle_tool(
        srv, "trace_path",
        "{\"project\":\"trace-byte-budget\",\"function_name\":\"hub\","
        "\"direction\":\"outbound\",\"max_output_tokens\":10000,\"format\":\"json\"}");
    char *json = extract_text_content(json_response);
    ASSERT_NOT_NULL(json);
    yyjson_doc *doc = yyjson_read(json, strlen(json), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *callees = yyjson_obj_get(yyjson_doc_get_root(doc), "callees");
    yyjson_val *groups = callees ? yyjson_obj_get(callees, "groups") : NULL;
    yyjson_val *group = groups ? yyjson_arr_get(groups, 0) : NULL;
    yyjson_val *rows = group ? yyjson_obj_get(group, "rows") : NULL;
    yyjson_val *row = rows ? yyjson_arr_get(rows, 0) : NULL;
    const char *prefix = group ? yyjson_get_str(yyjson_obj_get(group, "qn_prefix")) : NULL;
    const char *name = row ? yyjson_get_str(yyjson_arr_get(row, 0)) : NULL;
    ASSERT_NOT_NULL(prefix);
    ASSERT_NOT_NULL(name);
    char *reconstructed = malloc(strlen(prefix) + strlen(name) + 2U);
    ASSERT_NOT_NULL(reconstructed);
    snprintf(reconstructed, strlen(prefix) + strlen(name) + 2U, "%s.%s", prefix, name);
    ASSERT_STR_EQ(reconstructed, long_qn);
    free(reconstructed);
    yyjson_doc_free(doc);

    /* A zero-row hard floor still reports what exists and how to continue.
     * It must never mint a cursor from a row that was not actually returned. */
    const char *floor_formats[] = {"tree", "json"};
    for (size_t i = 0; i < sizeof(floor_formats) / sizeof(floor_formats[0]); i++) {
        char floor_args[256];
        snprintf(floor_args, sizeof(floor_args),
                 "{\"project\":\"trace-byte-budget\",\"function_name\":\"hub\","
                 "\"direction\":\"outbound\",\"max_output_tokens\":128,\"format\":\"%s\"}",
                 floor_formats[i]);
        char *floor_response = cbm_mcp_handle_tool(srv, "trace_path", floor_args);
        char *floor = extract_text_content(floor_response);
        ASSERT_NOT_NULL(floor);
        ASSERT_TRUE(strlen(floor) <= 512U);
        ASSERT_NULL(strstr(floor, long_prefix));
        if (strcmp(floor_formats[i], "json") == 0) {
            yyjson_doc *floor_doc = yyjson_read(floor, strlen(floor), 0);
            ASSERT_NOT_NULL(floor_doc);
            yyjson_val *floor_root = yyjson_doc_get_root(floor_doc);
            ASSERT_EQ(yyjson_get_int(yyjson_obj_get(floor_root, "callees_total")), 1);
            ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(floor_root, "callees_total_relation")),
                          "eq");
            ASSERT_TRUE(yyjson_get_bool(yyjson_obj_get(floor_root, "has_more")));
            ASSERT_TRUE(
                yyjson_get_bool(yyjson_obj_get(floor_root, "continuation_requires_higher_budget")));
            ASSERT_TRUE(
                yyjson_get_bool(yyjson_obj_get(floor_root, "output_budget_floor_exceeded")));
            ASSERT_NULL(yyjson_obj_get(floor_root, "next_cursor"));
            yyjson_doc_free(floor_doc);
        } else {
            ASSERT_NOT_NULL(strstr(floor, "callees_total: 1"));
            ASSERT_NOT_NULL(strstr(floor, "callees_total_relation: eq"));
            ASSERT_NOT_NULL(strstr(floor, "has_more: true"));
            ASSERT_NOT_NULL(strstr(floor, "continuation_requires_higher_budget: true"));
            ASSERT_NOT_NULL(strstr(floor, "output_budget_floor_exceeded: true"));
            ASSERT_NULL(strstr(floor, "next: "));
        }
        free(floor);
        free(floor_response);
    }
    free(json);
    free(json_response);
    free(tree);
    free(tree_response);
    free(long_prefix);
    free(long_qn);
    cbm_mcp_server_free(srv);
    PASS();
}

/* A cursor identifies graph position, not presentation budget. Page one can
 * fit a short row, while page two's first identity needs a higher budget. The
 * hard floor emits no fabricated cursor, but retrying the original watermark
 * with more max_output_tokens must resume successfully instead of failing a
 * cursor-params hash check or replaying page one. */
TEST(tool_trace_cursor_survives_output_budget_increase) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);
    const char *project = "trace-budget-cursor";
    cbm_mcp_server_set_project(srv, project);
    ASSERT_EQ(cbm_store_upsert_project(store, project, "/tmp/trace-budget-cursor"), CBM_STORE_OK);
    cbm_node_t hub = {.project = project,
                      .label = "Function",
                      .name = "hub",
                      .qualified_name = "trace-budget-cursor.hub",
                      .file_path = "src/hub.c",
                      .start_line = 1,
                      .end_line = 2,
                      .properties_json = "{\"self_recursive\":true}"};
    cbm_node_t short_node = {.project = project,
                             .label = "Function",
                             .name = "short_row",
                             .qualified_name = "trace-budget-cursor.short_row",
                             .file_path = "src/short.c",
                             .start_line = 3,
                             .end_line = 4};
    int64_t hub_id = cbm_store_upsert_node(store, &hub);
    int64_t short_id = cbm_store_upsert_node(store, &short_node);
    ASSERT_GT(hub_id, 0);
    ASSERT_GT(short_id, hub_id);
    enum { LONG_PREFIX = 3000 };
    char *long_qn = malloc(LONG_PREFIX + sizeof(".long_row"));
    ASSERT_NOT_NULL(long_qn);
    memset(long_qn, 'q', LONG_PREFIX);
    memcpy(long_qn + LONG_PREFIX, ".long_row", sizeof(".long_row"));
    cbm_node_t long_node = {.project = project,
                            .label = "Function",
                            .name = "long_row",
                            .qualified_name = long_qn,
                            .file_path = "src/long.c",
                            .start_line = 5,
                            .end_line = 6};
    int64_t long_id = cbm_store_upsert_node(store, &long_node);
    ASSERT_GT(long_id, short_id);
    cbm_edge_t short_edge = {
        .project = project, .source_id = hub_id, .target_id = short_id, .type = "CALLS"};
    cbm_edge_t long_edge = {
        .project = project, .source_id = hub_id, .target_id = long_id, .type = "CALLS"};
    ASSERT_GT(cbm_store_insert_edge(store, &short_edge), 0);
    ASSERT_GT(cbm_store_insert_edge(store, &long_edge), 0);

    char *response =
        cbm_mcp_handle_tool(srv, "trace_path",
                            "{\"project\":\"trace-budget-cursor\",\"function_name\":\"hub\","
                            "\"direction\":\"outbound\",\"limit\":1,\"max_output_tokens\":256,"
                            "\"format\":\"json\"}");
    char *inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"self_recursive\":true"));
    ASSERT_NOT_NULL(strstr(inner, "\"self_call_policy\":\"omitted\""));
    ASSERT_NOT_NULL(strstr(inner, "short_row"));
    yyjson_doc *doc = yyjson_read(inner, strlen(inner), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *next_value = yyjson_obj_get(yyjson_doc_get_root(doc), "next_cursor");
    ASSERT_NOT_NULL(next_value);
    char *cursor = strdup(yyjson_get_str(next_value));
    ASSERT_NOT_NULL(cursor);
    yyjson_doc_free(doc);
    free(inner);
    free(response);

    char args[768];
    snprintf(args, sizeof(args),
             "{\"project\":\"%s\",\"function_name\":\"hub\","
             "\"direction\":\"outbound\",\"limit\":1,\"max_output_tokens\":128,"
             "\"format\":\"json\",\"cursor\":\"%s\"}",
             project, cursor);
    response = cbm_mcp_handle_tool(srv, "trace_path", args);
    inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"self_recursive\":true"));
    ASSERT_NOT_NULL(strstr(inner, "\"self_call_policy\":\"omitted\""));
    ASSERT_NULL(strstr(inner, "cursor_params_mismatch"));
    ASSERT_NULL(strstr(inner, long_qn));
    doc = yyjson_read(inner, strlen(inner), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *floor = yyjson_doc_get_root(doc);
    ASSERT_TRUE(yyjson_get_bool(yyjson_obj_get(floor, "continuation_requires_higher_budget")));
    ASSERT_NULL(yyjson_obj_get(floor, "next_cursor"));
    yyjson_doc_free(doc);
    free(inner);
    free(response);

    snprintf(args, sizeof(args),
             "{\"project\":\"%s\",\"function_name\":\"hub\","
             "\"direction\":\"outbound\",\"limit\":1,\"max_output_tokens\":2000,"
             "\"format\":\"json\",\"cursor\":\"%s\"}",
             project, cursor);
    response = cbm_mcp_handle_tool(srv, "trace_path", args);
    inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "\"self_recursive\":true"));
    ASSERT_NOT_NULL(strstr(inner, "\"self_call_policy\":\"omitted\""));
    ASSERT_NULL(strstr(inner, "cursor_params_mismatch"));
    ASSERT_NULL(strstr(inner, "short_row"));
    doc = yyjson_read(inner, strlen(inner), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *callees = yyjson_obj_get(yyjson_doc_get_root(doc), "callees");
    ASSERT_NOT_NULL(callees);
    const char *long_prefix_out = NULL;
    yyjson_val *long_row = trace_grouped_row_named(callees, "long_row", &long_prefix_out);
    ASSERT_NOT_NULL(long_row);
    ASSERT_NOT_NULL(long_prefix_out);
    size_t reconstructed_cap = strlen(long_prefix_out) + sizeof(".long_row");
    char *reconstructed = malloc(reconstructed_cap);
    ASSERT_NOT_NULL(reconstructed);
    snprintf(reconstructed, reconstructed_cap, "%s.long_row", long_prefix_out);
    ASSERT_STR_EQ(reconstructed, long_qn);
    free(reconstructed);
    yyjson_doc_free(doc);
    free(inner);
    free(response);
    free(cursor);
    free(long_qn);
    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_trace_budget_drops_huge_optional_args_before_graph_row) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    const char *project = "trace-args-budget";
    cbm_mcp_server_set_project(srv, project);
    ASSERT_EQ(cbm_store_upsert_project(store, project, "/tmp/trace-args-budget"), CBM_STORE_OK);
    cbm_node_t caller = {.project = project,
                         .label = "Function",
                         .name = "caller",
                         .qualified_name = "trace-args-budget.caller",
                         .file_path = "src/caller.c",
                         .start_line = 1,
                         .end_line = 3};
    cbm_node_t callee = {.project = project,
                         .label = "Function",
                         .name = "callee",
                         .qualified_name = "trace-args-budget.callee",
                         .file_path = "src/callee.c",
                         .start_line = 4,
                         .end_line = 6};
    int64_t caller_id = cbm_store_upsert_node(store, &caller);
    int64_t callee_id = cbm_store_upsert_node(store, &callee);
    ASSERT_GT(caller_id, 0);
    ASSERT_GT(callee_id, 0);
    enum { ARG_BYTES = 40000 };
    char *properties = malloc(ARG_BYTES + 32U);
    ASSERT_NOT_NULL(properties);
    memcpy(properties, "{\"args\":[\"", 10U);
    memset(properties + 10U, 'x', ARG_BYTES);
    memcpy(properties + 10U + ARG_BYTES, "\"]}", 4U);
    properties[14U + ARG_BYTES] = '\0';
    cbm_edge_t edge = {.project = project,
                       .source_id = caller_id,
                       .target_id = callee_id,
                       .type = "CALLS",
                       .properties_json = properties};
    ASSERT_GT(cbm_store_insert_edge(store, &edge), 0);
    for (int i = 0; i < 20; i++) {
        char name[32];
        char qualified_name[96];
        snprintf(name, sizeof(name), "extra_%d", i);
        snprintf(qualified_name, sizeof(qualified_name), "trace-args-budget.%s", name);
        cbm_node_t extra = {.project = project,
                            .label = "Function",
                            .name = name,
                            .qualified_name = qualified_name,
                            .file_path = "src/extra.c",
                            .start_line = 10 + i,
                            .end_line = 11 + i};
        int64_t extra_id = cbm_store_upsert_node(store, &extra);
        ASSERT_GT(extra_id, 0);
        cbm_edge_t extra_edge = {
            .project = project, .source_id = caller_id, .target_id = extra_id, .type = "CALLS"};
        ASSERT_GT(cbm_store_insert_edge(store, &extra_edge), 0);
    }

    char *response =
        cbm_mcp_handle_tool(srv, "trace_path",
                            "{\"project\":\"trace-args-budget\",\"function_name\":\"caller\","
                            "\"direction\":\"outbound\",\"mode\":\"data_flow\","
                            "\"risk_labels\":true,\"include_evidence\":true,"
                            "\"max_output_tokens\":256,\"format\":\"json\"}");
    char *inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    ASSERT_TRUE(strlen(inner) <= 1024U);
    ASSERT_NOT_NULL(strstr(inner, "trace-args-budget"));
    ASSERT_NOT_NULL(strstr(inner, "optional_fields_omitted"));
    ASSERT_NULL(strstr(inner, "xxxxxxxxxxxxxxxx"));
    yyjson_doc *doc = yyjson_read(inner, strlen(inner), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *callees = yyjson_obj_get(root, "callees");
    ASSERT_NOT_NULL(callees);
    ASSERT_NOT_NULL(trace_grouped_row_named(callees, "callee", NULL));
    yyjson_val *has_more = yyjson_obj_get(root, "has_more");
    ASSERT_NOT_NULL(has_more);
    yyjson_val *next_cursor = yyjson_obj_get(root, "next_cursor");
    if (yyjson_get_bool(has_more)) {
        ASSERT_NOT_NULL(next_cursor);
    } else {
        ASSERT_NULL(next_cursor);
    }
    yyjson_val *omitted = yyjson_obj_get(root, "omitted_optional_fields");
    ASSERT_NOT_NULL(omitted);
    ASSERT_EQ(yyjson_arr_size(omitted), 4);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_arr_get(omitted, 0)), "risk");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_arr_get(omitted, 1)), "args");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_arr_get(omitted, 2)), "strategy");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_arr_get(omitted, 3)), "confidence");
    yyjson_doc_free(doc);

    free(inner);
    free(response);
    free(properties);
    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_trace_reports_engine_saturation_as_lower_bound) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    const char *project = "trace-engine-cap";
    cbm_mcp_server_set_project(srv, project);
    ASSERT_EQ(cbm_store_upsert_project(store, project, "/tmp/trace-engine-cap"), CBM_STORE_OK);
    cbm_coverage_meta_t coverage_meta = {.generation = "fixture",
                                         .index_mode = "full",
                                         .recorded_at = "2026-09-24T00:00:00Z",
                                         .recording_status = "complete",
                                         .coverage_version = CBM_UNRESOLVED_CALL_COVERAGE_VERSION,
                                         .unresolved_calls_complete = true,
                                         .hash_records_complete = true};
    ASSERT_EQ(cbm_store_coverage_replace_ex(store, project, NULL, 0, &coverage_meta), CBM_STORE_OK);
    cbm_node_t hub = {.project = project,
                      .label = "Function",
                      .name = "hub",
                      .qualified_name = "trace-engine-cap.hub",
                      .file_path = "src/hub.c",
                      .start_line = 1,
                      .end_line = 3};
    int64_t hub_id = cbm_store_upsert_node(store, &hub);
    ASSERT_GT(hub_id, 0);
    ASSERT_EQ(cbm_store_begin(store), CBM_STORE_OK);
    for (int i = 0; i < 5001; i++) {
        char name[32];
        char qualified_name[64];
        snprintf(name, sizeof(name), "callee_%04d", i);
        snprintf(qualified_name, sizeof(qualified_name), "trace-engine-cap.%s", name);
        char *oversized_qn = NULL;
        const char *node_qn = qualified_name;
        if (i == 0) {
            oversized_qn = malloc(7000U + sizeof(".callee_0000"));
            ASSERT_NOT_NULL(oversized_qn);
            memset(oversized_qn, 'q', 7000U);
            memcpy(oversized_qn + 7000U, ".callee_0000", sizeof(".callee_0000"));
            node_qn = oversized_qn;
        }
        cbm_node_t node = {.project = project,
                           .label = "Function",
                           .name = name,
                           .qualified_name = node_qn,
                           .file_path = "src/callees.c",
                           .start_line = i + 1,
                           .end_line = i + 2};
        int64_t node_id = cbm_store_upsert_node(store, &node);
        free(oversized_qn);
        ASSERT_GT(node_id, 0);
        cbm_edge_t edge = {
            .project = project, .source_id = hub_id, .target_id = node_id, .type = "CALLS"};
        ASSERT_GT(cbm_store_insert_edge(store, &edge), 0);
    }
    ASSERT_EQ(cbm_store_commit(store), CBM_STORE_OK);

    char *response =
        cbm_mcp_handle_tool(srv, "trace_path",
                            "{\"project\":\"trace-engine-cap\",\"function_name\":\"hub\","
                            "\"direction\":\"outbound\",\"depth\":1,\"limit\":5000,"
                            "\"max_output_tokens\":100000,\"format\":\"json\"}");
    char *inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    yyjson_doc *doc = yyjson_read(inner, strlen(inner), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *root = yyjson_doc_get_root(doc);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(root, "callees_total")), 5000);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(root, "callees_total_relation")), "gte");
    ASSERT_TRUE(yyjson_get_bool(yyjson_obj_get(root, "engine_saturated")));
    ASSERT_TRUE(yyjson_get_bool(yyjson_obj_get(root, "truncated")));
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(root, "truncation_reason")), "engine_limit");
    ASSERT_FALSE(yyjson_get_bool(yyjson_obj_get(root, "has_more")));
    ASSERT_NULL(yyjson_obj_get(root, "next_cursor"));
    yyjson_doc_free(doc);
    free(inner);
    free(response);

    /* The hard floor preserves the engine's lower-bound relation while
     * withholding the oversized first identity and any self-loop cursor. */
    response = cbm_mcp_handle_tool(srv, "trace_path",
                                   "{\"project\":\"trace-engine-cap\",\"function_name\":\"hub\","
                                   "\"direction\":\"outbound\",\"depth\":1,\"limit\":5000,"
                                   "\"max_output_tokens\":128,\"format\":\"json\"}");
    inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    ASSERT_TRUE(strlen(inner) <= 512U);
    doc = yyjson_read(inner, strlen(inner), 0);
    ASSERT_NOT_NULL(doc);
    root = yyjson_doc_get_root(doc);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(root, "callees_total")), 5000);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(root, "callees_total_relation")), "gte");
    ASSERT_TRUE(yyjson_get_bool(yyjson_obj_get(root, "has_more")));
    ASSERT_TRUE(yyjson_get_bool(yyjson_obj_get(root, "continuation_requires_higher_budget")));
    ASSERT_TRUE(yyjson_get_bool(yyjson_obj_get(root, "output_budget_floor_exceeded")));
    ASSERT_NULL(yyjson_obj_get(root, "next_cursor"));
    yyjson_doc_free(doc);
    free(inner);
    free(response);
    cbm_mcp_server_free(srv);
    PASS();
}

TEST(store_bfs_edge_data_is_skippable_and_bounded) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    const char *project = "trace-edge-budget";
    cbm_mcp_server_set_project(srv, project);
    ASSERT_EQ(cbm_store_upsert_project(store, project, "/tmp/trace-edge-budget"), CBM_STORE_OK);

    cbm_node_t hub = {.project = project,
                      .label = "Function",
                      .name = "hub",
                      .qualified_name = "trace-edge-budget.hub",
                      .file_path = "src/hub.c",
                      .start_line = 1,
                      .end_line = 3};
    int64_t hub_id = cbm_store_upsert_node(store, &hub);
    ASSERT_GT(hub_id, 0);
    for (int i = 0; i < 2; i++) {
        char name[24];
        char qualified_name[64];
        snprintf(name, sizeof(name), "callee_%d", i);
        snprintf(qualified_name, sizeof(qualified_name), "trace-edge-budget.%s", name);
        cbm_node_t node = {.project = project,
                           .label = "Function",
                           .name = name,
                           .qualified_name = qualified_name,
                           .file_path = "src/callee.c",
                           .start_line = i + 1,
                           .end_line = i + 2};
        int64_t node_id = cbm_store_upsert_node(store, &node);
        ASSERT_GT(node_id, 0);
        cbm_edge_t edge = {
            .project = project, .source_id = hub_id, .target_id = node_id, .type = "CALLS"};
        ASSERT_GT(cbm_store_insert_edge(store, &edge), 0);
    }

    const char *types[] = {"CALLS"};
    cbm_traverse_result_t traversal = {0};
    ASSERT_EQ(
        cbm_store_bfs_with_edge_limit(store, hub_id, "outbound", types, 1, 1, 10, 0, &traversal),
        CBM_STORE_OK);
    ASSERT_EQ(traversal.visited_count, 2);
    ASSERT_EQ(traversal.edge_count, 0);
    ASSERT_FALSE(traversal.edges_truncated);
    cbm_store_traverse_free(&traversal);

    memset(&traversal, 0, sizeof(traversal));
    ASSERT_EQ(
        cbm_store_bfs_with_edge_limit(store, hub_id, "outbound", types, 1, 1, 10, 1, &traversal),
        CBM_STORE_OK);
    ASSERT_EQ(traversal.visited_count, 2);
    ASSERT_EQ(traversal.edge_count, 1);
    ASSERT_TRUE(traversal.edges_truncated);
    ASSERT_FALSE(traversal.truncated);
    cbm_store_traverse_free(&traversal);

    cbm_mcp_server_free(srv);
    PASS();
}

/* Regression: when same-named nodes differ in rank, trace must pick the real
 * definition (callable, larger body) — NOT nodes[0]. The Module is inserted
 * first; if trace took nodes[0] the outbound trace would be empty. */
TEST(tool_trace_call_path_prefers_definition) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "pref-proj";
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/pref");
    /* nodes[0]: the WRONG match (a Module, tiny span), inserted first. */
    cbm_node_t wrong = {.project = proj,
                        .label = "Module",
                        .name = "dup",
                        .qualified_name = "pref-proj.dup",
                        .file_path = "dup.x",
                        .start_line = 1,
                        .end_line = 1};
    /* the real definition: a Function with a body. */
    cbm_node_t def = {.project = proj,
                      .label = "Function",
                      .name = "dup",
                      .qualified_name = "pref-proj.src.dup",
                      .file_path = "src/dup.c",
                      .start_line = 10,
                      .end_line = 50};
    cbm_node_t callee = {.project = proj,
                         .label = "Function",
                         .name = "callee",
                         .qualified_name = "pref-proj.src.callee",
                         .file_path = "src/dup.c",
                         .start_line = 60,
                         .end_line = 70};
    ASSERT_GT(cbm_store_upsert_node(st, &wrong), 0);
    int64_t id_def = cbm_store_upsert_node(st, &def);
    int64_t id_callee = cbm_store_upsert_node(st, &callee);
    ASSERT_GT(id_def, 0);
    ASSERT_GT(id_callee, 0);
    cbm_edge_t e = {.project = proj, .source_id = id_def, .target_id = id_callee, .type = "CALLS"};
    cbm_store_insert_edge(st, &e);

    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":62,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"trace_call_path\",\"arguments\":{\"function_name\":\"dup\","
             "\"project\":\"pref-proj\",\"direction\":\"outbound\"}}}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NULL(strstr(inner, "ambiguous"));
    /* picked the Function definition -> its outbound CALLS edge to "callee" shows */
    ASSERT_NOT_NULL(strstr(inner, "callee"));
    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_trace_call_path_resolves_partial_qualified_name) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "partial-qn-proj";
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/partial-qn-proj");
    cbm_node_t run = {.project = proj,
                      .label = "Method",
                      .name = "run",
                      .qualified_name = "partial-qn-proj.src.process.JobRunner.run",
                      .file_path = "src/process.cpp",
                      .start_line = 1,
                      .end_line = 10};
    cbm_node_t other = {.project = proj,
                        .label = "Method",
                        .name = "run",
                        .qualified_name = "partial-qn-proj.src.other.Other.run",
                        .file_path = "src/other.cpp",
                        .start_line = 1,
                        .end_line = 5};
    cbm_node_t spawn = {.project = proj,
                        .label = "Function",
                        .name = "spawn_child",
                        .qualified_name = "partial-qn-proj.src.process.spawn_child",
                        .file_path = "src/process.cpp",
                        .start_line = 20,
                        .end_line = 30};
    int64_t id_run = cbm_store_upsert_node(st, &run);
    ASSERT_GT(cbm_store_upsert_node(st, &other), 0);
    int64_t id_spawn = cbm_store_upsert_node(st, &spawn);
    ASSERT_GT(id_run, 0);
    ASSERT_GT(id_spawn, 0);
    cbm_edge_t e = {.project = proj, .source_id = id_run, .target_id = id_spawn, .type = "CALLS"};
    cbm_store_insert_edge(st, &e);
    char *resp = cbm_mcp_handle_tool(srv, "trace_call_path",
                                     "{\"function_name\":\"JobRunner.run\",\"project\":\"partial-"
                                     "qn-proj\",\"direction\":\"outbound\"}");
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "spawn_child"));
    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_trace_call_path_resolves_cpp_scoped_name) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "scoped-name-proj";
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/scoped-name-proj");
    cbm_node_t run = {.project = proj,
                      .label = "Method",
                      .name = "run",
                      .qualified_name = "scoped-name-proj.src.process.JobRunner.run",
                      .file_path = "src/process.cpp",
                      .start_line = 1,
                      .end_line = 10};
    cbm_node_t other = {.project = proj,
                        .label = "Method",
                        .name = "run",
                        .qualified_name = "scoped-name-proj.src.other.Other.run",
                        .file_path = "src/other.cpp",
                        .start_line = 1,
                        .end_line = 5};
    cbm_node_t spawn = {.project = proj,
                        .label = "Function",
                        .name = "spawn_child",
                        .qualified_name = "scoped-name-proj.src.process.spawn_child",
                        .file_path = "src/process.cpp",
                        .start_line = 20,
                        .end_line = 30};
    int64_t id_run = cbm_store_upsert_node(st, &run);
    ASSERT_GT(cbm_store_upsert_node(st, &other), 0);
    int64_t id_spawn = cbm_store_upsert_node(st, &spawn);
    ASSERT_GT(id_run, 0);
    ASSERT_GT(id_spawn, 0);
    cbm_edge_t e = {.project = proj, .source_id = id_run, .target_id = id_spawn, .type = "CALLS"};
    cbm_store_insert_edge(st, &e);
    char *resp = cbm_mcp_handle_tool(srv, "trace_call_path",
                                     "{\"function_name\":\"JobRunner::run\",\"project\":\"scoped-"
                                     "name-proj\",\"direction\":\"outbound\"}");
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "spawn_child"));
    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_get_code_snippet_path_input_points_to_file_outline) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "snippet-path-proj";
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/snippet-path-proj");
    cbm_node_t fn = {.project = proj,
                     .label = "Function",
                     .name = "spawn_child",
                     .qualified_name = "snippet-path-proj.src.process.spawn_child",
                     .file_path = "src/process.cpp",
                     .start_line = 1,
                     .end_line = 5};
    ASSERT_GT(cbm_store_upsert_node(st, &fn), 0);
    char *resp = cbm_mcp_handle_tool(
        srv, "get_code_snippet",
        "{\"qualified_name\":\"src/process.cpp\",\"project\":\"snippet-path-proj\"}");
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "get_file_outline"));
    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    PASS();
}

/* Leak regression: trace_path by a qualified name resolves only through the
 * qualified_name fallback. The bare-name lookup that precedes it returns a
 * heap array even for zero rows (find_nodes_generic allocates its initial
 * capacity up front), and the fallback used to overwrite that pointer —
 * leaking ~1 KB per call. A sanitizer build reports the leak at exit; the
 * assertions pin that this test really takes the fallback path. */
TEST(tool_trace_call_path_qn_fallback_frees_name_miss) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "qnfb-proj";
    const char *qn = "qnfb-proj.src.qnfb_entry";
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/qnfb");
    cbm_node_t entry = {.project = proj,
                        .label = "Function",
                        .name = "qnfb_entry",
                        .qualified_name = qn,
                        .file_path = "src/qnfb.c",
                        .start_line = 1,
                        .end_line = 10};
    cbm_node_t callee = {.project = proj,
                         .label = "Function",
                         .name = "qnfb_callee",
                         .qualified_name = "qnfb-proj.src.qnfb_callee",
                         .file_path = "src/qnfb.c",
                         .start_line = 20,
                         .end_line = 30};
    int64_t id_entry = cbm_store_upsert_node(st, &entry);
    int64_t id_callee = cbm_store_upsert_node(st, &callee);
    ASSERT_GT(id_entry, 0);
    ASSERT_GT(id_callee, 0);
    cbm_edge_t e = {
        .project = proj, .source_id = id_entry, .target_id = id_callee, .type = "CALLS"};
    cbm_store_insert_edge(st, &e);

    /* Precondition: the qualified name is NOT a bare name, so the handler's
     * first lookup misses and the fallback is the only way to resolve it. */
    cbm_node_t *by_name = NULL;
    int by_name_count = -1;
    ASSERT_EQ(cbm_store_find_nodes_by_name(st, proj, qn, &by_name, &by_name_count), CBM_STORE_OK);
    ASSERT_EQ(by_name_count, 0);
    cbm_store_free_nodes(by_name, by_name_count);

    char *resp = cbm_mcp_server_handle(
        srv,
        "{\"jsonrpc\":\"2.0\",\"id\":63,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"trace_call_path\",\"arguments\":{\"function_name\":"
        "\"qnfb-proj.src.qnfb_entry\",\"project\":\"qnfb-proj\",\"direction\":\"outbound\"}}}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NULL(strstr(inner, "function not found"));
    /* resolved through the fallback -> its outbound CALLS edge shows */
    ASSERT_NOT_NULL(strstr(inner, "qnfb_callee"));
    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    PASS();
}

/* CONTRACT PIN for the closed strategy vocabulary published by
 * trace_path(include_evidence:true).
 *
 * The indexer records ~20 internal strategy names on CALLS edges and the set
 * grows with every language added. We publish a CLASS, not the raw name, so a
 * resolver rename cannot silently change a user-visible field. This test is
 * what keeps that promise honest: every strategy production can emit must land
 * in a known class. Adding lsp_foo_dispatch passes automatically; introducing a
 * genuinely new KIND of resolution fails HERE and forces a deliberate decision
 * about the public contract instead of leaking an internal name. */
TEST(trace_evidence_strategy_class_vocabulary_is_closed) {
    /* Every strategy the C, C++, C# and Rust resolvers write (internal/cbm/lsp,
     * lsp_resolve.h, pass_parallel.c). */
    static const char *const lsp[] = {"lsp_direct",
                                      "lsp_base_dispatch",
                                      "lsp_virtual_dispatch",
                                      "lsp_implicit_this",
                                      "lsp_type_dispatch",
                                      "lsp_smart_ptr_dispatch",
                                      "lsp_method_dispatch",
                                      "lsp_trait_dispatch",
                                      "lsp_bound_dispatch",
                                      "lsp_deref_dispatch",
                                      "lsp_prelude_trait",
                                      "lsp_trait_ufcs",
                                      "lsp_ufcs",
                                      "lsp_operator_trait",
                                      "lsp_operator",
                                      "lsp_operator_adl",
                                      "lsp_adl",
                                      "lsp_constructor",
                                      "lsp_copy_constructor",
                                      "lsp_destructor",
                                      "lsp_conversion",
                                      "lsp_template",
                                      "lsp_template_instantiation",
                                      "lsp_scoped",
                                      "lsp_func_ptr",
                                      "lsp_dll_resolve",
                                      "lsp_callable_alias",
                                      "lsp_callable_value",
                                      "lsp_callable_value_reference",
                                      "lsp_field_access",
                                      "lsp_cross_crate",
                                      "lsp_short_name_unique",
                                      "lsp_mod_decl",
                                      "lsp_macro"};
    for (size_t i = 0; i < sizeof(lsp) / sizeof(lsp[0]); i++) {
        const char *cls = cbm_mcp_edge_strategy_class(lsp[i]);
        ASSERT_NOT_NULL(cls);
        ASSERT_STR_EQ(cls, "lsp");
    }
    /* The engine that resolves by its own language's rules: C#. */
    static const char *const lang[] = {
        "cs_method_typed",     "cs_static_typed",     "cs_self_method",
        "cs_inherited_method", "cs_method_inherited", "cs_extension_method",
        "cs_using_static",     "cs_namespace_func",   "cs_ctor",
        "cs_ctor_synthetic"};
    for (size_t i = 0; i < sizeof(lang) / sizeof(lang[0]); i++) {
        const char *cls = cbm_mcp_edge_strategy_class(lang[i]);
        ASSERT_NOT_NULL(cls);
        ASSERT_STR_EQ(cls, "language_rule");
    }
    /* Name and shape matches. Also the C# engine's last resort:
     * cs_free_func_fallback takes any free function of that short name in the
     * registry, scored by a shared module prefix: a name guess, not a rule of
     * the language, so it is the one cs_ name that is not a language rule. */
    static const char *const heur[] = {"callee_suffix", "field_type_hint", "unique_name",
                                       "cs_free_func_fallback"};
    for (size_t i = 0; i < sizeof(heur) / sizeof(heur[0]); i++) {
        const char *cls = cbm_mcp_edge_strategy_class(heur[i]);
        ASSERT_NOT_NULL(cls);
        ASSERT_STR_EQ(cls, "heuristic");
    }
    /* A failed LSP resolution is reported as unresolved, not as "lsp" — the
     * caller's question is whether the edge is trustworthy, and "we tried LSP
     * and it did not resolve" answers no. */
    ASSERT_STR_EQ(cbm_mcp_edge_strategy_class("lsp_unresolved"), "unresolved");
    ASSERT_STR_EQ(cbm_mcp_edge_strategy_class("unknown"), "unresolved");
    /* Only a NULL/empty strategy is unclassified — an unmapped non-empty value
     * must never silently disappear from the output. */
    ASSERT_NULL(cbm_mcp_edge_strategy_class(NULL));
    ASSERT_NULL(cbm_mcp_edge_strategy_class(""));
    ASSERT_STR_EQ(cbm_mcp_edge_strategy_class("some_future_resolver"), "heuristic");
    PASS();
}

/* A confidence the code cannot read must be reported as "not recorded", not
 * as a recorded zero.
 *
 * The emitter reserves ev_conf < 0 for "no confidence on this edge" and
 * prints "-" (text) or null (json). The reader set ev_conf with
 * strtod(colon + 1, NULL), and strtod answers 0.0 for text it cannot read --
 * so a malformed value passed the ev_conf >= 0.0 test and printed 0.00, the
 * one value the surrounding code goes out of its way to keep meaningful.
 * A caller then cannot tell "the resolver was certain this is wrong" from
 * "nobody wrote a number here". */
TEST(tool_trace_path_unreadable_confidence_reports_not_recorded) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "badconf-proj";
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/badconf");
    cbm_node_t caller = {.project = proj,
                         .label = "Function",
                         .name = "caller",
                         .qualified_name = "badconf-proj.src.caller",
                         .file_path = "src/a.c",
                         .start_line = 1,
                         .end_line = 5};
    cbm_node_t callee = {.project = proj,
                         .label = "Function",
                         .name = "target",
                         .qualified_name = "badconf-proj.src.target",
                         .file_path = "src/a.c",
                         .start_line = 10,
                         .end_line = 20};
    int64_t id_caller = cbm_store_upsert_node(st, &caller);
    int64_t id_callee = cbm_store_upsert_node(st, &callee);
    ASSERT_GT(id_caller, 0);
    ASSERT_GT(id_callee, 0);
    /* The strategy reads fine; only the confidence is malformed. */
    cbm_edge_t e = {.project = proj,
                    .source_id = id_caller,
                    .target_id = id_callee,
                    .type = "CALLS",
                    .properties_json = "{\"callee\":\"target\",\"confidence\":null,"
                                       "\"strategy\":\"lsp_trait_dispatch\",\"candidates\":1}"};
    ASSERT_GT(cbm_store_insert_edge(st, &e), 0);

    char *ev = cbm_mcp_server_handle(
        srv,
        "{\"jsonrpc\":\"2.0\",\"id\":93,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"trace_path\",\"arguments\":{\"function_name\":\"caller\","
        "\"project\":\"badconf-proj\",\"direction\":\"outbound\",\"include_evidence\":true}}}");
    ASSERT_NOT_NULL(ev);
    char *ev_txt = extract_text_content(ev);
    ASSERT_NOT_NULL(ev_txt);
    /* Positive controls: the hop and its readable class still come through, so
     * a failure below is about the confidence and not a broken request. */
    ASSERT_NOT_NULL(strstr(ev_txt, "target"));
    ASSERT_NOT_NULL(strstr(ev_txt, "lsp"));
    /* The claim: an unreadable confidence is never published as 0.00. */
    ASSERT_NULL(strstr(ev_txt, "0.00"));
    free(ev_txt);
    free(ev);

    cbm_mcp_server_free(srv);
    PASS();
}

/* Distilled from #559 (@vvenegasv). The indexer already records
 * {strategy, confidence} on every CALLS edge (pass_calls.c:355) and the store
 * reads it back, but no tool ever surfaced it — an agent could see THAT A->B
 * exists, never HOW it was resolved.
 *
 * Binds two things at once: the evidence columns appear only when asked for
 * (default stays lean), and the published value is the CLASS, not the raw
 * internal strategy name. Fails without the production change in both
 * directions — no columns at all before, and "lsp_trait_dispatch" would leak
 * verbatim if the classifier were bypassed. */
TEST(tool_trace_path_evidence_is_opt_in_and_class_mapped) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "ev-proj";
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/ev");
    cbm_node_t caller = {.project = proj,
                         .label = "Function",
                         .name = "caller",
                         .qualified_name = "ev-proj.src.caller",
                         .file_path = "src/a.c",
                         .start_line = 1,
                         .end_line = 5};
    cbm_node_t callee = {.project = proj,
                         .label = "Function",
                         .name = "target",
                         .qualified_name = "ev-proj.src.target",
                         .file_path = "src/a.c",
                         .start_line = 10,
                         .end_line = 20};
    int64_t id_caller = cbm_store_upsert_node(st, &caller);
    int64_t id_callee = cbm_store_upsert_node(st, &callee);
    ASSERT_GT(id_caller, 0);
    ASSERT_GT(id_callee, 0);
    /* Exactly the shape pass_calls.c:355 writes in production. */
    cbm_edge_t e = {.project = proj,
                    .source_id = id_caller,
                    .target_id = id_callee,
                    .type = "CALLS",
                    .properties_json = "{\"callee\":\"target\",\"confidence\":0.95,"
                                       "\"strategy\":\"lsp_trait_dispatch\",\"candidates\":1}"};
    ASSERT_GT(cbm_store_insert_edge(st, &e), 0);

    /* Default: lean. No evidence columns, no strategy anywhere. */
    char *plain = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":91,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"trace_path\",\"arguments\":{\"function_name\":\"caller\","
             "\"project\":\"ev-proj\",\"direction\":\"outbound\"}}}");
    ASSERT_NOT_NULL(plain);
    char *plain_txt = extract_text_content(plain);
    ASSERT_NOT_NULL(plain_txt);
    ASSERT_NOT_NULL(strstr(plain_txt, "target")); /* positive control: the hop IS there */
    ASSERT_NULL(strstr(plain_txt, "lsp"));
    ASSERT_NULL(strstr(plain_txt, "0.95"));
    free(plain_txt);
    free(plain);

    /* Opted in: the class and the confidence appear, the raw name does not. */
    char *ev = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":92,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"trace_path\",\"arguments\":{\"function_name\":\"caller\","
             "\"project\":\"ev-proj\",\"direction\":\"outbound\",\"include_evidence\":true}}}");
    ASSERT_NOT_NULL(ev);
    char *ev_txt = extract_text_content(ev);
    ASSERT_NOT_NULL(ev_txt);
    ASSERT_NOT_NULL(strstr(ev_txt, "target"));
    ASSERT_NOT_NULL(strstr(ev_txt, "lsp"));
    ASSERT_NOT_NULL(strstr(ev_txt, "0.95"));
    /* The internal resolver name must NOT reach the client. */
    ASSERT_NULL(strstr(ev_txt, "lsp_trait_dispatch"));
    free(ev_txt);
    free(ev);

    /* #1542: the same request with format:"json" returned cols ["name","hop"]
     * — include_evidence was implemented on the tree path only, so the callers
     * most likely to ask for structured output were the ones who silently got
     * nothing. The two formats must promise the same fields. */
    char *ev_json = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":93,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"trace_path\",\"arguments\":{\"function_name\":\"caller\","
             "\"project\":\"ev-proj\",\"direction\":\"outbound\",\"include_evidence\":true,"
             "\"format\":\"json\"}}}");
    ASSERT_NOT_NULL(ev_json);
    char *ev_json_txt = extract_text_content(ev_json);
    ASSERT_NOT_NULL(ev_json_txt);
    yyjson_doc *ev_doc = yyjson_read(ev_json_txt, strlen(ev_json_txt), 0);
    ASSERT_NOT_NULL(ev_doc);
    yyjson_val *ev_root = yyjson_doc_get_root(ev_doc);
    yyjson_val *ev_callees = yyjson_obj_get(ev_root, "callees");
    yyjson_val *ev_cols = ev_callees ? yyjson_obj_get(ev_callees, "cols") : NULL;
    ASSERT_NOT_NULL(ev_cols);
    ASSERT_EQ(yyjson_arr_size(ev_cols), 4);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_arr_get(ev_cols, 0)), "name");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_arr_get(ev_cols, 1)), "hop");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_arr_get(ev_cols, 2)), "strategy");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_arr_get(ev_cols, 3)), "confidence");
    yyjson_val *ev_row = trace_grouped_row_named(ev_callees, "target", NULL);
    ASSERT_NOT_NULL(ev_row);
    ASSERT_EQ(yyjson_arr_size(ev_row), yyjson_arr_size(ev_cols));
    ASSERT_STR_EQ(yyjson_get_str(yyjson_arr_get(ev_row, 0)), "target");
    ASSERT_EQ(yyjson_get_int(yyjson_arr_get(ev_row, 1)), 1);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_arr_get(ev_row, 2)), "lsp");
    ASSERT_EQ((int)(yyjson_get_real(yyjson_arr_get(ev_row, 3)) * 100.0), 95);
    ASSERT_NULL(strstr(ev_json_txt, "lsp_trait_dispatch"));
    yyjson_doc_free(ev_doc);
    free(ev_json_txt);
    free(ev_json);
    cbm_mcp_server_free(srv);
    PASS();
}

/* The evidence classes through the real pipeline, not from planted edges: the
 * C++ engine's answer is published as "lsp", the C# engine's as
 * "language_rule", and neither internal strategy name reaches the client. */
TEST(tool_trace_path_evidence_class_of_indexed_calls) {
    char repo[256];
    char cache[256];
    snprintf(repo, sizeof(repo), "/tmp/cbm-mcp-evidence-XXXXXX");
    snprintf(cache, sizeof(cache), "/tmp/cbm-mcp-evidence-cache-XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(repo));
    ASSERT_NOT_NULL(cbm_mkdtemp(cache));
    char *saved_cache = mcp_test_env_swap("CBM_CACHE_DIR", cache);
    ASSERT_EQ(th_write_file(TH_PATH(repo, "util.cpp"),
                            "struct Util { int helper(int x) { return x; } };\n"
                            "int cpp_run() { Util u; return u.helper(1); }\n"),
              0);
    ASSERT_EQ(th_write_file(TH_PATH(repo, "Shadow.cs"),
                            "namespace N {\n"
                            "  class Gear { public int Turn(int x) { return x; } }\n"
                            "  class Shadow { int CsRun() { var g = new Gear(); "
                            "return g.Turn(2); } }\n}\n"),
              0);
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    char args[1024];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\",\"name\":\"evidence\"}", repo);
    char *out = cbm_mcp_handle_tool(srv, "index_repository", args);
    ASSERT_NOT_NULL(out);
    ASSERT_TRUE(response_contains_json_fragment(out, "\"status\":\"indexed\""));
    free(out);

    static const struct {
        const char *caller;
        const char *callee;
        const char *evidence_class;
    } cases[] = {{"cpp_run", "helper", "lsp"}, {"CsRun", "Turn", "language_rule"}};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        snprintf(args, sizeof(args),
                 "{\"project\":\"evidence\",\"function_name\":\"%s\",\"direction\":\"outbound\","
                 "\"include_evidence\":true,\"format\":\"json\"}",
                 cases[i].caller);
        out = cbm_mcp_handle_tool(srv, "trace_path", args);
        char *text = extract_text_content(out);
        ASSERT_NOT_NULL(text);
        yyjson_doc *doc = yyjson_read(text, strlen(text), 0);
        ASSERT_NOT_NULL(doc);
        yyjson_val *callees = yyjson_obj_get(yyjson_doc_get_root(doc), "callees");
        ASSERT_STR_EQ(yyjson_get_str(yyjson_arr_get(yyjson_obj_get(callees, "cols"), 2)),
                      "strategy");
        yyjson_val *row = trace_grouped_row_named(callees, cases[i].callee, NULL);
        ASSERT_NOT_NULL(row);
        ASSERT_STR_EQ(yyjson_get_str(yyjson_arr_get(row, 2)), cases[i].evidence_class);
        ASSERT_TRUE(yyjson_get_num(yyjson_arr_get(row, 3)) > 0.5);
        ASSERT_NULL(strstr(text, "lsp_"));
        ASSERT_NULL(strstr(text, "cs_method"));
        yyjson_doc_free(doc);
        free(text);
        free(out);
    }
    cbm_mcp_server_free(srv);
    mcp_test_env_restore("CBM_CACHE_DIR", saved_cache);
    th_rmtree(repo);
    th_rmtree(cache);
    PASS();
}

/* Unrelated file evidence must not poison a clean caller's exact outbound
 * count. Inbound checks use their materialized candidate index, so corrupting
 * an unrelated JSON payload after publication must not trigger a full scan. */
TEST(tool_trace_path_reads_only_relevant_unresolved_evidence) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    const char *project = "bounded-trace";
    cbm_mcp_server_set_project(srv, project);
    ASSERT_EQ(cbm_store_upsert_project(store, project, "/tmp/bounded-trace"), CBM_STORE_OK);
    cbm_node_t root = {.project = project,
                       .label = "Function",
                       .name = "run",
                       .qualified_name = "bounded-trace.run",
                       .file_path = "clean.cpp",
                       .start_line = 1,
                       .end_line = 4};
    ASSERT_GT(cbm_store_upsert_node(store, &root), 0);
    ASSERT_EQ(cbm_store_upsert_file_hash(store, project, "unrelated.cpp", "fixture", 0, 0),
              CBM_STORE_OK);
    cbm_coverage_row_t row = {.rel_path = "unrelated.cpp",
                              .kind = "unresolved_calls",
                              .detail = "[{\"caller\":\"bounded-trace.other\",\"leaf\":\"other\","
                                        "\"candidate\":\"bounded-trace.other\"}]"};
    cbm_coverage_meta_t meta = {.generation = "fixture",
                                .index_mode = "full",
                                .recording_status = "complete",
                                .coverage_version = CBM_UNRESOLVED_CALL_COVERAGE_VERSION,
                                .unresolved_calls_complete = true,
                                .hash_records_complete = true};
    ASSERT_EQ(cbm_store_coverage_replace_ex(store, project, &row, 1, &meta), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_exec(store, "UPDATE index_coverage SET detail='broken json' "
                                    "WHERE project='bounded-trace';"),
              CBM_STORE_OK);
    const char *directions[] = {"outbound", "inbound"};
    const char *fields[] = {"callees_total_relation", "callers_total_relation"};
    for (int i = 0; i < 2; i++) {
        char args[256], expected[80];
        snprintf(args, sizeof(args),
                 "{\"project\":\"%s\",\"function_name\":\"run\","
                 "\"direction\":\"%s\",\"format\":\"json\"}",
                 project, directions[i]);
        char *out = cbm_mcp_handle_tool(srv, "trace_path", args);
        ASSERT_NOT_NULL(out);
        snprintf(expected, sizeof(expected), "\"%s\":\"eq\"", fields[i]);
        ASSERT(response_contains_json_fragment(out, expected));
        free(out);
    }
    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_trace_path_truncated_evidence_is_conservative) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    const char *project = "truncated-trace";
    cbm_mcp_server_set_project(srv, project);
    ASSERT_EQ(cbm_store_upsert_project(store, project, "/tmp/truncated-trace"), CBM_STORE_OK);
    cbm_node_t root = {.project = project,
                       .label = "Function",
                       .name = "run",
                       .qualified_name = "truncated-trace.run",
                       .file_path = "clean.cpp",
                       .start_line = 1,
                       .end_line = 4};
    ASSERT_GT(cbm_store_upsert_node(store, &root), 0);
    ASSERT_EQ(cbm_store_upsert_file_hash(store, project, "unrelated.cpp", "fixture", 0, 0),
              CBM_STORE_OK);
    ASSERT_EQ(cbm_store_upsert_file_hash(store, project, "clean.cpp", "fixture", 0, 0),
              CBM_STORE_OK);
    cbm_coverage_meta_t meta = {.generation = "fixture",
                                .index_mode = "full",
                                .recording_status = "complete",
                                .coverage_version = CBM_UNRESOLVED_CALL_COVERAGE_VERSION,
                                .unresolved_calls_complete = true,
                                .hash_records_complete = true};
    const char *details[] = {"[{\"truncated\":true}]", "[null]", "broken json"};
    const char *directions[] = {"outbound", "inbound"};
    const char *fields[] = {"callees_total_relation", "callers_total_relation"};
    for (size_t detail = 0; detail < sizeof(details) / sizeof(details[0]); detail++) {
        for (int relevant = 0; relevant < 2; relevant++) {
            cbm_coverage_row_t row = {.rel_path = relevant ? "clean.cpp" : "unrelated.cpp",
                                      .kind = "unresolved_calls",
                                      .detail = details[detail]};
            ASSERT_EQ(cbm_store_coverage_replace_ex(store, project, &row, 1, &meta), CBM_STORE_OK);
            for (int direction = 0; direction < 2; direction++) {
                char args[256], expected[80];
                snprintf(args, sizeof(args),
                         "{\"project\":\"%s\",\"function_name\":\"run\","
                         "\"direction\":\"%s\",\"format\":\"json\"}",
                         project, directions[direction]);
                char *out = cbm_mcp_handle_tool(srv, "trace_path", args);
                ASSERT_NOT_NULL(out);
                snprintf(expected, sizeof(expected), "\"%s\":\"%s\"", fields[direction],
                         relevant || direction == 1 ? "unknown" : "eq");
                ASSERT(response_contains_json_fragment(out, expected));
                free(out);
            }
        }
    }
    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_trace_path_marks_unresolved_call_totals_unknown) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "unresolved-trace";
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/unresolved-trace");
    cbm_node_t caller = {.project = proj,
                         .label = "Function",
                         .name = "run",
                         .qualified_name = "unresolved-trace.service.run",
                         .file_path = "service.cpp",
                         .start_line = 1,
                         .end_line = 4};
    cbm_node_t callee = {.project = proj,
                         .label = "Function",
                         .name = "buscar",
                         .qualified_name = "unresolved-trace.client.buscar",
                         .file_path = "client.cpp",
                         .start_line = 1,
                         .end_line = 2};
    ASSERT_GT(cbm_store_upsert_node(st, &caller), 0);
    ASSERT_GT(cbm_store_upsert_node(st, &callee), 0);
    ASSERT_EQ(cbm_store_upsert_file_hash(st, proj, "service.cpp", "fixture", 0, 0), CBM_STORE_OK);
    char *out = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":0,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"trace_path\",\"arguments\":{\"project\":"
             "\"unresolved-trace\",\"function_name\":\"run\",\"direction\":\"outbound\","
             "\"format\":\"json\"}}}");
    char *txt = extract_text_content(out);
    ASSERT_NOT_NULL(strstr(txt, "\"callees_total_relation\":\"unknown\""));
    free(txt);
    free(out);
    cbm_coverage_row_t row = {
        .rel_path = "service.cpp",
        .kind = "unresolved_calls",
        .detail = "[{\"caller\":\"unresolved-trace.service.run\",\"leaf\":\"buscar\","
                  "\"start_byte\":42,\"end_byte\":59,\"line\":3,"
                  "\"candidate\":\"unresolved-trace.client.buscar\","
                  "\"reason\":\"method_not_in_registry\"}]"};
    cbm_coverage_meta_t meta = {.generation = "fixture",
                                .index_mode = "full",
                                .recorded_at = "2026-09-24T00:00:00Z",
                                .recording_status = "complete",
                                .coverage_version = CBM_UNRESOLVED_CALL_COVERAGE_VERSION,
                                .unresolved_calls_complete = true,
                                .hash_records_complete = true};
    ASSERT_EQ(cbm_store_coverage_replace_ex(st, proj, &row, 1, &meta), CBM_STORE_OK);

    out = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"trace_path\",\"arguments\":{\"project\":"
             "\"unresolved-trace\",\"function_name\":\"run\",\"direction\":\"outbound\","
             "\"format\":\"json\"}}}");
    txt = extract_text_content(out);
    ASSERT_NOT_NULL(strstr(txt, "\"callees_total_relation\":\"unknown\""));
    free(txt);
    free(out);
    out = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"trace_path\",\"arguments\":{\"project\":"
             "\"unresolved-trace\",\"function_name\":\"buscar\",\"direction\":\"inbound\","
             "\"format\":\"json\"}}}");
    txt = extract_text_content(out);
    ASSERT_NOT_NULL(strstr(txt, "\"callers_total_relation\":\"unknown\""));
    free(txt);
    free(out);
    /* The same leaf in an unrelated module was never a resolver candidate. */
    cbm_node_t unrelated = callee;
    unrelated.qualified_name = "unresolved-trace.other.buscar";
    unrelated.file_path = "other.cpp";
    ASSERT_GT(cbm_store_upsert_node(st, &unrelated), 0);
    out = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":20,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"trace_path\",\"arguments\":{\"project\":"
             "\"unresolved-trace\",\"function_name\":\"unresolved-trace.other.buscar\","
             "\"direction\":\"inbound\",\"format\":\"json\"}}}");
    txt = extract_text_content(out);
    ASSERT_NOT_NULL(strstr(txt, "\"callers_total_relation\":\"eq\""));
    free(txt);
    free(out);
    out = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"check_index_coverage\",\"arguments\":{\"project\":"
             "\"unresolved-trace\",\"paths\":[\"service.cpp\"],\"diagnostics\":\"full\","
             "\"format\":\"json\"}}}");
    txt = extract_text_content(out);
    ASSERT_NOT_NULL(strstr(txt, "\"status\":\"unresolved_calls\""));
    ASSERT_NOT_NULL(strstr(txt, "method_not_in_registry"));
    free(txt);
    free(out);
    out = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"trace_path\",\"arguments\":{\"project\":"
             "\"unresolved-trace\",\"function_name\":\"run\",\"direction\":\"outbound\","
             "\"edge_types\":[\"IMPORTS\"],\"format\":\"json\"}}}");
    txt = extract_text_content(out);
    ASSERT_NOT_NULL(strstr(txt, "\"callees_total_relation\":\"eq\""));
    free(txt);
    free(out);
    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_trace_path_outbound_requires_project_symbol) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "project-symbol-trace";
    cbm_mcp_server_set_project(srv, proj);
    ASSERT_EQ(cbm_store_upsert_project(st, proj, "/tmp/project-symbol-trace"), CBM_STORE_OK);
    cbm_node_t caller = {.project = proj,
                         .label = "Function",
                         .name = "run",
                         .qualified_name = "project-symbol-trace.service.run",
                         .file_path = "service.cpp",
                         .start_line = 1,
                         .end_line = 4};
    cbm_node_t local = {.project = proj,
                        .label = "Function",
                        .name = "buscar",
                        .qualified_name = "project-symbol-trace.client.buscar",
                        .file_path = "client.cpp"};
    cbm_node_t constructor = {.project = proj,
                              .label = "Class",
                              .name = "Cliente",
                              .qualified_name = "project-symbol-trace.client.Cliente",
                              .file_path = "client.cpp"};
    cbm_node_t foreign = {.project = "other-project",
                          .label = "Function",
                          .name = "foreignOnly",
                          .qualified_name = "other-project.client.foreignOnly",
                          .file_path = "client.cpp"};
    ASSERT_GT(cbm_store_upsert_node(st, &caller), 0);
    ASSERT_GT(cbm_store_upsert_node(st, &local), 0);
    ASSERT_GT(cbm_store_upsert_node(st, &constructor), 0);
    ASSERT_EQ(cbm_store_upsert_project(st, foreign.project, "/tmp/other-project"), CBM_STORE_OK);
    ASSERT_GT(cbm_store_upsert_node(st, &foreign), 0);
    const char *containers[] = {"File", "Folder", "Project", "Module", "Package", "Section"};
    for (size_t i = 0; i < sizeof(containers) / sizeof(containers[0]); i++) {
        char name[64], qn[128];
        snprintf(name, sizeof(name), "external%s", containers[i]);
        snprintf(qn, sizeof(qn), "%s.%s", proj, name);
        cbm_node_t container = {
            .project = proj, .label = containers[i], .name = name, .qualified_name = qn};
        ASSERT_GT(cbm_store_upsert_node(st, &container), 0);
    }
    ASSERT_EQ(cbm_store_upsert_file_hash(st, proj, "service.cpp", "fixture", 0, 0), CBM_STORE_OK);
    cbm_coverage_meta_t meta = {.generation = "fixture",
                                .index_mode = "full",
                                .recorded_at = "2026-09-29T00:00:00Z",
                                .recording_status = "complete",
                                .coverage_version = CBM_UNRESOLVED_CALL_COVERAGE_VERSION,
                                .unresolved_calls_complete = true,
                                .hash_records_complete = true};
    const struct {
        const char *leaf;
        const char *relation;
    } cases[] = {{"printf", "eq"},         {"foreignOnly", "eq"},     {"Buscar", "eq"},
                 {"externalFile", "eq"},   {"externalFolder", "eq"},  {"externalProject", "eq"},
                 {"externalModule", "eq"}, {"externalPackage", "eq"}, {"externalSection", "eq"},
                 {"buscar", "unknown"},    {"Cliente", "unknown"}};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char detail[512];
        snprintf(detail, sizeof(detail),
                 "[{\"caller\":\"project-symbol-trace.service.run\",\"leaf\":\"%s\","
                 "\"start_byte\":42,\"end_byte\":59,\"line\":3,"
                 "\"reason\":\"method_not_in_registry\"}]",
                 cases[i].leaf);
        cbm_coverage_row_t row = {
            .rel_path = "service.cpp", .kind = "unresolved_calls", .detail = detail};
        ASSERT_EQ(cbm_store_coverage_replace_ex(st, proj, &row, 1, &meta), CBM_STORE_OK);
        char *out = cbm_mcp_server_handle(
            srv, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
                 "\"params\":{\"name\":\"trace_path\",\"arguments\":{\"project\":"
                 "\"project-symbol-trace\",\"function_name\":\"run\","
                 "\"direction\":\"outbound\",\"format\":\"json\"}}}");
        char *txt = extract_text_content(out);
        char expected[80];
        snprintf(expected, sizeof(expected), "\"callees_total_relation\":\"%s\"",
                 cases[i].relation);
        ASSERT_NOT_NULL(strstr(txt, expected));
        ASSERT_NOT_NULL(strstr(txt, "\"callees_total\":0"));
        free(txt);
        free(out);
    }
    cbm_mcp_server_free(srv);
    PASS();
}

/* A call the resolver could not bind although the project has a function of that
 * name leaves the caller's total "unknown", from the real index; the total of a
 * function without such a call stays exact. */
TEST(tool_index_unresolved_calls_make_trace_totals_unknown) {
    char repo[256];
    char cache[256];
    snprintf(repo, sizeof(repo), "/tmp/cbm-mcp-unresolved-XXXXXX");
    snprintf(cache, sizeof(cache), "/tmp/cbm-mcp-unresolved-cache-XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(repo));
    ASSERT_NOT_NULL(cbm_mkdtemp(cache));
    char *saved_cache = mcp_test_env_swap("CBM_CACHE_DIR", cache);
    ASSERT_EQ(th_write_file(TH_PATH(repo, "service.cpp"),
                            "struct ClientA { int buscar(int id) { return id; } };\n"
                            "struct ClientB { int buscar(int id) { return id; } };\n"
                            "int inner(Unknown &client, int id) { return client.buscar(id); }\n"
                            "int leaf(int id) { return id; }\n"
                            "int factory(int id) { return leaf(id); }\n"),
              0);
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    char args[1024];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\",\"name\":\"unresolved\"}", repo);
    char *out = cbm_mcp_handle_tool(srv, "index_repository", args);
    ASSERT_NOT_NULL(out);
    ASSERT_TRUE(response_contains_json_fragment(out, "\"status\":\"indexed\""));
    ASSERT_TRUE(response_contains_json_fragment(out, "\"skipped_count\":0"));
    free(out);

    static const char *const cases[][2] = {
        {"inner", "\"callees_total_relation\":\"unknown\""},
        {"factory", "\"callees_total_relation\":\"eq\""},
    };
    for (size_t i = 0; i < 2; i++) {
        snprintf(args, sizeof(args),
                 "{\"project\":\"unresolved\",\"function_name\":\"%s\","
                 "\"direction\":\"outbound\",\"format\":\"json\"}",
                 cases[i][0]);
        out = cbm_mcp_handle_tool(srv, "trace_path", args);
        ASSERT_NOT_NULL(out);
        ASSERT_TRUE(response_contains_json_fragment(out, cases[i][1]));
        free(out);
    }
    cbm_mcp_server_free(srv);
    mcp_test_env_restore("CBM_CACHE_DIR", saved_cache);
    th_rmtree(repo);
    th_rmtree(cache);
    PASS();
}

/* Edge-data lookup must follow the traversal direction and shortest-path hop.
 * The induced edge set contains a same-hop cross edge whose source is the row
 * node and sorts before its real inbound predecessor. An arbitrary incident-
 * edge scan attaches the decoy args/evidence; canonical predecessor selection
 * must attach the edge that actually reaches the root. */
TEST(tool_trace_path_edge_details_use_canonical_predecessor) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);
    const char *project = "trace-predecessor";
    cbm_mcp_server_set_project(srv, project);
    ASSERT_EQ(cbm_store_upsert_project(store, project, "/tmp/trace-predecessor"), CBM_STORE_OK);

    cbm_node_t wrong_target = {.project = project,
                               .label = "Function",
                               .name = "wrong_target",
                               .qualified_name = "trace-predecessor.wrong_target",
                               .file_path = "src/wrong.c",
                               .start_line = 1,
                               .end_line = 2};
    cbm_node_t caller = {.project = project,
                         .label = "Function",
                         .name = "caller",
                         .qualified_name = "trace-predecessor.caller",
                         .file_path = "src/caller.c",
                         .start_line = 3,
                         .end_line = 4};
    cbm_node_t root = {.project = project,
                       .label = "Function",
                       .name = "root",
                       .qualified_name = "trace-predecessor.root",
                       .file_path = "src/root.c",
                       .start_line = 5,
                       .end_line = 6};
    int64_t wrong_id = cbm_store_upsert_node(store, &wrong_target);
    int64_t caller_id = cbm_store_upsert_node(store, &caller);
    int64_t root_id = cbm_store_upsert_node(store, &root);
    ASSERT_GT(wrong_id, 0);
    ASSERT_GT(caller_id, wrong_id);
    ASSERT_GT(root_id, caller_id);

    cbm_edge_t edges[] = {
        {.project = project,
         .source_id = caller_id,
         .target_id = wrong_id,
         .type = "CALLS",
         .properties_json = "{\"args\":[{\"e\":\"decoy\"}],\"strategy\":\"callee_suffix\","
                            "\"confidence\":0.1}"},
        {.project = project,
         .source_id = wrong_id,
         .target_id = root_id,
         .type = "CALLS",
         .properties_json = "{\"args\":[{\"e\":\"other\"}],\"strategy\":\"callee_suffix\","
                            "\"confidence\":0.2}"},
        {.project = project,
         .source_id = caller_id,
         .target_id = root_id,
         .type = "CALLS",
         .properties_json = "{\"args\":[{\"e\":\"correct\"}],"
                            "\"strategy\":\"lsp_trait_dispatch\",\"confidence\":0.9}"},
    };
    for (size_t i = 0; i < sizeof(edges) / sizeof(edges[0]); i++) {
        ASSERT_GT(cbm_store_insert_edge(store, &edges[i]), 0);
    }

    char *response =
        cbm_mcp_handle_tool(srv, "trace_path",
                            "{\"project\":\"trace-predecessor\",\"function_name\":\"root\","
                            "\"direction\":\"inbound\",\"mode\":\"data_flow\","
                            "\"include_evidence\":true,\"format\":\"json\"}");
    char *inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    yyjson_doc *doc = yyjson_read(inner, strlen(inner), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *callers = yyjson_obj_get(yyjson_doc_get_root(doc), "callers");
    ASSERT_NOT_NULL(callers);
    yyjson_val *row = trace_grouped_row_named(callers, "caller", NULL);
    ASSERT_NOT_NULL(row);
    ASSERT_EQ(yyjson_get_int(yyjson_arr_get(row, 1)), 1);
    yyjson_val *args = yyjson_arr_get(row, 4);
    ASSERT_TRUE(yyjson_is_arr(args));
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(yyjson_arr_get(args, 0), "e")), "correct");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_arr_get(row, 2)), "lsp");
    ASSERT_EQ((int)(yyjson_get_real(yyjson_arr_get(row, 3)) * 10.0), 9);
    ASSERT_NULL(strstr(inner, "decoy"));
    yyjson_doc_free(doc);
    free(inner);
    free(response);
    cbm_mcp_server_free(srv);
    PASS();
}

/* Audit contract: every opt-in trace column is positional. In particular,
 * data_flow args must stay under `args`, evidence must appear exactly once at
 * the tail, and the flat tree renderer selected by either risk_labels or
 * data_flow must not discard requested evidence. include_tests exercises the
 * widest flat-table shape and keeps a dotless qualified name in the payload. */
TEST(tool_trace_path_evidence_columns_align_across_optional_modes) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "ev-align";
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/ev-align");
    cbm_node_t caller = {.project = proj,
                         .label = "Function",
                         .name = "caller",
                         .qualified_name = "ev-align.src.caller",
                         .file_path = "src/caller.c",
                         .start_line = 1,
                         .end_line = 5};
    cbm_node_t target = {.project = proj,
                         .label = "Function",
                         .name = "target",
                         .qualified_name = "ev-align.src.target",
                         .file_path = "src/target.c",
                         .start_line = 10,
                         .end_line = 20};
    cbm_node_t dotless_test = {.project = proj,
                               .label = "Function",
                               .name = "dotless_target",
                               .qualified_name = "dotless_target",
                               .file_path = "tests/test_target.c",
                               .start_line = 1,
                               .end_line = 4};
    int64_t caller_id = cbm_store_upsert_node(st, &caller);
    int64_t target_id = cbm_store_upsert_node(st, &target);
    int64_t dotless_id = cbm_store_upsert_node(st, &dotless_test);
    ASSERT_GT(caller_id, 0);
    ASSERT_GT(target_id, 0);
    ASSERT_GT(dotless_id, 0);
    cbm_edge_t target_edge = {.project = proj,
                              .source_id = caller_id,
                              .target_id = target_id,
                              .type = "CALLS",
                              .properties_json =
                                  "{\"args\":[{\"i\":0,\"e\":\"payload\"}],\"confidence\":0.95,"
                                  "\"strategy\":\"lsp_trait_dispatch\"}"};
    cbm_edge_t dotless_edge = {.project = proj,
                               .source_id = caller_id,
                               .target_id = dotless_id,
                               .type = "CALLS",
                               .properties_json =
                                   "{\"args\":[{\"i\":1,\"e\":\"fixture\"}],\"confidence\":0.5,"
                                   "\"strategy\":\"callee_suffix\"}"};
    ASSERT_GT(cbm_store_insert_edge(st, &target_edge), 0);
    ASSERT_GT(cbm_store_insert_edge(st, &dotless_edge), 0);

    char *response = cbm_mcp_handle_tool(
        srv, "trace_path",
        "{\"project\":\"ev-align\",\"function_name\":\"caller\",\"direction\":\"outbound\","
        "\"mode\":\"data_flow\",\"risk_labels\":true,\"include_tests\":true,"
        "\"include_evidence\":true,\"format\":\"json\"}");
    char *inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    yyjson_doc *doc = yyjson_read(inner, strlen(inner), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *callees = yyjson_obj_get(root, "callees");
    ASSERT_NOT_NULL(callees);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(callees, "qn_rule")),
                  "qn = qn_prefix == \"\" ? name : qn_prefix + \".\" + name");
    yyjson_val *cols = yyjson_obj_get(callees, "cols");
    ASSERT_NOT_NULL(cols);
    static const char *const expected_cols[] = {"name",     "hop",        "risk", "test",
                                                "strategy", "confidence", "args"};
    ASSERT_EQ(yyjson_arr_size(cols), sizeof(expected_cols) / sizeof(expected_cols[0]));
    for (size_t i = 0; i < sizeof(expected_cols) / sizeof(expected_cols[0]); i++) {
        ASSERT_STR_EQ(yyjson_get_str(yyjson_arr_get(cols, i)), expected_cols[i]);
    }
    yyjson_val *target_row = trace_grouped_row_named(callees, "target", NULL);
    ASSERT_NOT_NULL(target_row);
    ASSERT_EQ(yyjson_arr_size(target_row), yyjson_arr_size(cols));
    ASSERT_STR_EQ(yyjson_get_str(yyjson_arr_get(target_row, 0)), "target");
    ASSERT_EQ(yyjson_get_int(yyjson_arr_get(target_row, 1)), 1);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_arr_get(target_row, 2)), "CRITICAL");
    ASSERT_FALSE(yyjson_get_bool(yyjson_arr_get(target_row, 3)));
    ASSERT_STR_EQ(yyjson_get_str(yyjson_arr_get(target_row, 4)), "lsp");
    ASSERT_EQ((int)(yyjson_get_real(yyjson_arr_get(target_row, 5)) * 100.0), 95);
    yyjson_val *target_args = yyjson_arr_get(target_row, 6);
    ASSERT_TRUE(yyjson_is_arr(target_args));
    ASSERT_EQ(yyjson_arr_size(target_args), 1);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(yyjson_arr_get(target_args, 0), "e")), "payload");

    const char *dotless_prefix = NULL;
    yyjson_val *dotless_row = trace_grouped_row_named(callees, "dotless_target", &dotless_prefix);
    ASSERT_NOT_NULL(dotless_row);
    ASSERT_NOT_NULL(dotless_prefix);
    ASSERT_STR_EQ(dotless_prefix, "");
    ASSERT_EQ(yyjson_arr_size(dotless_row), yyjson_arr_size(cols));
    ASSERT_STR_EQ(yyjson_get_str(yyjson_arr_get(dotless_row, 0)), "dotless_target");
    ASSERT_TRUE(yyjson_get_bool(yyjson_arr_get(dotless_row, 3)));
    ASSERT_STR_EQ(yyjson_get_str(yyjson_arr_get(dotless_row, 4)), "heuristic");
    ASSERT_EQ((int)(yyjson_get_real(yyjson_arr_get(dotless_row, 5)) * 10.0), 5);
    yyjson_doc_free(doc);
    free(inner);
    free(response);

    /* risk_labels alone selects the flat tree path without implicitly enabling
     * evidence; the default stays lean even though the risk column is present. */
    response = cbm_mcp_handle_tool(
        srv, "trace_path",
        "{\"project\":\"ev-align\",\"function_name\":\"caller\",\"direction\":\"outbound\","
        "\"risk_labels\":true,\"include_tests\":true}");
    inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "(cols: qn hop risk test)"));
    ASSERT_NOT_NULL(strstr(inner, "ev-align.src.target 1 CRITICAL false"));
    ASSERT_NULL(strstr(inner, "strategy"));
    ASSERT_NULL(strstr(inner, "0.95"));
    free(inner);
    free(response);

    /* Combining risk_labels with evidence keeps evidence after risk/test. */
    response = cbm_mcp_handle_tool(
        srv, "trace_path",
        "{\"project\":\"ev-align\",\"function_name\":\"caller\",\"direction\":\"outbound\","
        "\"risk_labels\":true,\"include_tests\":true,\"include_evidence\":true}");
    inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "(cols: qn hop risk test strategy confidence)"));
    ASSERT_NOT_NULL(strstr(inner, "ev-align.src.target 1 CRITICAL false lsp 0.95"));
    ASSERT_NOT_NULL(strstr(inner, "dotless_target 1 CRITICAL true heuristic 0.5"));
    free(inner);
    free(response);

    /* data_flow alone reaches the same flat renderer; args retain their
     * established position and evidence follows them. */
    response = cbm_mcp_handle_tool(
        srv, "trace_path",
        "{\"project\":\"ev-align\",\"function_name\":\"caller\",\"direction\":\"outbound\","
        "\"mode\":\"data_flow\",\"include_tests\":true,\"include_evidence\":true}");
    inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "(cols: qn hop test strategy confidence args)"));
    ASSERT_NOT_NULL(strstr(inner, "lsp 0.95"));
    ASSERT_NOT_NULL(strstr(inner, "heuristic 0.5"));
    free(inner);
    free(response);

    /* With only two unrelated prefixes, the direct table is smaller than two
     * one-row groups. It keeps full QNs and the promised test marker. */
    response = cbm_mcp_handle_tool(
        srv, "trace_path",
        "{\"project\":\"ev-align\",\"function_name\":\"caller\",\"direction\":\"outbound\","
        "\"include_tests\":true,\"include_evidence\":true}");
    inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "(cols: qn hop test strategy confidence)"));
    ASSERT_NOT_NULL(strstr(inner, "ev-align.src.target 1 false lsp 0.95"));
    ASSERT_NOT_NULL(strstr(inner, "dotless_target 1 true heuristic 0.5"));
    ASSERT_NULL(strstr(inner, "qn = group prefix"));
    free(inner);
    free(response);

    cbm_mcp_server_free(srv);
    PASS();
}

/* #1542 leftover: header order is strategy,confidence then args, but json
 * used to emit args first; tree flat_trace (risk_labels || data_flow) used
 * to call bfs_to_toon_table without include_evidence. Pin both: every row
 * has len(cols)==len(row), and the strategy cell is the class not the args
 * array. */
TEST(tool_trace_path_evidence_columns_match_header_issue1542) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "ev-order";
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/ev-order");
    cbm_node_t caller = {.project = proj,
                         .label = "Function",
                         .name = "caller",
                         .qualified_name = "ev-order.src.caller",
                         .file_path = "src/a.c",
                         .start_line = 1,
                         .end_line = 5};
    cbm_node_t callee = {.project = proj,
                         .label = "Function",
                         .name = "target",
                         .qualified_name = "ev-order.src.target",
                         .file_path = "src/a.c",
                         .start_line = 10,
                         .end_line = 20};
    int64_t id_caller = cbm_store_upsert_node(st, &caller);
    int64_t id_callee = cbm_store_upsert_node(st, &callee);
    ASSERT_GT(id_caller, 0);
    ASSERT_GT(id_callee, 0);
    cbm_edge_t e = {.project = proj,
                    .source_id = id_caller,
                    .target_id = id_callee,
                    .type = "CALLS",
                    .properties_json = "{\"callee\":\"target\",\"confidence\":0.95,"
                                       "\"strategy\":\"lsp_trait_dispatch\",\"candidates\":1,"
                                       "\"args\":[\"x\"]}"};
    ASSERT_GT(cbm_store_insert_edge(st, &e), 0);

    /* json × data_flow × include_evidence: cols identity, not just count. */
    char *js = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":94,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"trace_path\",\"arguments\":{\"function_name\":\"caller\","
             "\"project\":\"ev-order\",\"direction\":\"outbound\",\"include_evidence\":true,"
             "\"mode\":\"data_flow\",\"format\":\"json\"}}}");
    ASSERT_NOT_NULL(js);
    char *js_txt = extract_text_content(js);
    ASSERT_NOT_NULL(js_txt);
    yyjson_doc *doc = yyjson_read(js_txt, strlen(js_txt), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *callees = yyjson_obj_get(yyjson_doc_get_root(doc), "callees");
    ASSERT_NOT_NULL(callees);
    yyjson_val *cols = yyjson_obj_get(callees, "cols");
    ASSERT_NOT_NULL(cols);
    static const char *want[] = {"name", "hop", "strategy", "confidence", "args"};
    ASSERT_EQ((int)yyjson_arr_size(cols), 5);
    for (int i = 0; i < 5; i++) {
        ASSERT_STR_EQ(yyjson_get_str(yyjson_arr_get(cols, i)), want[i]);
    }
    yyjson_val *hop1 = NULL;
    yyjson_val *groups = yyjson_obj_get(callees, "groups");
    ASSERT_NOT_NULL(groups);
    size_t ng = yyjson_arr_size(groups);
    for (size_t g = 0; g < ng; g++) {
        yyjson_val *rows = yyjson_obj_get(yyjson_arr_get(groups, g), "rows");
        if (!rows) {
            continue;
        }
        size_t nr = yyjson_arr_size(rows);
        for (size_t r = 0; r < nr; r++) {
            yyjson_val *row = yyjson_arr_get(rows, r);
            yyjson_val *hop = row ? yyjson_arr_get(row, 1) : NULL;
            if (hop && yyjson_get_int(hop) >= 1) {
                hop1 = row;
                break;
            }
        }
        if (hop1) {
            break;
        }
    }
    ASSERT_NOT_NULL(hop1);
    ASSERT_EQ((int)yyjson_arr_size(hop1), 5);
    ASSERT_TRUE(yyjson_is_str(yyjson_arr_get(hop1, 2)));
    ASSERT_STR_EQ(yyjson_get_str(yyjson_arr_get(hop1, 2)), "lsp");
    ASSERT_TRUE(yyjson_is_num(yyjson_arr_get(hop1, 3)));
    ASSERT_TRUE(yyjson_is_arr(yyjson_arr_get(hop1, 4)));
    yyjson_doc_free(doc);
    free(js_txt);
    free(js);

    /* tree × risk_labels × include_evidence used to drop evidence entirely
     * because flat_trace routed through bfs_to_toon_table without the flag. */
    char *tree = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":95,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"trace_path\",\"arguments\":{\"function_name\":\"caller\","
             "\"project\":\"ev-order\",\"direction\":\"outbound\",\"include_evidence\":true,"
             "\"risk_labels\":true}}}");
    ASSERT_NOT_NULL(tree);
    char *tree_txt = extract_text_content(tree);
    ASSERT_NOT_NULL(tree_txt);
    ASSERT_NOT_NULL(strstr(tree_txt, "strategy"));
    ASSERT_NOT_NULL(strstr(tree_txt, "confidence"));
    ASSERT_NOT_NULL(strstr(tree_txt, "lsp"));
    ASSERT_NOT_NULL(strstr(tree_txt, "0.95"));
    ASSERT_NULL(strstr(tree_txt, "lsp_trait_dispatch"));
    free(tree_txt);
    free(tree);

    cbm_mcp_server_free(srv);
    PASS();
}

/* Reproduce-first (#887): the client-supplied `depth` on trace_call_path must be
 * clamped to the MCP ceiling (cbm_mcp_max_depth(), default 15). On origin/main
 * an MCP_MAX_DEPTH=15 constant was defined but never applied — `depth` flowed
 * straight into bfs_union_same_name, so an unbounded value drives the shared
 * cbm_store_bfs to arbitrary depth. Over an 18-node call chain, depth=1000
 * reaches n16/n17 (RED); with the clamp the walk stops at hop 15, so n15 is
 * reached but n16 is not (GREEN). Quoted tokens ("n15"/"n16") match only the
 * node-name field, never the qualified_name (preceded by '.'), so the boundary
 * check is exact. */
TEST(tool_trace_call_path_depth_clamped) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "depth-proj";
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/depth");

    /* Linear call chain n00 -CALLS-> n01 -> ... -> n17 (18 nodes). */
    int64_t ids[18];
    for (int i = 0; i < 18; i++) {
        char name[8];
        char qn[32];
        snprintf(name, sizeof(name), "n%02d", i);
        snprintf(qn, sizeof(qn), "depth-proj.n%02d", i);
        cbm_node_t n = {.project = proj,
                        .label = "Function",
                        .name = name,
                        .qualified_name = qn,
                        .file_path = "chain.c",
                        .start_line = 1,
                        .end_line = 2};
        ids[i] = cbm_store_upsert_node(st, &n);
    }
    for (int i = 0; i < 17; i++) {
        cbm_edge_t e = {
            .project = proj, .source_id = ids[i], .target_id = ids[i + 1], .type = "CALLS"};
        cbm_store_insert_edge(st, &e);
    }

    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":71,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"trace_call_path\",\"arguments\":{\"function_name\":\"n00\","
             "\"project\":\"depth-proj\",\"direction\":\"outbound\",\"depth\":1000}}}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);

    /* Reached within the ceiling (proves the traversal ran) but clamped at 15.
     * TOON rows carry bare QNs, so match the names unquoted. */
    ASSERT_NOT_NULL(strstr(inner, "n15"));
    ASSERT_NULL(strstr(inner, "n16"));

    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    PASS();
}

/* Reproduce-first (#650, distilled): two GENUINELY-DIFFERENT same-named functions
 * whose bodies differ in length score differently, so the old exact-tie check did
 * not flag them ambiguous — and bfs_union_same_name (#546) then merged the caller
 * sets of both into one confidently-conflated answer (the mirror of #546's under-
 * report). The fix: 2+ real callable defs => ambiguous (disambiguate), never union
 * distinct symbols. RED before the pick_resolved_node real_def_count rule (response
 * merged callerA+callerB), GREEN after (response is ambiguous, no "callers"). */
TEST(tool_trace_call_path_distinct_defs_not_over_unioned) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "ou-proj";
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/ou");
    /* two unrelated real definitions of "dupreal", DIFFERENT body spans */
    cbm_node_t da = {.project = proj,
                     .label = "Function",
                     .name = "dupreal",
                     .qualified_name = "ou-proj.a.dupreal",
                     .file_path = "a.c",
                     .start_line = 10,
                     .end_line = 20}; /* span 10 */
    cbm_node_t db = {.project = proj,
                     .label = "Function",
                     .name = "dupreal",
                     .qualified_name = "ou-proj.b.dupreal",
                     .file_path = "b.c",
                     .start_line = 10,
                     .end_line = 40}; /* span 30 (no tie) */
    cbm_node_t ca = {.project = proj,
                     .label = "Function",
                     .name = "callerA",
                     .qualified_name = "ou-proj.a.callerA",
                     .file_path = "a.c",
                     .start_line = 30,
                     .end_line = 40};
    cbm_node_t cb = {.project = proj,
                     .label = "Function",
                     .name = "callerB",
                     .qualified_name = "ou-proj.b.callerB",
                     .file_path = "b.c",
                     .start_line = 50,
                     .end_line = 60};
    int64_t id_da = cbm_store_upsert_node(st, &da);
    int64_t id_db = cbm_store_upsert_node(st, &db);
    int64_t id_ca = cbm_store_upsert_node(st, &ca);
    int64_t id_cb = cbm_store_upsert_node(st, &cb);
    ASSERT_GT(id_da, 0);
    ASSERT_GT(id_db, 0);
    ASSERT_GT(id_ca, 0);
    ASSERT_GT(id_cb, 0);
    cbm_edge_t ea = {.project = proj, .source_id = id_ca, .target_id = id_da, .type = "CALLS"};
    cbm_edge_t eb = {.project = proj, .source_id = id_cb, .target_id = id_db, .type = "CALLS"};
    cbm_store_insert_edge(st, &ea);
    cbm_store_insert_edge(st, &eb);

    char *resp = cbm_mcp_server_handle(
        srv,
        "{\"jsonrpc\":\"2.0\",\"id\":63,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"trace_call_path\",\"arguments\":{\"function_name\":\"dupreal\","
        "\"project\":\"ou-proj\",\"direction\":\"inbound\"}}}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    /* distinct symbols must be disambiguated, not merged into one caller set */
    ASSERT_NOT_NULL(strstr(inner, "ambiguous"));
    ASSERT_NOT_NULL(strstr(inner, "suggestions"));
    ASSERT_NULL(strstr(inner, "\"callers\""));
    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    PASS();
}

/* Guard that the ambiguity gate does NOT regress the #546 fix: a real
 * implementation plus a body-less declaration in a header is ONE logical symbol
 * (one real callable def + a fragment), so it must stay non-ambiguous and the
 * caller sets from both nodes must be unioned. */
TEST(tool_trace_call_path_header_declaration_unions_with_impl) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "decl-proj";
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/decl");
    cbm_node_t impl = {.project = proj,
                       .label = "Function",
                       .name = "sym546",
                       .qualified_name = "decl-proj.impl.sym546",
                       .file_path = "src/sym.cpp",
                       .start_line = 10,
                       .end_line = 30}; /* real body */
    cbm_node_t stub = {.project = proj,
                       .label = "Function",
                       .name = "sym546",
                       .qualified_name = "decl-proj.stub.sym546",
                       .file_path = "types/sym.h",
                       .start_line = 5,
                       .end_line = 5}; /* body-less declaration */
    cbm_node_t crel = {.project = proj,
                       .label = "Function",
                       .name = "callerRel",
                       .qualified_name = "decl-proj.callerRel",
                       .file_path = "src/rel.cpp",
                       .start_line = 1,
                       .end_line = 8};
    cbm_node_t cali = {.project = proj,
                       .label = "Function",
                       .name = "callerHeader",
                       .qualified_name = "decl-proj.callerHeader",
                       .file_path = "src/ali.cpp",
                       .start_line = 1,
                       .end_line = 8};
    int64_t id_impl = cbm_store_upsert_node(st, &impl);
    int64_t id_stub = cbm_store_upsert_node(st, &stub);
    int64_t id_crel = cbm_store_upsert_node(st, &crel);
    int64_t id_cali = cbm_store_upsert_node(st, &cali);
    ASSERT_GT(id_impl, 0);
    ASSERT_GT(id_stub, 0);
    ASSERT_GT(id_crel, 0);
    ASSERT_GT(id_cali, 0);
    /* callers split: one bound to the definition, one to the declaration */
    cbm_edge_t er = {.project = proj, .source_id = id_crel, .target_id = id_impl, .type = "CALLS"};
    cbm_edge_t el = {.project = proj, .source_id = id_cali, .target_id = id_stub, .type = "CALLS"};
    cbm_store_insert_edge(st, &er);
    cbm_store_insert_edge(st, &el);

    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":64,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"trace_call_path\",\"arguments\":{\"function_name\":\"sym546\","
             "\"project\":\"decl-proj\",\"direction\":\"inbound\"}}}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);
    ASSERT_NULL(strstr(inner, "ambiguous"));
    /* union across impl + stub: BOTH callers appear (this is the #546 fix) */
    ASSERT_NOT_NULL(strstr(inner, "callerRel"));
    ASSERT_NOT_NULL(strstr(inner, "callerHeader"));
    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_delete_project_not_found) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":22,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"delete_project\","
                                   "\"arguments\":{\"project\":\"nonexistent\"}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "not_found"));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_delete_project_waits_for_no_other_writer) {
    char cache[256];
    snprintf(cache, sizeof(cache), "/tmp/cbm-mcp-delete-lock-XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(cache));
    char *saved_cache = mcp_test_env_swap("CBM_CACHE_DIR", cache);

    const char *project = "locked-delete-project";
    char db_path[CBM_SZ_1K];
    snprintf(db_path, sizeof(db_path), "%s/%s.db", cache, project);
    ASSERT_TRUE(mcp_make_valid_project_store_at(db_path, project, "/tmp/locked-delete-project"));
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);

    /* Another writer is active: refused at once, the database untouched. */
    mcp_lock_holder_t holder;
    bool held = mcp_lock_hold(&holder, project);
    char *busy =
        cbm_mcp_handle_tool(srv, "delete_project", "{\"project\":\"locked-delete-project\"}");
    bool kept = cbm_file_exists(db_path);
    mcp_lock_release(&holder);
    ASSERT_TRUE(held);
    ASSERT_NOT_NULL(busy);
    ASSERT_NOT_NULL(strstr(busy, "\"isError\":true"));
    ASSERT_NOT_NULL(strstr(busy, "already_indexing"));
    ASSERT_TRUE(kept);
    free(busy);

    /* The lock is free again: the same call deletes. */
    char *resp =
        cbm_mcp_handle_tool(srv, "delete_project", "{\"project\":\"locked-delete-project\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "deleted"));
    ASSERT_FALSE(cbm_file_exists(db_path));
    free(resp);

    /* ...and it released its own lock. */
    held = mcp_lock_hold(&holder, project);
    mcp_lock_release(&holder);
    ASSERT_TRUE(held);

    cbm_mcp_server_free(srv);
    mcp_test_env_restore("CBM_CACHE_DIR", saved_cache);
    th_rmtree(cache);
    PASS();
}

/* One writer per project: an index call while another writer holds the project
 * is refused at once with a retry hint, publishes nothing, and works after. */
TEST(tool_index_repository_refuses_while_project_is_locked) {
    char root[CBM_SZ_1K];
    char cache[CBM_SZ_1K];
    (void)snprintf(root, sizeof(root), "%s/cbm-index-lock-XXXXXX", cbm_tmpdir());
    (void)snprintf(cache, sizeof(cache), "%s/cbm-index-lock-cache-XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(root));
    ASSERT_NOT_NULL(cbm_mkdtemp(cache));
    char *saved_cache = mcp_test_env_swap("CBM_CACHE_DIR", cache);
    ASSERT_EQ(th_write_file(TH_PATH(root, "main.c"), "int locked_fn(void) { return 1; }\n"), 0);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    char args[CBM_SZ_2K];
    (void)snprintf(args, sizeof(args),
                   "{\"repo_path\":\"%s\",\"name\":\"LockedIndex\",\"mode\":\"fast\"}", root);
    char db_path[CBM_SZ_2K];
    (void)snprintf(db_path, sizeof(db_path), "%s/LockedIndex.db", cache);

    mcp_lock_holder_t holder;
    bool held = mcp_lock_hold(&holder, "lockedindex"); /* names are case-insensitive files */
    char *busy = cbm_mcp_handle_tool(srv, "index_repository", args);
    bool published = cbm_file_exists(db_path);
    mcp_lock_release(&holder);
    ASSERT_TRUE(held);
    ASSERT_NOT_NULL(busy);
    ASSERT_NOT_NULL(strstr(busy, "\"isError\":true"));
    ASSERT_NOT_NULL(strstr(busy, "already_indexing"));
    ASSERT_NOT_NULL(strstr(busy, "already being indexed"));
    ASSERT_FALSE(published);
    free(busy);

    /* A writer of another project does not block this one. */
    held = mcp_lock_hold(&holder, "OtherProject");
    char *resp = cbm_mcp_handle_tool(srv, "index_repository", args);
    mcp_lock_release(&holder);
    ASSERT_TRUE(held);
    ASSERT_NOT_NULL(resp);
    ASSERT_TRUE(response_contains_json_fragment(resp, "\"status\":\"indexed\""));
    ASSERT_TRUE(cbm_file_exists(db_path));
    free(resp);

    cbm_mcp_server_free(srv);
    mcp_test_env_restore("CBM_CACHE_DIR", saved_cache);
    th_rmtree(root);
    th_rmtree(cache);
    PASS();
}

/* #640: the project may be named by the alias `project_name` too. */
TEST(tool_search_graph_accepts_project_name_alias_issue640) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);

    cbm_store_t *st = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(st);

    const char *proj = "alias640b";
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/alias640b");

    cbm_node_t fn = {0};
    fn.project = proj;
    fn.label = "Function";
    fn.name = "WidgetHandler";
    fn.qualified_name = "alias640b.svc.WidgetHandler";
    fn.file_path = "svc/widget.cpp";
    fn.start_line = 1;
    fn.end_line = 2;
    ASSERT_GT(cbm_store_upsert_node(st, &fn), 0);

    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":641,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_graph\","
             "\"arguments\":{\"project_name\":\"alias640b\",\"name_pattern\":\"Widget.*\"}}}");
    ASSERT_NOT_NULL(resp);
    char *inner = extract_text_content(resp);
    ASSERT_NOT_NULL(inner);

    ASSERT_NULL(strstr(inner, "project not found"));
    ASSERT_NOT_NULL(strstr(inner, "WidgetHandler"));

    free(inner);
    free(resp);
    cbm_mcp_server_free(srv);
    PASS();
}

/* #1690: the installed skill tells an agent to pass its absolute working
 * directory (or the list_projects name whose root_path contains it) as
 * `project`, never a guessed repo or folder name. A path-shaped project used to
 * be turned into the path-DERIVED name only, so it missed a checkout indexed
 * under an explicit name and every directory below an indexed root: the agent
 * got "project not found" and dropped the graph. It must resolve to the indexed
 * project whose stored root_path owns the path, whatever that project is
 * called; the deepest owning root wins, and two owners of one root are never
 * guessed between. */
static char *i1690_search(cbm_mcp_server_t *srv, const char *project) {
    char args[CBM_SZ_4K];
    snprintf(args, sizeof(args), "{\"project\":\"%s\",\"name_pattern\":\".*_fn_1690\"}", project);
    return cbm_mcp_handle_tool(srv, "search_graph", args);
}

static char *i1690_index(cbm_mcp_server_t *srv, const char *repo, const char *name) {
    char args[CBM_SZ_4K];
    if (name) {
        snprintf(args, sizeof(args), "{\"repo_path\":\"%s\",\"name\":\"%s\"}", repo, name);
    } else {
        snprintf(args, sizeof(args), "{\"repo_path\":\"%s\"}", repo);
    }
    return cbm_mcp_handle_tool(srv, "index_repository", args);
}

TEST(tool_project_path_resolves_owning_project_issue1690) {
    char tmp[CBM_SZ_256];
    char cache[CBM_SZ_256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm-i1690r-XXXXXX");
    snprintf(cache, sizeof(cache), "/tmp/cbm-i1690c-XXXXXX");
    if (!cbm_mkdtemp(tmp) || !cbm_mkdtemp(cache)) {
        FAIL("mkdtemp failed");
    }
    /* Forward slashes keep the JSON arguments valid on every platform. */
    char base[CBM_SZ_4K]; /* cbm_canonical_path needs >= 4096 bytes */
    if (!cbm_canonical_path(tmp, base, sizeof(base))) {
        FAIL("cbm_canonical_path failed");
    }
    cbm_normalize_path_sep(base);
    const char *saved_cache = getenv("CBM_CACHE_DIR");
    char *saved_cache_copy = saved_cache ? cbm_strdup(saved_cache) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);

    /* some_name: the checkout of "repo_name", indexed under that explicit name.
     * some_name2: a similarly named checkout indexed by path (derived name).
     * some_name_x: shares the "some_name" prefix and is NOT indexed.
     * twin_root: one root indexed under two explicit names. */
    char named[CBM_SZ_4K];
    char named_sub[CBM_SZ_4K];
    char similar[CBM_SZ_4K];
    char similar_sub[CBM_SZ_4K];
    char unindexed[CBM_SZ_4K];
    char twin[CBM_SZ_4K];
    snprintf(named, sizeof(named), "%s/some_name", base);
    snprintf(named_sub, sizeof(named_sub), "%s/some_name/pkg", base);
    snprintf(similar, sizeof(similar), "%s/some_name2", base);
    snprintf(similar_sub, sizeof(similar_sub), "%s/some_name2/pkg", base);
    snprintf(unindexed, sizeof(unindexed), "%s/some_name_x", base);
    snprintf(twin, sizeof(twin), "%s/twin_root", base);
    ASSERT_EQ(th_write_file(TH_PATH(named, "app.c"), "int named_fn_1690(int x) { return x; }\n"),
              0);
    ASSERT_EQ(th_write_file(TH_PATH(named_sub, "entry.c"), "int sub_fn_1690(void) { return 1; }\n"),
              0);
    ASSERT_EQ(
        th_write_file(TH_PATH(similar, "app.c"), "int similar_fn_1690(int x) { return x; }\n"), 0);
    ASSERT_EQ(
        th_write_file(TH_PATH(similar_sub, "entry.c"), "int deep_fn_1690(void) { return 2; }\n"),
        0);
    ASSERT_EQ(th_write_file(TH_PATH(unindexed, "app.c"), "int stray_fn_1690(void) { return 3; }\n"),
              0);
    ASSERT_EQ(th_write_file(TH_PATH(twin, "app.c"), "int twin_fn_1690(void) { return 4; }\n"), 0);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    char *r = i1690_index(srv, named, "repo_name1690");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(strstr(r, "repo_name1690"));
    free(r);
    r = i1690_index(srv, similar, NULL);
    ASSERT_NOT_NULL(r);
    ASSERT_NULL(strstr(r, "\"isError\":true"));
    free(r);
    r = i1690_index(srv, twin, "twin1690a");
    ASSERT_NOT_NULL(r);
    free(r);
    r = i1690_index(srv, twin, "twin1690b");
    ASSERT_NOT_NULL(r);
    free(r);

    /* 1. The explicitly named checkout's root path resolves to that project
     *    (RED before the fix: the derived name has no index). */
    r = i1690_search(srv, named);
    ASSERT_NOT_NULL(r);
    if (strstr(r, "project not found")) {
        fprintf(stderr, "  [1690] FAIL named root path did not resolve: %.300s\n", r);
    }
    ASSERT_NULL(strstr(r, "project not found"));
    ASSERT_NOT_NULL(strstr(r, "named_fn_1690"));
    ASSERT_NULL(strstr(r, "similar_fn_1690"));
    free(r);

    /* 2. A working directory below that root resolves to the same project. */
    r = i1690_search(srv, named_sub);
    ASSERT_NOT_NULL(r);
    if (strstr(r, "project not found")) {
        fprintf(stderr, "  [1690] FAIL subdirectory path did not resolve: %.300s\n", r);
    }
    ASSERT_NULL(strstr(r, "project not found"));
    ASSERT_NOT_NULL(strstr(r, "sub_fn_1690"));
    free(r);

    /* 3. index_status names the resolved identity, not the derived name. */
    char status_args[CBM_SZ_4K];
    snprintf(status_args, sizeof(status_args), "{\"project\":\"%s\",\"format\":\"json\"}",
             named_sub);
    r = cbm_mcp_handle_tool(srv, "index_status", status_args);
    ASSERT_NOT_NULL(r);
    char *status = extract_text_content(r);
    ASSERT_NOT_NULL(status);
    ASSERT_NOT_NULL(strstr(status, "\"project\":\"repo_name1690\""));
    free(status);
    free(r);

    /* 4. Control, normal naming: a path-derived project resolves as before,
     *    and its subdirectory resolves to it, never to the similar name. */
    r = i1690_search(srv, similar);
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(strstr(r, "similar_fn_1690"));
    ASSERT_NULL(strstr(r, "named_fn_1690"));
    free(r);
    r = i1690_search(srv, similar_sub);
    ASSERT_NOT_NULL(r);
    ASSERT_NULL(strstr(r, "project not found"));
    ASSERT_NOT_NULL(strstr(r, "deep_fn_1690"));
    ASSERT_NULL(strstr(r, "named_fn_1690"));
    free(r);

    /* 5. Control, similar names: a sibling that only shares the "some_name"
     *    prefix is owned by no project and must not borrow one. */
    r = i1690_search(srv, unindexed);
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(strstr(r, "project not found"));
    free(r);

    /* 6. Two projects owning one root are ambiguous: never guess. */
    r = i1690_search(srv, twin);
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(strstr(r, "project not found"));
    free(r);

    /* 7. Control: the exact explicit name keeps working. */
    r = i1690_search(srv, "repo_name1690");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(strstr(r, "named_fn_1690"));
    free(r);

    /* 8. A guessed repo name stays unresolved (nothing is guessed), but the
     *    error says how to pick the project so the agent can recover. */
    r = i1690_search(srv, "repo_name");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(strstr(r, "project not found"));
    ASSERT_NOT_NULL(strstr(r, "root_path contains your working directory"));
    free(r);

    cbm_mcp_server_free(srv);
    if (saved_cache_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_cache_copy, 1);
        free(saved_cache_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    th_rmtree(tmp);
    th_rmtree(cache);
    PASS();
}

/* #822: a Dev Container agent passes the in-container workspace path as
 * `project`, but the MCP server resolves project paths on the host. The old
 * reply was the generic "project not found" hint, which even invited the agent
 * to pass "that absolute directory" — the very container path that can never
 * resolve. It must instead say that a host filesystem path is required and
 * that a path only visible inside a container cannot be resolved. */
static char *i822_search(cbm_mcp_server_t *srv, const char *project) {
    char args[CBM_SZ_4K];
    snprintf(args, sizeof(args), "{\"project\":\"%s\",\"name_pattern\":\".*_fn_822\"}", project);
    return cbm_mcp_handle_tool(srv, "search_graph", args);
}

TEST(tool_container_only_project_path_requires_host_path_issue822) {
    const char *container_path = "/__cbm_devcontainer_822__/workspace/project";
    char tmp[CBM_SZ_256];
    char cache[CBM_SZ_256];
    snprintf(tmp, sizeof(tmp), "/tmp/cbm-i822r-XXXXXX");
    snprintf(cache, sizeof(cache), "/tmp/cbm-i822c-XXXXXX");
    if (!cbm_mkdtemp(tmp) || !cbm_mkdtemp(cache)) {
        FAIL("mkdtemp failed");
    }
    char host_repo[CBM_SZ_4K];
    if (!cbm_canonical_path(tmp, host_repo, sizeof(host_repo))) {
        FAIL("cbm_canonical_path failed");
    }
    cbm_normalize_path_sep(host_repo);

    const char *saved_cache = getenv("CBM_CACHE_DIR");
    char *saved_cache_copy = saved_cache ? cbm_strdup(saved_cache) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);

    /* 1. Empty store branch: the container path must get the host-path hint. */
    char *r = i822_search(srv, container_path);
    ASSERT_NOT_NULL(r);
    if (!strstr(r, "host filesystem path")) {
        fprintf(stderr, "  [822] FAIL empty-store reply: %.400s\n", r);
    }
    ASSERT_NOT_NULL(strstr(r, "host filesystem path"));
    ASSERT_NOT_NULL(strstr(r, "Dev Container"));
    free(r);

    /* 2. The host path from the issue workaround still succeeds. */
    ASSERT_EQ(th_write_file(TH_PATH(tmp, "main.c"), "int host_fn_822(void) { return 1; }\n"), 0);
    char idx_args[CBM_SZ_4K];
    snprintf(idx_args, sizeof(idx_args), "{\"repo_path\":\"%s\",\"name\":\"host822\"}", host_repo);
    r = cbm_mcp_handle_tool(srv, "index_repository", idx_args);
    ASSERT_NOT_NULL(r);
    ASSERT_NULL(strstr(r, "\"isError\":true"));
    free(r);

    r = i822_search(srv, host_repo);
    ASSERT_NOT_NULL(r);
    if (strstr(r, "project not found")) {
        fprintf(stderr, "  [822] FAIL host path did not resolve: %.400s\n", r);
    }
    ASSERT_NULL(strstr(r, "project not found"));
    ASSERT_NOT_NULL(strstr(r, "host_fn_822"));
    free(r);

    /* 3. With projects indexed, the hint stays actionable (count>0 branch). */
    r = i822_search(srv, container_path);
    ASSERT_NOT_NULL(r);
    if (!strstr(r, "host filesystem path")) {
        fprintf(stderr, "  [822] FAIL indexed-store reply: %.400s\n", r);
    }
    ASSERT_NOT_NULL(strstr(r, "host filesystem path"));
    ASSERT_NOT_NULL(strstr(r, "Dev Container"));
    free(r);

    cbm_mcp_server_free(srv);
    if (saved_cache_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_cache_copy, 1);
        free(saved_cache_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    th_rmtree(tmp);
    th_rmtree(cache);
    PASS();
}

/* #1025: agents pass the repo FOLDER name ("codebase-memory-mcp"), but
 * indexed project names derive from the full path
 * (E:\project\graph\x -> "E-project-graph-x"), so exact lookup fails with
 * "project not found" while list_projects clearly shows the project. A
 * passed name that matches exactly ONE indexed project as a segment-aligned
 * tail ("-<name>" suffix) must resolve to it; zero or several matches keep
 * the existing error. Runs against real cache-dir .db files (the resolution
 * scans filenames), so this test indexes real fixtures under an overridden
 * CBM_CACHE_DIR. */
static void i1025_write_repo(const char *dir, const char *fn_name) {
    char path[CBM_SZ_512];
    snprintf(path, sizeof(path), "%s/mod.c", dir);
    FILE *f = fopen(path, "w");
    if (!f)
        return;
    fprintf(f, "int %s(int x) { return x + 1; }\n", fn_name);
    fclose(f);
}

TEST(tool_project_arg_resolves_unique_tail_issue1025) {
    char repo_a[CBM_SZ_256];
    char repo_b[CBM_SZ_256];
    char repo_c[CBM_SZ_256];
    char cache[CBM_SZ_256];
    snprintf(repo_a, sizeof(repo_a), "/tmp/cbm-i1025a-XXXXXX");
    snprintf(repo_b, sizeof(repo_b), "/tmp/cbm-i1025b-XXXXXX");
    snprintf(repo_c, sizeof(repo_c), "/tmp/cbm-i1025c-XXXXXX");
    snprintf(cache, sizeof(cache), "/tmp/cbm-i1025d-XXXXXX");
    if (!cbm_mkdtemp(repo_a) || !cbm_mkdtemp(repo_b) || !cbm_mkdtemp(repo_c) ||
        !cbm_mkdtemp(cache)) {
        FAIL("mkdtemp failed");
    }
    const char *saved_cache = getenv("CBM_CACHE_DIR");
    char *saved_cache_copy = saved_cache ? cbm_strdup(saved_cache) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);

    i1025_write_repo(repo_a, "unique_tail_target");
    i1025_write_repo(repo_b, "amb_one");
    i1025_write_repo(repo_c, "amb_two");

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);

    char args[CBM_SZ_1K];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\",\"name\":\"E-project-graph-suffix1025\"}",
             repo_a);
    char *r = cbm_mcp_handle_tool(srv, "index_repository", args);
    ASSERT_NOT_NULL(r);
    free(r);
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\",\"name\":\"F-alpha-amb1025\"}", repo_b);
    r = cbm_mcp_handle_tool(srv, "index_repository", args);
    ASSERT_NOT_NULL(r);
    free(r);
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\",\"name\":\"G-beta-amb1025\"}", repo_c);
    r = cbm_mcp_handle_tool(srv, "index_repository", args);
    ASSERT_NOT_NULL(r);
    free(r);

    /* 1. Unique tail resolves (RED today: "project not found"). */
    r = cbm_mcp_handle_tool(srv, "search_graph",
                            "{\"project\":\"suffix1025\",\"name_pattern\":\".*target.*\"}");
    ASSERT_NOT_NULL(r);
    if (strstr(r, "project not found")) {
        fprintf(stderr, "  [1025] FAIL unique tail did not resolve: %.200s\n", r);
    }
    ASSERT_NULL(strstr(r, "project not found"));
    ASSERT_NOT_NULL(strstr(r, "unique_tail_target"));
    free(r);

    /* 2. Ambiguous tail stays an error (never guess between projects). */
    r = cbm_mcp_handle_tool(srv, "search_graph",
                            "{\"project\":\"amb1025\",\"name_pattern\":\".*\"}");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(strstr(r, "project not found"));
    free(r);

    /* 3. Exact full name keeps working unchanged. */
    r = cbm_mcp_handle_tool(srv, "search_graph",
                            "{\"project\":\"E-project-graph-suffix1025\","
                            "\"name_pattern\":\".*target.*\"}");
    ASSERT_NOT_NULL(r);
    ASSERT_NULL(strstr(r, "project not found"));
    free(r);

    cbm_mcp_server_free(srv);
    if (saved_cache_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_cache_copy, 1);
        free(saved_cache_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    th_rmtree(repo_a);
    th_rmtree(repo_b);
    th_rmtree(repo_c);
    th_rmtree(cache);
    PASS();
}

/* #1827: a repo under a non-ASCII folder ("中文测试仓库") gets a project name
 * whose non-ASCII bytes are hex-transliterated (#571), e.g.
 * "...-e4b8ade69687e6b58be8af95e4bb93e5ba93". That stored identity stays
 * stable (it is the cache DB file name), but the project must stay reachable
 * by what the user actually knows: the real path (already normalized) AND the
 * real folder name, which the #1025 tail match skipped because the raw
 * non-ASCII name fails the project-name validator before any lookup. */
TEST(tool_project_arg_resolves_non_ascii_folder_issue1827) {
    char parent[CBM_SZ_256];
    char cache[CBM_SZ_256];
    snprintf(parent, sizeof(parent), "/tmp/cbm-i1827a-XXXXXX");
    snprintf(cache, sizeof(cache), "/tmp/cbm-i1827c-XXXXXX");
    if (!cbm_mkdtemp(parent) || !cbm_mkdtemp(cache)) {
        FAIL("mkdtemp failed");
    }
    const char *folder = "\xe4\xb8\xad\xe6\x96\x87\xe6\xb5\x8b\xe8\xaf\x95\xe4\xbb\x93\xe5\xba\x93";
    char repo[CBM_SZ_512];
    snprintf(repo, sizeof(repo), "%s/%s", parent, folder);
    ASSERT_TRUE(cbm_mkdir_p(repo, 0755));
    char file[CBM_SZ_1K];
    snprintf(file, sizeof(file), "%s/hello.c", repo);
    FILE *f = cbm_fopen(file, "w");
    ASSERT_NOT_NULL(f);
    fprintf(f, "int greet_1827(void) { return 1; }\n");
    fclose(f);

    const char *saved_cache = getenv("CBM_CACHE_DIR");
    char *saved_cache_copy = saved_cache ? cbm_strdup(saved_cache) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    char args[CBM_SZ_2K];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\"}", repo);
    char *r = cbm_mcp_handle_tool(srv, "index_repository", args);
    ASSERT_NOT_NULL(r);
    free(r);

    /* The stored identity keeps its existing hex form (no DB rename). */
    char *stored = cbm_project_name_from_path(repo);
    ASSERT_NOT_NULL(stored);
    ASSERT_NOT_NULL(strstr(stored, "-e4b8ade69687e6b58be8af95e4bb93e5ba93"));
    free(stored);

    /* 1. The real folder name resolves (RED before: "project not found"). */
    snprintf(args, sizeof(args), "{\"project\":\"%s\",\"name_pattern\":\".*greet_1827.*\"}",
             folder);
    r = cbm_mcp_handle_tool(srv, "search_graph", args);
    ASSERT_NOT_NULL(r);
    if (strstr(r, "project not found")) {
        fprintf(stderr, "  [1827] FAIL folder name did not resolve: %.200s\n", r);
    }
    ASSERT_NULL(strstr(r, "project not found"));
    ASSERT_NOT_NULL(strstr(r, "greet_1827"));
    free(r);

    /* 2. The real path keeps resolving. */
    snprintf(args, sizeof(args), "{\"project\":\"%s\",\"name_pattern\":\".*greet_1827.*\"}", repo);
    r = cbm_mcp_handle_tool(srv, "search_graph", args);
    ASSERT_NOT_NULL(r);
    ASSERT_NULL(strstr(r, "project not found"));
    ASSERT_NOT_NULL(strstr(r, "greet_1827"));
    free(r);

    /* 3. A non-ASCII name matching nothing stays a not-found error. */
    r = cbm_mcp_handle_tool(srv, "search_graph",
                            "{\"project\":\"\xe4\xb8\x8d\xe5\xad\x98\xe5\x9c\xa8\","
                            "\"name_pattern\":\".*\"}");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(strstr(r, "project not found"));
    free(r);

    cbm_mcp_server_free(srv);
    if (saved_cache_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_cache_copy, 1);
        free(saved_cache_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    th_rmtree(parent);
    th_rmtree(cache);
    PASS();
}

/* #2134: re-indexing a root WITHOUT `name` must update the project that
 * already owns that root_path, not fork a second index under the
 * path-derived name (both then list the same root_path and the stale one
 * keeps being read as fresh). Several owners of one root are ambiguous: the
 * call must fail loudly and name them instead of guessing or forking. */
static int i2134_count_occurrences(const char *haystack, const char *needle) {
    int count = 0;
    for (const char *p = haystack ? strstr(haystack, needle) : NULL; p; p = strstr(p + 1, needle)) {
        count++;
    }
    return count;
}

TEST(tool_index_repository_reuses_existing_project_for_root_issue2134) {
    char repo[CBM_SZ_256];
    char cache[CBM_SZ_256];
    snprintf(repo, sizeof(repo), "/tmp/cbm-i2134r-XXXXXX");
    snprintf(cache, sizeof(cache), "/tmp/cbm-i2134c-XXXXXX");
    if (!cbm_mkdtemp(repo) || !cbm_mkdtemp(cache)) {
        FAIL("mkdtemp failed");
    }
    char canonical_repo[CBM_SZ_4K]; /* cbm_canonical_path needs >= 4096 bytes */
    if (!cbm_canonical_path(repo, canonical_repo, sizeof(canonical_repo))) {
        FAIL("cbm_canonical_path failed");
    }
    /* Stored root_path values use forward slashes on every platform. */
    cbm_normalize_path_sep(canonical_repo);
    const char *saved_cache = getenv("CBM_CACHE_DIR");
    char *saved_cache_copy = saved_cache ? cbm_strdup(saved_cache) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);
    i1025_write_repo(repo, "root_owner_2134");

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);

    /* 1. Index once under an explicit name. */
    char args[CBM_SZ_1K];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\",\"name\":\"named-2134\"}", repo);
    char *r = cbm_mcp_handle_tool(srv, "index_repository", args);
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(strstr(r, "named-2134"));
    free(r);

    /* 2. Re-index the same root without a name: must update named-2134. */
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\"}", repo);
    r = cbm_mcp_handle_tool(srv, "index_repository", args);
    ASSERT_NOT_NULL(r);
    if (!strstr(r, "named-2134")) {
        fprintf(stderr, "  [2134] reindex without name forked: %.300s\n", r);
    }
    ASSERT_NOT_NULL(strstr(r, "named-2134"));
    free(r);

    /* Every listed project carries its root_path once in structuredContent,
     * so the canonical root occurring once there means exactly one owner. */
    r = cbm_mcp_handle_tool(srv, "list_projects", "{\"format\":\"json\"}");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(strstr(r, "\"structuredContent\""));
    int owners = i2134_count_occurrences(strstr(r, "\"structuredContent\""), canonical_repo);
    if (owners != 1) {
        fprintf(stderr, "  [2134] %d projects share root %s: %.400s\n", owners, canonical_repo, r);
    }
    ASSERT_EQ(owners, 1);
    free(r);

    /* 3. An explicit second name is the caller's choice; afterwards the root
     * has two owners, so an unnamed re-index must refuse and list both. */
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\",\"name\":\"other-2134\"}", repo);
    r = cbm_mcp_handle_tool(srv, "index_repository", args);
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(strstr(r, "other-2134"));
    free(r);
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\"}", repo);
    r = cbm_mcp_handle_tool(srv, "index_repository", args);
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(strstr(r, "named-2134"));
    ASSERT_NOT_NULL(strstr(r, "other-2134"));
    ASSERT_NOT_NULL(strstr(r, "\"isError\":true"));
    free(r);
    r = cbm_mcp_handle_tool(srv, "list_projects", "{\"format\":\"json\"}");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(strstr(r, "\"structuredContent\""));
    ASSERT_EQ(i2134_count_occurrences(strstr(r, "\"structuredContent\""), canonical_repo), 2);
    free(r);

    cbm_mcp_server_free(srv);
    if (saved_cache_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_cache_copy, 1);
        free(saved_cache_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    th_rmtree(repo);
    th_rmtree(cache);
    PASS();
}

static char *i1578_call_index(cbm_mcp_server_t *srv, const char *repo_path, const char *name,
                              const char *mode, bool async_mode) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = doc ? yyjson_mut_obj(doc) : NULL;
    if (!doc || !root) {
        yyjson_mut_doc_free(doc);
        return NULL;
    }
    yyjson_mut_doc_set_root(doc, root);
    if (repo_path) {
        yyjson_mut_obj_add_str(doc, root, "repo_path", repo_path);
    }
    if (name) {
        yyjson_mut_obj_add_str(doc, root, "name", name);
    }
    if (mode) {
        yyjson_mut_obj_add_str(doc, root, "mode", mode);
    }
    if (async_mode) {
        yyjson_mut_obj_add_bool(doc, root, "async", true);
    }
    char *args = yyjson_mut_write(doc, 0, NULL);
    yyjson_mut_doc_free(doc);
    if (!args) {
        return NULL;
    }
    char *resp = cbm_mcp_handle_tool(srv, "index_repository", args);
    free(args);
    return resp;
}

static bool i1578_search_contains(cbm_mcp_server_t *srv, const char *project,
                                  const char *symbol_name) {
    char args[CBM_SZ_512];
    (void)snprintf(args, sizeof(args), "{\"project\":\"%s\",\"name_pattern\":\"^%s$\"}", project,
                   symbol_name);
    char *resp = cbm_mcp_handle_tool(srv, "search_graph", args);
    bool found = resp && !strstr(resp, "\"isError\":true") && strstr(resp, symbol_name) != NULL;
    free(resp);
    return found;
}

/* #1578: index_repository with a `name` that already belongs to a different
 * repository root must fail cleanly instead of silently replacing that index. */
TEST(tool_index_repository_refuses_name_override_collision_issue1578) {
    char repo_a[CBM_SZ_1K];
    char repo_b[CBM_SZ_1K];
    char cache[CBM_SZ_1K];
    int len_a = snprintf(repo_a, sizeof(repo_a), "%s/cbm-i1578a-XXXXXX", cbm_tmpdir());
    int len_b = snprintf(repo_b, sizeof(repo_b), "%s/cbm-i1578b-XXXXXX", cbm_tmpdir());
    int len_c = snprintf(cache, sizeof(cache), "%s/cbm-i1578c-XXXXXX", cbm_tmpdir());
    ASSERT_TRUE(len_a > 0 && (size_t)len_a < sizeof(repo_a));
    ASSERT_TRUE(len_b > 0 && (size_t)len_b < sizeof(repo_b));
    ASSERT_TRUE(len_c > 0 && (size_t)len_c < sizeof(cache));
    if (!cbm_mkdtemp(repo_a) || !cbm_mkdtemp(repo_b) || !cbm_mkdtemp(cache)) {
        FAIL("mkdtemp failed");
    }
    char canonical_a[CBM_SZ_4K];
    char canonical_b[CBM_SZ_4K];
    ASSERT_TRUE(cbm_canonical_path(repo_a, canonical_a, sizeof(canonical_a)) != 0);
    ASSERT_TRUE(cbm_canonical_path(repo_b, canonical_b, sizeof(canonical_b)) != 0);
    cbm_normalize_path_sep(canonical_a);
    cbm_normalize_path_sep(canonical_b);

    const char *saved_cache = getenv("CBM_CACHE_DIR");
    char *saved_cache_copy = saved_cache ? cbm_strdup(saved_cache) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);

    i1025_write_repo(repo_a, "func_a_1578");
    i1025_write_repo(repo_b, "func_b_1578");

    char sub_a[CBM_SZ_2K];
    int len_sub = snprintf(sub_a, sizeof(sub_a), "%s/sub", repo_a);
    ASSERT_TRUE(len_sub > 0 && (size_t)len_sub < sizeof(sub_a));
    ASSERT_EQ(cbm_mkdir(sub_a), 0);
    i1025_write_repo(sub_a, "func_sub_1578");

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);

    /* 1. Index repo_a under explicit name "shared-alias". */
    char *r = i1578_call_index(srv, repo_a, "shared-alias", "fast", false);
    ASSERT_NOT_NULL(r);
    ASSERT_NULL(strstr(r, "\"isError\":true"));
    ASSERT_NOT_NULL(strstr(r, "shared-alias"));
    free(r);
    ASSERT_TRUE(i1578_search_contains(srv, "shared-alias", "func_a_1578"));
    ASSERT_FALSE(i1578_search_contains(srv, "shared-alias", "func_b_1578"));

    /* 2. Colliding name override for repo_b must fail and preserve repo_a's index. */
    r = i1578_call_index(srv, repo_b, "shared-alias", "fast", false);
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(strstr(r, "\"isError\":true"));
    ASSERT_NOT_NULL(strstr(r, "shared-alias"));
    ASSERT_NOT_NULL(strstr(r, canonical_a));
    ASSERT_NOT_NULL(strstr(r, canonical_b));
    ASSERT_NOT_NULL(strstr(r, "delete_project('shared-alias') first."));
    free(r);
    ASSERT_TRUE(i1578_search_contains(srv, "shared-alias", "func_a_1578"));
    ASSERT_FALSE(i1578_search_contains(srv, "shared-alias", "func_b_1578"));

    /* 3. Normalized alias ("shared alias" -> "shared-alias") must also collide. */
    r = i1578_call_index(srv, repo_b, "shared alias", "fast", false);
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(strstr(r, "\"isError\":true"));
    ASSERT_NOT_NULL(strstr(r, "shared-alias"));
    free(r);
    ASSERT_TRUE(i1578_search_contains(srv, "shared-alias", "func_a_1578"));
    ASSERT_FALSE(i1578_search_contains(srv, "shared-alias", "func_b_1578"));

    /* 4. Traversal-shaped override ("../shared-alias") cannot escape or clobber. */
    r = i1578_call_index(srv, repo_b, "../shared-alias", "fast", false);
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(strstr(r, "\"isError\":true"));
    free(r);
    ASSERT_TRUE(i1578_search_contains(srv, "shared-alias", "func_a_1578"));
    ASSERT_FALSE(i1578_search_contains(srv, "shared-alias", "func_b_1578"));

    /* 5. A subdirectory of repo_a is a different root and must still collide. */
    r = i1578_call_index(srv, sub_a, "shared-alias", "fast", false);
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(strstr(r, "\"isError\":true"));
    ASSERT_NOT_NULL(strstr(r, "shared-alias"));
    free(r);
    ASSERT_TRUE(i1578_search_contains(srv, "shared-alias", "func_a_1578"));

    /* 7. Positive control: re-indexing repo_a with trailing slash succeeds. */
    i1025_write_repo(repo_a, "func_a_updated_1578");
    char repo_a_slash[CBM_SZ_2K];
    int len_slash = snprintf(repo_a_slash, sizeof(repo_a_slash), "%s/", repo_a);
    ASSERT_TRUE(len_slash > 0 && (size_t)len_slash < sizeof(repo_a_slash));
    r = i1578_call_index(srv, repo_a_slash, "shared-alias", "fast", false);
    ASSERT_NOT_NULL(r);
    ASSERT_NULL(strstr(r, "\"isError\":true"));
    ASSERT_NOT_NULL(strstr(r, "shared-alias"));
    free(r);
    ASSERT_TRUE(i1578_search_contains(srv, "shared-alias", "func_a_updated_1578"));

    /* 9. Positive control: non-ASCII override still works (#571) and blocks cross-root reuse. */
    const char *cjk_name = "\xe4\xb8\xad\xe6\x96\x87\xe5\x88\xab\xe5\x90\x8d";
    r = i1578_call_index(srv, repo_a, cjk_name, "fast", false);
    ASSERT_NOT_NULL(r);
    ASSERT_NULL(strstr(r, "\"isError\":true"));
    free(r);
    r = i1578_call_index(srv, repo_b, cjk_name, "fast", false);
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(strstr(r, "\"isError\":true"));
    free(r);

    /* 10. Positive control: after delete_project, repo_b can claim "shared-alias". */
    r = cbm_mcp_handle_tool(srv, "delete_project", "{\"project\":\"shared-alias\"}");
    ASSERT_NOT_NULL(r);
    ASSERT_NULL(strstr(r, "\"isError\":true"));
    free(r);
    r = i1578_call_index(srv, repo_b, "shared-alias", "fast", false);
    ASSERT_NOT_NULL(r);
    ASSERT_NULL(strstr(r, "\"isError\":true"));
    ASSERT_NOT_NULL(strstr(r, "shared-alias"));
    free(r);
    ASSERT_TRUE(i1578_search_contains(srv, "shared-alias", "func_b_1578"));
    ASSERT_FALSE(i1578_search_contains(srv, "shared-alias", "func_a_updated_1578"));

    /* 11. Recovery control: an empty/corrupt .db does not block re-indexing. */
    char corrupt_db[CBM_SZ_2K];
    int len_corrupt = snprintf(corrupt_db, sizeof(corrupt_db), "%s/corrupt-1578.db", cache);
    ASSERT_TRUE(len_corrupt > 0 && (size_t)len_corrupt < sizeof(corrupt_db));
    FILE *cf = cbm_fopen(corrupt_db, "wb");
    ASSERT_NOT_NULL(cf);
    ASSERT_EQ(fclose(cf), 0);
    r = i1578_call_index(srv, repo_b, "corrupt-1578", "fast", false);
    ASSERT_NOT_NULL(r);
    ASSERT_NULL(strstr(r, "\"isError\":true"));
    free(r);
    ASSERT_TRUE(i1578_search_contains(srv, "corrupt-1578", "func_b_1578"));

    /* 13. Long stored root + long project name (>4 KB refusal message) must not
     * truncate the trailing delete_project hint. */
    char long_name[101];
    memset(long_name, 'n', sizeof(long_name) - 1);
    long_name[sizeof(long_name) - 1] = '\0';
    char long_db[CBM_SZ_2K];
    int len_long_db = snprintf(long_db, sizeof(long_db), "%s/%s.db", cache, long_name);
    ASSERT_TRUE(len_long_db > 0 && (size_t)len_long_db < sizeof(long_db));
    char long_root[4101];
    long_root[0] = '/';
    memset(long_root + 1, 'r', sizeof(long_root) - 2);
    long_root[sizeof(long_root) - 1] = '\0';
    cbm_store_t *long_st = cbm_store_open_path(long_db);
    ASSERT_NOT_NULL(long_st);
    ASSERT_EQ(cbm_store_upsert_project(long_st, long_name, long_root), CBM_STORE_OK);
    cbm_store_close(long_st);
    char expected_long_hint[CBM_SZ_512];
    int len_long_hint = snprintf(expected_long_hint, sizeof(expected_long_hint),
                                 "delete_project('%s') first.", long_name);
    ASSERT_TRUE(len_long_hint > 0 && (size_t)len_long_hint < sizeof(expected_long_hint));
    r = i1578_call_index(srv, repo_b, long_name, "fast", false);
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(strstr(r, "\"isError\":true"));
    ASSERT_NOT_NULL(strstr(r, expected_long_hint));
    free(r);

    cbm_mcp_server_free(srv);
    if (saved_cache_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_cache_copy, 1);
        free(saved_cache_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    th_rmtree(repo_a);
    th_rmtree(repo_b);
    th_rmtree(cache);
    PASS();
}

/* #1578: two distinct roots whose path-derived names are equal must not share
 * one database either. */
TEST(tool_index_repository_refuses_derived_collision_issue1578) {
    char parent[CBM_SZ_1K];
    char cache[CBM_SZ_1K];
    int len_p = snprintf(parent, sizeof(parent), "%s/cbm-i1578d-XXXXXX", cbm_tmpdir());
    int len_c = snprintf(cache, sizeof(cache), "%s/cbm-i1578dc-XXXXXX", cbm_tmpdir());
    ASSERT_TRUE(len_p > 0 && (size_t)len_p < sizeof(parent));
    ASSERT_TRUE(len_c > 0 && (size_t)len_c < sizeof(cache));
    if (!cbm_mkdtemp(parent) || !cbm_mkdtemp(cache)) {
        FAIL("mkdtemp failed");
    }

    char repo_dash[CBM_SZ_2K];
    char repo_space[CBM_SZ_2K];
    int len_dash = snprintf(repo_dash, sizeof(repo_dash), "%s/app-one", parent);
    int len_space = snprintf(repo_space, sizeof(repo_space), "%s/app one", parent);
    ASSERT_TRUE(len_dash > 0 && (size_t)len_dash < sizeof(repo_dash));
    ASSERT_TRUE(len_space > 0 && (size_t)len_space < sizeof(repo_space));
    ASSERT_EQ(cbm_mkdir(repo_dash), 0);
    ASSERT_EQ(cbm_mkdir(repo_space), 0);

    char canonical_dash[CBM_SZ_4K];
    ASSERT_TRUE(cbm_canonical_path(repo_dash, canonical_dash, sizeof(canonical_dash)) != 0);
    cbm_normalize_path_sep(canonical_dash);

    const char *saved_cache = getenv("CBM_CACHE_DIR");
    char *saved_cache_copy = saved_cache ? cbm_strdup(saved_cache) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);

    i1025_write_repo(repo_dash, "derived_dash_fn");
    i1025_write_repo(repo_space, "derived_space_fn");

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);

    /* 1. Index "app-one" without an explicit name. */
    char *derived_name = cbm_project_name_from_path(canonical_dash);
    ASSERT_NOT_NULL(derived_name);
    char *r = i1578_call_index(srv, repo_dash, NULL, "fast", false);
    ASSERT_NOT_NULL(r);
    ASSERT_NULL(strstr(r, "\"isError\":true"));
    free(r);
    ASSERT_TRUE(i1578_search_contains(srv, derived_name, "derived_dash_fn"));

    /* 2. Indexing "app one" without a name derives the same key -> must refuse. */
    r = i1578_call_index(srv, repo_space, NULL, "fast", false);
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(strstr(r, "\"isError\":true"));
    ASSERT_NOT_NULL(strstr(r, derived_name));
    ASSERT_NOT_NULL(strstr(r, canonical_dash));
    free(r);
    ASSERT_TRUE(i1578_search_contains(srv, derived_name, "derived_dash_fn"));
    ASSERT_FALSE(i1578_search_contains(srv, derived_name, "derived_space_fn"));

    /* 3. Passing an explicit distinct name for "app one" succeeds. */
    r = i1578_call_index(srv, repo_space, "app-one-space", "fast", false);
    ASSERT_NOT_NULL(r);
    ASSERT_NULL(strstr(r, "\"isError\":true"));
    free(r);
    ASSERT_TRUE(i1578_search_contains(srv, "app-one-space", "derived_space_fn"));

    free(derived_name);
    cbm_mcp_server_free(srv);
    if (saved_cache_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_cache_copy, 1);
        free(saved_cache_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    th_rmtree(parent);
    th_rmtree(cache);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  PIPELINE-DEPENDENT TOOL HANDLERS
 * ══════════════════════════════════════════════════════════════════ */

TEST(tool_index_repository_missing_path) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":30,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"index_repository\","
                                   "\"arguments\":{}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "required"));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_get_code_snippet_missing_qn) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":31,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"get_code_snippet\","
                                   "\"arguments\":{}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "required"));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_get_code_snippet_not_found) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":32,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"get_code_snippet\","
                                   "\"arguments\":{\"qualified_name\":\"nonexistent.func\","
                                   "\"project\":\"nonexistent\"}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "not found"));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

/* Defined below. */
static bool is_valid_json_response(const char *json);

/* search_graph compiles name_pattern inside SQLite's REGEXP function. An
 * over-budget pattern is refused there, the row scan aborts, and the tool
 * reports the reason as a tool error instead of an empty result. The next call
 * answers normally. */
TEST(search_graph_oversized_name_pattern_is_tool_error) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    char *resp = cbm_mcp_handle_tool(
        srv, "search_graph",
        "{\"project\":\"test-project\",\"name_pattern\":\"((((a){14}){14}){14}){14}\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"isError\":true"));
    ASSERT_NOT_NULL(strstr(resp, "too large to compile"));
    free(resp);

    resp = cbm_mcp_handle_tool(
        srv, "search_graph", "{\"project\":\"test-project\",\"name_pattern\":\"^HandleRequest$\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_TRUE(strstr(resp, "\"isError\":true") == NULL);
    ASSERT_NOT_NULL(strstr(resp, "HandleRequest"));
    free(resp);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

TEST(tool_outer_request_scope_preserves_predispatch_cancel) {
    /* A cancellation that arrives between the start of the request and the
     * dispatch of its tool stays latched through the nested raw tool scope,
     * and does not leak into the next request. */
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    ASSERT_FALSE(cbm_mcp_server_cancel_active(srv)); /* nothing is running */
    cbm_store_t *store = cbm_mcp_server_store(srv);
    const char *project = "outer-scope-cancel";
    ASSERT_EQ(cbm_store_upsert_project(store, project, cbm_tmpdir()), CBM_STORE_OK);
    cbm_mcp_server_set_project(srv, project);
    const char *args = "{\"project\":\"outer-scope-cancel\",\"file_path\":\"src/a.c\"}";

    ASSERT_TRUE(cbm_mcp_server_request_scope_begin(srv));
    ASSERT_TRUE(cbm_mcp_server_cancel_active(srv));
    for (int i = 0; i < 2; i++) { /* the end of the first nested scope keeps it */
        char *cancelled = cbm_mcp_handle_tool(srv, "get_file_outline", args);
        ASSERT_NOT_NULL(cancelled);
        ASSERT_NOT_NULL(strstr(cancelled, "cancelled"));
        ASSERT_NOT_NULL(strstr(cancelled, "\"isError\":true"));
        free(cancelled);
    }
    cbm_mcp_server_request_scope_end(srv);

    ASSERT_FALSE(cbm_mcp_server_cancel_active(srv));
    char *next = cbm_mcp_handle_tool(srv, "get_file_outline", args);
    ASSERT_NOT_NULL(next);
    ASSERT_NULL(strstr(next, "cancelled"));
    ASSERT_NULL(strstr(next, "\"isError\":true"));
    free(next);
    cbm_mcp_server_free(srv);
    PASS();
}

/* Cancels the server's running request from inside the first pipeline log
 * record: the call is a raw one, so its request scope is the one that
 * cbm_mcp_handle_tool opened. */
static cbm_mcp_server_t *mcp_log_cancel_server;

static int mcp_log_cancel_attempts;

static bool mcp_log_cancel_accepted;

static void mcp_cancel_from_log(const char *line) {
    if (line && strstr(line, "msg=pipeline.") && mcp_log_cancel_attempts == 0) {
        mcp_log_cancel_attempts++;
        mcp_log_cancel_accepted = cbm_mcp_server_cancel_active(mcp_log_cancel_server);
    }
}

/* A raw cbm_mcp_handle_tool() call is one request lifetime: a cancellation
 * published from inside index_repository is accepted, stops the run before it
 * publishes a project DB, and does not poison the next request. */
TEST(tool_index_repository_early_raw_cancel_survives_index_entry) {
    char cache[256];
    char repo[256];
    snprintf(cache, sizeof(cache), "%s/cbm-mcp-raw-index-cache-XXXXXX", cbm_tmpdir());
    snprintf(repo, sizeof(repo), "%s/cbm-mcp-raw-index-repo-XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(cache));
    ASSERT_NOT_NULL(cbm_mkdtemp(repo));
    ASSERT_EQ(th_write_file(TH_PATH(repo, "main.c"), "int cancelled_fn(void) { return 1; }\n"), 0);
    char *saved_cache = mcp_test_env_swap("CBM_CACHE_DIR", cache);
    char *project = cbm_project_name_from_path(repo);
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(project);
    ASSERT_NOT_NULL(srv);

    char args[CBM_SZ_1K];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\",\"mode\":\"fast\"}", repo);
    char db_path[CBM_SZ_1K];
    snprintf(db_path, sizeof(db_path), "%s/%s.db", cache, project);

    mcp_log_cancel_server = srv;
    mcp_log_cancel_attempts = 0;
    mcp_log_cancel_accepted = false;
    CBMLogLevel previous_level = cbm_log_get_level();
    cbm_log_set_level(CBM_LOG_INFO);
    cbm_log_set_sink_ex(mcp_cancel_from_log, CBM_LOG_SINK_REPLACE);
    char *cancelled = cbm_mcp_handle_tool(srv, "index_repository", args);
    cbm_log_set_sink(NULL);
    cbm_log_set_level(previous_level);
    bool reported = cancelled && strstr(cancelled, "\"isError\":true");
    bool published = cbm_file_exists(db_path);
    free(cancelled);

    char *next = cbm_mcp_handle_tool(srv, "index_repository", args);
    bool next_indexed = response_contains_json_fragment(next, "\"status\":\"indexed\"");
    bool next_published = cbm_file_exists(db_path);
    free(next);

    cbm_mcp_server_free(srv);
    free(project);
    mcp_test_env_restore("CBM_CACHE_DIR", saved_cache);
    th_rmtree(cache);
    th_rmtree(repo);

    ASSERT_EQ(mcp_log_cancel_attempts, 1);
    ASSERT_TRUE(mcp_log_cancel_accepted);
    ASSERT_TRUE(reported);
    ASSERT_FALSE(published);
    ASSERT_TRUE(next_indexed);
    ASSERT_TRUE(next_published);
    PASS();
}

/* A query tool that meets a corrupt store names the corruption and leaves the
 * database, its committed WAL and the cache folder exactly as they are: no
 * rename, no rebuild, no backup. Repairing is the job of index_repository. */
TEST(tool_corrupt_store_is_reported_and_left_in_place) {
    char cache[256];
    snprintf(cache, sizeof(cache), "%s/cbm-mcp-corrupt-XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(cache));
    char *saved_cache = mcp_test_env_swap("CBM_CACHE_DIR", cache);

    const char *project = "corrupt-in-place";
    char db_path[CBM_SZ_1K];
    char wal_path[CBM_SZ_1K];
    snprintf(db_path, sizeof(db_path), "%s/%s.db", cache, project);
    snprintf(wal_path, sizeof(wal_path), "%s-wal", db_path);
    cbm_store_t *writer = mcp_open_corrupt_project_store_with_wal(cache, project);
    ASSERT_NOT_NULL(writer);
    ASSERT_TRUE(cbm_file_exists(wal_path));

    long db_len = 0;
    long wal_len = 0;
    unsigned char *db_before = mcp_read_file_bytes(db_path, &db_len);
    unsigned char *wal_before = mcp_read_file_bytes(wal_path, &wal_len);
    ASSERT_NOT_NULL(db_before);
    ASSERT_NOT_NULL(wal_before);
    ASSERT_TRUE(db_len > 0 && wal_len > 0);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    char *resp = cbm_mcp_handle_tool(srv, "search_graph",
                                     "{\"project\":\"corrupt-in-place\",\"name_pattern\":\".*\"}");
    bool reported = resp && strstr(resp, "\"isError\":true") && strstr(resp, "corrupt") &&
                    !strstr(resp, "project not found");
    bool db_unchanged = mcp_file_matches_snapshot(db_path, db_before, db_len);
    bool wal_unchanged = mcp_file_matches_snapshot(wal_path, wal_before, wal_len);
    int artifacts = mcp_count_directory_entries_with_prefix(cache, "corrupt-in-place.db.");

    free(resp);
    cbm_mcp_server_free(srv);
    free(db_before);
    free(wal_before);
    cbm_store_close(writer);
    mcp_test_env_restore("CBM_CACHE_DIR", saved_cache);
    th_rmtree(cache);

    ASSERT_TRUE(reported);
    ASSERT_TRUE(db_unchanged);
    ASSERT_TRUE(wal_unchanged);
    ASSERT_EQ(artifacts, 0);
    PASS();
}

/* #1211: list_projects only ever advertises the project NAME, never the
 * repo_path, but re-indexing by that same name (the natural next call) used
 * to fall straight to "repo_path is required" because nothing resolved the
 * name back to its stored root_path. Index once by repo_path, then re-index
 * by project name alone and confirm it actually indexes instead of erroring. */
TEST(tool_index_repository_resolves_root_path_from_project_name_issue1211) {
    char tmp_dir[256];
    snprintf(tmp_dir, sizeof(tmp_dir), "/tmp/cbm-index-byname-test-XXXXXX");
    if (!cbm_mkdtemp(tmp_dir)) {
        FAIL("cbm_mkdtemp failed");
    }
    char cache[256];
    snprintf(cache, sizeof(cache), "/tmp/cbm-index-byname-cache-XXXXXX");
    if (!cbm_mkdtemp(cache)) {
        cbm_rmdir(tmp_dir);
        FAIL("cbm_mkdtemp failed");
    }

    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);

    char src_path[512];
    snprintf(src_path, sizeof(src_path), "%s/main.c", tmp_dir);
    FILE *fp = fopen(src_path, "w");
    ASSERT_NOT_NULL(fp);
    fputs("int main(void) { return 0; }\n", fp);
    fclose(fp);

    char *project = cbm_project_name_from_path(tmp_dir);
    ASSERT_NOT_NULL(project);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);

    char index_args[1024];
    snprintf(index_args, sizeof(index_args), "{\"repo_path\":\"%s\",\"mode\":\"fast\"}", tmp_dir);
    char *resp = cbm_mcp_handle_tool(srv, "index_repository", index_args);
    ASSERT_NOT_NULL(resp);
    ASSERT(response_contains_json_fragment(resp, "\"status\":\"indexed\""));
    free(resp);

    char by_name_args[512];
    snprintf(by_name_args, sizeof(by_name_args), "{\"project\":\"%s\",\"mode\":\"fast\"}", project);
    resp = cbm_mcp_handle_tool(srv, "index_repository", by_name_args);
    ASSERT_NOT_NULL(resp);
    ASSERT_NULL(strstr(resp, "repo_path is required"));
    ASSERT(response_contains_json_fragment(resp, "\"status\":\"indexed\""));
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_project_db(cache, project);
    restore_cache_dir(saved_copy);
    free(saved_copy);
    free(project);
    remove(src_path);
    cbm_rmdir(cache);
    cbm_rmdir(tmp_dir);
    PASS();
}

/* Same gap, opposite outcome: a project name that was never indexed has no
 * stored root_path to resolve, so it must still fail with the same clear
 * "repo_path is required" error rather than a resolver crash or silent
 * no-op. Guards the fallback path the fix above added. */
TEST(tool_index_repository_unknown_project_name_still_requires_repo_path) {
    char cache[256];
    snprintf(cache, sizeof(cache), "/tmp/cbm-index-byname-unknown-cache-XXXXXX");
    if (!cbm_mkdtemp(cache)) {
        FAIL("cbm_mkdtemp failed");
    }
    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);

    char *resp =
        cbm_mcp_handle_tool(srv, "index_repository", "{\"project\":\"never-indexed-project\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "repo_path is required"));
    free(resp);

    cbm_mcp_server_free(srv);
    restore_cache_dir(saved_copy);
    free(saved_copy);
    cbm_rmdir(cache);
    PASS();
}

/* "." is the working directory: its project gets the name of the real path, not
 * "root" or ".", and a second run updates the same project. */
TEST(tool_index_repository_dot_uses_absolute_project_key) {
    char repo[256];
    char cache[256];
    snprintf(repo, sizeof(repo), "/tmp/cbm-index-dot-XXXXXX");
    snprintf(cache, sizeof(cache), "/tmp/cbm-index-dot-cache-XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(repo));
    ASSERT_NOT_NULL(cbm_mkdtemp(cache));
    char *saved_cache = mcp_test_env_swap("CBM_CACHE_DIR", cache);
    ASSERT_EQ(th_write_file(TH_PATH(repo, "main.c"), "int dot_fn(void) { return 1; }\n"), 0);
    char *project = cbm_project_name_from_path(repo);
    ASSERT_NOT_NULL(project);
    char expected[CBM_SZ_512];
    snprintf(expected, sizeof(expected), "\"project\":\"%s\"", project);
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);

    char old_cwd[CBM_SZ_4K];
    ASSERT_NOT_NULL(cbm_getcwd(old_cwd, sizeof(old_cwd)));
    char *replies[2];
    ASSERT_EQ(cbm_chdir(repo), 0);
    for (int i = 0; i < 2; i++) {
        replies[i] =
            cbm_mcp_handle_tool(srv, "index_repository", "{\"repo_path\":\".\",\"mode\":\"fast\"}");
    }
    ASSERT_EQ(cbm_chdir(old_cwd), 0);
    for (int i = 0; i < 2; i++) {
        ASSERT_NOT_NULL(replies[i]);
        ASSERT_TRUE(response_contains_json_fragment(replies[i], "\"status\":\"indexed\""));
        ASSERT_TRUE(response_contains_json_fragment(replies[i], expected));
        free(replies[i]);
    }

    cbm_mcp_server_free(srv);
    free(project);
    mcp_test_env_restore("CBM_CACHE_DIR", saved_cache);
    th_rmtree(repo);
    th_rmtree(cache);
    PASS();
}

/* Create an MCP server pre-populated with nodes/edges.
 * Writes a source file to tmp_dir/project/main.cpp.
 * Caller must free the server with cbm_mcp_server_free and
 * unlink the source file + rmdir manually. */
static cbm_mcp_server_t *setup_snippet_server(char *tmp_dir, size_t tmp_sz) {
    /* Create temp dir */
    snprintf(tmp_dir, tmp_sz, "/tmp/cbm_snippet_test_XXXXXX");
    if (!cbm_mkdtemp(tmp_dir))
        return NULL;

    char proj_dir[512];
    snprintf(proj_dir, sizeof(proj_dir), "%s/project", tmp_dir);
    cbm_mkdir(proj_dir);

    /* Write sample source file */
    char src_path[512];
    snprintf(src_path, sizeof(src_path), "%s/main.cpp", proj_dir);
    FILE *fp = fopen(src_path, "w");
    if (!fp)
        return NULL;
    fprintf(fp, "#include \"orders.h\"\n"
                "\n"
                "Error HandleRequest() {\n"
                "\treturn kOk;\n"
                "}\n"
                "\n"
                "void ProcessOrder(int id) {\n"
                "\t// process\n"
                "}\n"
                "\n"
                "void Run() {\n"
                "\t// server\n"
                "}\n");
    fclose(fp);

    /* Create server with in-memory store */
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    if (!srv)
        return NULL;

    cbm_store_t *st = cbm_mcp_server_store(srv);
    if (!st) {
        cbm_mcp_server_free(srv);
        return NULL;
    }

    const char *proj_name = "test-project";
    cbm_mcp_server_set_project(srv, proj_name);
    cbm_store_upsert_project(st, proj_name, proj_dir);

    /* Create nodes */
    cbm_node_t n_hr = {0};
    n_hr.project = proj_name;
    n_hr.label = "Function";
    n_hr.name = "HandleRequest";
    n_hr.qualified_name = "test-project.cmd.server.main.HandleRequest";
    n_hr.file_path = "main.cpp";
    n_hr.start_line = 3;
    n_hr.end_line = 5;
    n_hr.properties_json = "{\"signature\":\"Error HandleRequest()\","
                           "\"return_type\":\"error\","
                           "\"is_exported\":true,"
                           "\"base_classes\":[\"HandlerBase\",\"Audited\"]}";
    int64_t id_hr = cbm_store_upsert_node(st, &n_hr);

    cbm_node_t n_po = {0};
    n_po.project = proj_name;
    n_po.label = "Function";
    n_po.name = "ProcessOrder";
    n_po.qualified_name = "test-project.cmd.server.main.ProcessOrder";
    n_po.file_path = "main.cpp";
    n_po.start_line = 7;
    n_po.end_line = 9;
    n_po.properties_json = "{\"signature\":\"void ProcessOrder(int id)\"}";
    int64_t id_po = cbm_store_upsert_node(st, &n_po);

    cbm_node_t n_run1 = {0};
    n_run1.project = proj_name;
    n_run1.label = "Function";
    n_run1.name = "Run";
    n_run1.qualified_name = "test-project.cmd.server.Run";
    n_run1.file_path = "main.cpp";
    n_run1.start_line = 11;
    n_run1.end_line = 13;
    int64_t id_run1 = cbm_store_upsert_node(st, &n_run1);

    cbm_node_t n_run2 = {0};
    n_run2.project = proj_name;
    n_run2.label = "Function";
    n_run2.name = "Run";
    n_run2.qualified_name = "test-project.cmd.worker.Run";
    n_run2.file_path = "main.cpp";
    n_run2.start_line = 11;
    n_run2.end_line = 13;
    cbm_store_upsert_node(st, &n_run2);

    /* Create edges: HandleRequest -> ProcessOrder, HandleRequest -> Run1 */
    cbm_edge_t e1 = {.project = proj_name, .source_id = id_hr, .target_id = id_po, .type = "CALLS"};
    cbm_store_insert_edge(st, &e1);

    cbm_edge_t e2 = {
        .project = proj_name, .source_id = id_hr, .target_id = id_run1, .type = "CALLS"};
    cbm_store_insert_edge(st, &e2);
    (void)id_run1; /* run1 used for edge above */

    return srv;
}

/* Cleanup temp files created by setup_snippet_server */
static void cleanup_snippet_dir(const char *tmp_dir) {
    (void)th_rmtree(tmp_dir);
}

/* Extract the inner "text" value from an MCP tool result JSON.
 * The MCP envelope is: {"content":[{"type":"text","text":"<inner json>"}]}
 * This returns the unescaped inner JSON. Caller must free. */
static char *extract_text_content(const char *mcp_result) {
    if (!mcp_result)
        return NULL;
    yyjson_doc *doc = yyjson_read(mcp_result, strlen(mcp_result), 0);
    if (!doc)
        return strdup(mcp_result); /* fallback */
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *content = yyjson_obj_get(root, "content");
    if (!content) {
        /* Handle JSON-RPC wrapper: {"jsonrpc":...,"result":{"content":[...]}} */
        yyjson_val *rpc_result = yyjson_obj_get(root, "result");
        if (rpc_result) {
            content = yyjson_obj_get(rpc_result, "content");
        }
    }
    if (!content || !yyjson_is_arr(content)) {
        yyjson_doc_free(doc);
        return strdup(mcp_result);
    }
    yyjson_val *item = yyjson_arr_get(content, 0);
    if (!item) {
        yyjson_doc_free(doc);
        return strdup(mcp_result);
    }
    yyjson_val *text = yyjson_obj_get(item, "text");
    const char *str = yyjson_get_str(text);
    char *result = str ? strdup(str) : strdup(mcp_result);
    yyjson_doc_free(doc);
    return result;
}

/* Call get_code_snippet and extract inner text content.
 * Caller must free returned string. */
static char *call_snippet(cbm_mcp_server_t *srv, const char *args_json) {
    yyjson_doc *input_doc = yyjson_read(args_json, strlen(args_json), 0);
    if (!input_doc) {
        return NULL;
    }
    yyjson_mut_doc *request_doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *request = yyjson_val_mut_copy(request_doc, yyjson_doc_get_root(input_doc));
    yyjson_mut_doc_set_root(request_doc, request);
    yyjson_mut_obj_add_str(request_doc, request, "format", "json");
    char *json_args = yyjson_mut_write(request_doc, 0, NULL);
    yyjson_mut_doc_free(request_doc);
    yyjson_doc_free(input_doc);
    char *raw = cbm_mcp_handle_tool(srv, "get_code_snippet", json_args);
    free(json_args);
    char *text = extract_text_content(raw);
    free(raw);
    return text;
}

static bool is_valid_json_response(const char *json) {
    if (!json) {
        return false;
    }
    yyjson_doc *doc = yyjson_read(json, strlen(json), 0);
    if (!doc) {
        return false;
    }
    yyjson_doc_free(doc);
    return true;
}

static bool snippet_source_has_replacement(const char *json) {
    yyjson_doc *doc = yyjson_read(json, strlen(json), 0);
    if (!doc) {
        return false;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *source = yyjson_obj_get(root, "source");
    const char *source_str = yyjson_get_str(source);
    bool found = source_str && strstr(source_str, "\xEF\xBF\xBD");
    yyjson_doc_free(doc);
    return found;
}

/* ── TestSnippet_ExactQN ──────────────────────────────────────── */

TEST(snippet_exact_qn) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    char *resp =
        call_snippet(srv, "{\"qualified_name\":\"test-project.cmd.server.main.HandleRequest\","
                          "\"project\":\"test-project\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"name\":\"HandleRequest\""));
    ASSERT_NOT_NULL(strstr(resp, "\"source\""));
    /* Exact match should NOT have match_method */
    ASSERT_NULL(strstr(resp, "\"match_method\""));
    /* No property-blob spill: the source IS the payload (signature and
     * docstring are literally in it); metrics live behind search_graph
     * fields=[...]. */
    ASSERT_NULL(strstr(resp, "\"signature\""));
    ASSERT_NULL(strstr(resp, "\"return_type\""));
    /* Caller/callee counts: 0 callers, 2 callees */
    ASSERT_NOT_NULL(strstr(resp, "\"callers\":0"));
    ASSERT_NOT_NULL(strstr(resp, "\"callees\":2"));
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* ── TestSnippet_QNSuffix ─────────────────────────────────────── */

TEST(snippet_qn_suffix) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    char *resp = call_snippet(srv, "{\"qualified_name\":\"main.HandleRequest\","
                                   "\"project\":\"test-project\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"name\":\"HandleRequest\""));
    ASSERT_NOT_NULL(strstr(resp, "\"match_method\":\"suffix\""));
    ASSERT_NOT_NULL(strstr(resp, "\"source\""));
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* ── TestSnippet_UniqueShortName ──────────────────────────────── */

TEST(snippet_unique_short_name) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    /* "ProcessOrder" is unique — suffix tier matches (QN ends with .ProcessOrder) */
    char *resp = call_snippet(srv, "{\"qualified_name\":\"ProcessOrder\","
                                   "\"project\":\"test-project\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"name\":\"ProcessOrder\""));
    ASSERT_NOT_NULL(strstr(resp, "\"match_method\":\"suffix\""));
    ASSERT_NOT_NULL(strstr(resp, "\"source\""));
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* ── C-macro namespace (PR C1) ────────────────────────────────── */

/* A C macro's QN ends in "#macro", which no caller spells. get_code_snippet
 * still returns the macro for its short name, for a dotted suffix and for the
 * QN it had before the fence (`<module>.<NAME>`); when a definition owns that
 * QN or that name, the definition is the answer. */
TEST(snippet_c_macro_namespace_c1) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);

    cbm_node_t only_macro = {.project = "test-project",
                             .label = "Macro",
                             .name = "MAX_LEN",
                             .qualified_name = "test-project.lib.cfg.MAX_LEN#macro",
                             .file_path = "main.cpp",
                             .start_line = 7,
                             .end_line = 8};
    cbm_node_t type = {.project = "test-project",
                       .label = "Type",
                       .name = "state_t",
                       .qualified_name = "test-project.lib.xx.state_t",
                       .file_path = "main.cpp",
                       .start_line = 3,
                       .end_line = 3};
    cbm_node_t shadowed_macro = {.project = "test-project",
                                 .label = "Macro",
                                 .name = "state_t",
                                 .qualified_name = "test-project.lib.xx.state_t#macro",
                                 .file_path = "main.cpp",
                                 .start_line = 11,
                                 .end_line = 12};
    ASSERT_GT(cbm_store_upsert_node(st, &only_macro), 0);
    ASSERT_GT(cbm_store_upsert_node(st, &type), 0);
    ASSERT_GT(cbm_store_upsert_node(st, &shadowed_macro), 0);

    static const char *const macro_inputs[] = {
        "{\"qualified_name\":\"MAX_LEN\",\"project\":\"test-project\"}",
        "{\"qualified_name\":\"cfg.MAX_LEN\",\"project\":\"test-project\"}",
        "{\"qualified_name\":\"test-project.lib.cfg.MAX_LEN\",\"project\":\"test-project\"}",
        "{\"qualified_name\":\"test-project.lib.cfg.MAX_LEN#macro\",\"project\":\"test-project\"}"};
    for (size_t i = 0; i < sizeof(macro_inputs) / sizeof(macro_inputs[0]); i++) {
        char *resp = call_snippet(srv, macro_inputs[i]);
        ASSERT_NOT_NULL(resp);
        if (!strstr(resp, "\"qualified_name\":\"test-project.lib.cfg.MAX_LEN#macro\"")) {
            fprintf(stderr, "  [c1-snippet] %s -> %.300s\n", macro_inputs[i], resp);
        }
        ASSERT_NOT_NULL(strstr(resp, "\"qualified_name\":\"test-project.lib.cfg.MAX_LEN#macro\""));
        ASSERT_NOT_NULL(strstr(resp, "\"label\":\"Macro\""));
        free(resp);
    }

    static const char *const definition_inputs[] = {
        "{\"qualified_name\":\"test-project.lib.xx.state_t\",\"project\":\"test-project\"}",
        "{\"qualified_name\":\"xx.state_t\",\"project\":\"test-project\"}",
        "{\"qualified_name\":\"state_t\",\"project\":\"test-project\"}"};
    for (size_t i = 0; i < sizeof(definition_inputs) / sizeof(definition_inputs[0]); i++) {
        char *resp = call_snippet(srv, definition_inputs[i]);
        ASSERT_NOT_NULL(resp);
        if (!strstr(resp, "\"label\":\"Type\"")) {
            fprintf(stderr, "  [c1-snippet] %s -> %.300s\n", definition_inputs[i], resp);
        }
        ASSERT_NOT_NULL(strstr(resp, "\"qualified_name\":\"test-project.lib.xx.state_t\""));
        ASSERT_NOT_NULL(strstr(resp, "\"label\":\"Type\""));
        free(resp);
    }

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* ── TestSnippet_NameTier ─────────────────────────────────────── */

TEST(snippet_name_tier) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    /* "HandleRequest" — suffix tier finds it (QN ends with .HandleRequest) */
    char *resp = call_snippet(srv, "{\"qualified_name\":\"HandleRequest\","
                                   "\"project\":\"test-project\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"name\":\"HandleRequest\""));
    ASSERT_NOT_NULL(strstr(resp, "\"match_method\":\"suffix\""));
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* ── TestSnippet_AmbiguousShortName ───────────────────────────── */

TEST(snippet_ambiguous_short_name) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    /* "Run" matches 2 nodes — should return suggestions */
    char *resp = call_snippet(srv, "{\"qualified_name\":\"Run\","
                                   "\"project\":\"test-project\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"status\":\"ambiguous\""));
    ASSERT_NOT_NULL(strstr(resp, "\"message\""));
    ASSERT_NOT_NULL(strstr(resp, "\"suggestions\""));
    /* Must NOT have "error" key */
    ASSERT_NULL(strstr(resp, "\"error\""));
    /* Must NOT have "source" */
    ASSERT_NULL(strstr(resp, "\"source\""));
    /* Should have at least 2 suggestions with qualified_name */
    ASSERT_NOT_NULL(strstr(resp, "test-project.cmd.server.Run"));
    ASSERT_NOT_NULL(strstr(resp, "test-project.cmd.worker.Run"));
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* ── TestSnippet_NotFound ─────────────────────────────────────── */

TEST(snippet_not_found) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    char *resp = call_snippet(srv, "{\"qualified_name\":\"CompletelyNonexistentFunctionXYZ123\","
                                   "\"project\":\"test-project\"}");
    ASSERT_NOT_NULL(resp);
    /* Should return error or suggestions */
    ASSERT_TRUE(strstr(resp, "not found") || strstr(resp, "suggestions"));
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* ── TestSnippet_FuzzySuggestions ─────────────────────────────── */

TEST(snippet_fuzzy_suggestions) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    /* "Handle" is not an exact QN or suffix — should get not-found guidance */
    char *resp = call_snippet(srv, "{\"qualified_name\":\"Handle\","
                                   "\"project\":\"test-project\"}");
    ASSERT_NOT_NULL(resp);
    /* Should guide user to search_graph */
    ASSERT_NOT_NULL(strstr(resp, "search_graph"));
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* ── TestSnippet_EnrichedProperties ───────────────────────────── */

TEST(snippet_enriched_properties) {
    /* GUARD (inverted since the compact-output change): the snippet response
     * carries the verbatim source plus location/degree/coverage metadata and
     * NOTHING from the node's property blob — no signature/return_type/
     * is_exported duplication, and never the fp/sp/bt similarity internals
     * (41% of the legacy response). */
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    char *resp =
        call_snippet(srv, "{\"qualified_name\":\"test-project.cmd.server.main.HandleRequest\","
                          "\"project\":\"test-project\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"source\""));
    ASSERT_NULL(strstr(resp, "\"signature\""));
    ASSERT_NULL(strstr(resp, "\"return_type\""));
    ASSERT_NULL(strstr(resp, "\"is_exported\""));
    ASSERT_NULL(strstr(resp, "\"fp\""));
    ASSERT_NULL(strstr(resp, "\"bt\""));
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* ── TestSnippet_FuzzyLastSegment ─────────────────────────────── */

TEST(snippet_fuzzy_last_segment) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    /* "auth.handlers.HandleRequest" — suffix match should find HandleRequest */
    char *resp = call_snippet(srv, "{\"qualified_name\":\"auth.handlers.HandleRequest\","
                                   "\"project\":\"test-project\"}");
    ASSERT_NOT_NULL(resp);
    /* Should either find it via suffix or guide to search_graph */
    ASSERT_TRUE(strstr(resp, "HandleRequest") != NULL || strstr(resp, "search_graph") != NULL);
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* ── TestSnippet_AutoResolve_Default ──────────────────────────── */

TEST(snippet_auto_resolve_default) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    /* "Run" is ambiguous (2 candidates). Without auto_resolve → suggestions */
    char *resp = call_snippet(srv, "{\"qualified_name\":\"Run\","
                                   "\"project\":\"test-project\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"status\":\"ambiguous\""));
    ASSERT_NULL(strstr(resp, "\"source\""));
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* ── TestSnippet_AutoResolve_Enabled ──────────────────────────── */

TEST(snippet_auto_resolve_enabled) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    /* "Run" — suffix match should find candidates or guide to search */
    char *resp = call_snippet(srv, "{\"qualified_name\":\"Run\","
                                   "\"project\":\"test-project\"}");
    ASSERT_NOT_NULL(resp);
    /* "Run" matches multiple nodes via suffix → should get suggestions or source */
    ASSERT_TRUE(strstr(resp, "Run") != NULL);
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* ── TestSnippet_IncludeNeighbors_Default ─────────────────────── */

TEST(snippet_include_neighbors_default) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    char *resp =
        call_snippet(srv, "{\"qualified_name\":\"test-project.cmd.server.main.HandleRequest\","
                          "\"project\":\"test-project\"}");
    ASSERT_NOT_NULL(resp);
    /* Without include_neighbors → NO caller_names/callee_names */
    ASSERT_NULL(strstr(resp, "\"caller_names\""));
    ASSERT_NULL(strstr(resp, "\"callee_names\""));
    /* But should still have counts */
    ASSERT_NOT_NULL(strstr(resp, "\"callers\""));
    ASSERT_NOT_NULL(strstr(resp, "\"callees\""));
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* ── TestSnippet_IncludeNeighbors_Enabled ─────────────────────── */

TEST(snippet_include_neighbors_enabled) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    char *resp =
        call_snippet(srv, "{\"qualified_name\":\"test-project.cmd.server.main.HandleRequest\","
                          "\"include_neighbors\":true,\"project\":\"test-project\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"source\""));
    /* HandleRequest has 0 callers → no caller_names array */
    ASSERT_NULL(strstr(resp, "\"caller_names\""));
    /* HandleRequest has 2 callees: ProcessOrder and Run */
    ASSERT_NOT_NULL(strstr(resp, "\"callee_names\""));
    ASSERT_NOT_NULL(strstr(resp, "ProcessOrder"));
    ASSERT_NOT_NULL(strstr(resp, "Run"));
    free(resp);

    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* ── TestSnippet_SourceInvalidUtf8 ────────────────────────────── */

TEST(snippet_source_invalid_utf8) {
    char tmp[256];
    cbm_mcp_server_t *srv = setup_snippet_server(tmp, sizeof(tmp));
    ASSERT_NOT_NULL(srv);

    char src_path[512];
    snprintf(src_path, sizeof(src_path), "%s/project/main.cpp", tmp);
    FILE *fp = fopen(src_path, "wb");
    ASSERT_NOT_NULL(fp);
    static const char source[] = "#include \"orders.h\"\n\nError HandleRequest() {\n"
                                 "\t// \xC0\xD4\xB7\xC2\n\treturn kOk;\n}\n";
    ASSERT_EQ(fwrite(source, 1, sizeof(source) - 1, fp), sizeof(source) - 1);
    ASSERT_EQ(fclose(fp), 0);

    char *raw =
        cbm_mcp_handle_tool(srv, "get_code_snippet",
                            "{\"qualified_name\":\"test-project.cmd.server.main.HandleRequest\","
                            "\"project\":\"test-project\",\"format\":\"json\"}");
    ASSERT_TRUE(is_valid_json_response(raw));
    char *resp = extract_text_content(raw);
    ASSERT_NOT_NULL(resp);
    ASSERT_TRUE(is_valid_json_response(resp));
    ASSERT_NULL(strstr(resp, "\xC0\xD4"));
    ASSERT_NOT_NULL(strstr(resp, "HandleRequest"));
    ASSERT_NOT_NULL(strstr(resp, "return kOk;"));
    ASSERT_TRUE(snippet_source_has_replacement(resp));

    free(resp);
    free(raw);
    cbm_mcp_server_free(srv);
    cleanup_snippet_dir(tmp);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  JSON-RPC PARSING — EDGE CASES
 * ══════════════════════════════════════════════════════════════════ */

TEST(jsonrpc_parse_empty_string) {
    cbm_jsonrpc_request_t req = {0};
    int rc = cbm_jsonrpc_parse("", &req);
    ASSERT_EQ(rc, -1);
    cbm_jsonrpc_request_free(&req);
    PASS();
}

TEST(jsonrpc_parse_missing_jsonrpc_field) {
    /* jsonrpc field absent — parser defaults to "2.0" if method present */
    const char *line = "{\"id\":1,\"method\":\"initialize\",\"params\":{}}";
    cbm_jsonrpc_request_t req = {0};
    int rc = cbm_jsonrpc_parse(line, &req);
    ASSERT_EQ(rc, 0);
    ASSERT_STR_EQ(req.jsonrpc, "2.0");
    ASSERT_STR_EQ(req.method, "initialize");
    ASSERT_TRUE(req.has_id);
    cbm_jsonrpc_request_free(&req);
    PASS();
}

TEST(jsonrpc_parse_missing_method) {
    /* method is required — should fail */
    const char *line = "{\"jsonrpc\":\"2.0\",\"id\":1,\"params\":{}}";
    cbm_jsonrpc_request_t req = {0};
    int rc = cbm_jsonrpc_parse(line, &req);
    ASSERT_EQ(rc, -1);
    cbm_jsonrpc_request_free(&req);
    PASS();
}

TEST(jsonrpc_parse_string_id) {
    /* JSON-RPC §4: string and numeric ids are distinct. A string id is
     * preserved verbatim (issue #253), never coerced to a number. */
    const char *line = "{\"jsonrpc\":\"2.0\",\"id\":\"99\",\"method\":\"tools/list\"}";
    cbm_jsonrpc_request_t req = {0};
    int rc = cbm_jsonrpc_parse(line, &req);
    ASSERT_EQ(rc, 0);
    ASSERT_TRUE(req.has_id);
    ASSERT_NOT_NULL(req.id_str);
    ASSERT_STR_EQ(req.id_str, "99");
    ASSERT_STR_EQ(req.method, "tools/list");
    cbm_jsonrpc_request_free(&req);
    PASS();
}

TEST(jsonrpc_parse_no_params) {
    /* Request with no params field — params_raw should be NULL */
    const char *line = "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/list\"}";
    cbm_jsonrpc_request_t req = {0};
    int rc = cbm_jsonrpc_parse(line, &req);
    ASSERT_EQ(rc, 0);
    ASSERT_NULL(req.params_raw);
    ASSERT_EQ(req.id, 5);
    cbm_jsonrpc_request_free(&req);
    PASS();
}

TEST(jsonrpc_parse_extra_whitespace) {
    /* Leading/trailing whitespace and internal spacing in JSON */
    const char *line = "  { \"jsonrpc\" : \"2.0\" , \"id\" : 7 , \"method\" : \"ping\" }  ";
    cbm_jsonrpc_request_t req = {0};
    int rc = cbm_jsonrpc_parse(line, &req);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(req.id, 7);
    ASSERT_STR_EQ(req.method, "ping");
    cbm_jsonrpc_request_free(&req);
    PASS();
}

TEST(jsonrpc_parse_array_not_object) {
    /* JSON array at root — not a valid JSON-RPC request */
    cbm_jsonrpc_request_t req = {0};
    int rc = cbm_jsonrpc_parse("[1,2,3]", &req);
    ASSERT_EQ(rc, -1);
    cbm_jsonrpc_request_free(&req);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  ARGUMENT EXTRACTION — EDGE CASES
 * ══════════════════════════════════════════════════════════════════ */

TEST(mcp_get_string_arg_empty_json) {
    /* Empty JSON string — yyjson_read fails → NULL */
    char *val = cbm_mcp_get_string_arg("", "key");
    ASSERT_NULL(val);
    PASS();
}

TEST(mcp_get_string_arg_empty_object) {
    /* Valid JSON with no keys → NULL for any key */
    char *val = cbm_mcp_get_string_arg("{}", "key");
    ASSERT_NULL(val);
    PASS();
}

TEST(mcp_get_string_arg_nested_value) {
    /* Value is an object, not a string → should return NULL */
    const char *args = "{\"config\":{\"nested\":true},\"name\":\"hello\"}";
    char *val = cbm_mcp_get_string_arg(args, "config");
    ASSERT_NULL(val); /* not a string type */
    val = cbm_mcp_get_string_arg(args, "name");
    ASSERT_NOT_NULL(val);
    ASSERT_STR_EQ(val, "hello");
    free(val);
    PASS();
}

TEST(mcp_get_string_arg_int_value) {
    /* Value is an integer, not a string → NULL */
    char *val = cbm_mcp_get_string_arg("{\"count\":42}", "count");
    ASSERT_NULL(val);
    PASS();
}

TEST(mcp_get_int_arg_empty_json) {
    int val = cbm_mcp_get_int_arg("", "key", 99);
    ASSERT_EQ(val, 99);
    PASS();
}

TEST(mcp_get_int_arg_string_value) {
    /* Value is a string, not int → should return default */
    int val = cbm_mcp_get_int_arg("{\"limit\":\"ten\"}", "limit", 5);
    ASSERT_EQ(val, 5);
    PASS();
}

TEST(mcp_get_int_arg_bool_value) {
    /* Value is a bool, not int → default */
    int val = cbm_mcp_get_int_arg("{\"flag\":true}", "flag", -1);
    ASSERT_EQ(val, -1);
    PASS();
}

TEST(mcp_get_bool_arg_empty_json) {
    bool val = cbm_mcp_get_bool_arg("", "key");
    ASSERT_FALSE(val);
    PASS();
}

TEST(mcp_get_bool_arg_int_value) {
    /* Value is int 1, not bool → should return false */
    bool val = cbm_mcp_get_bool_arg("{\"flag\":1}", "flag");
    ASSERT_FALSE(val);
    PASS();
}

TEST(mcp_get_tool_name_empty_json) {
    char *name = cbm_mcp_get_tool_name("");
    ASSERT_NULL(name);
    PASS();
}

TEST(mcp_get_tool_name_missing_name) {
    char *name = cbm_mcp_get_tool_name("{\"arguments\":{}}");
    ASSERT_NULL(name);
    PASS();
}

TEST(mcp_get_arguments_empty_json) {
    char *args = cbm_mcp_get_arguments("");
    ASSERT_NULL(args);
    PASS();
}

TEST(mcp_get_arguments_no_arguments_key) {
    /* No "arguments" key → returns "{}" */
    char *args = cbm_mcp_get_arguments("{\"name\":\"tool\"}");
    ASSERT_NOT_NULL(args);
    ASSERT_STR_EQ(args, "{}");
    free(args);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  SERVER HANDLE — EDGE CASES
 * ══════════════════════════════════════════════════════════════════ */

TEST(server_handle_invalid_json) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    char *resp = cbm_mcp_server_handle(srv, "this is not json at all");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"error\""));
    ASSERT_NOT_NULL(strstr(resp, "-32700")); /* Parse error */
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(server_handle_empty_object) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    /* Valid JSON but no method field → parse error */
    char *resp = cbm_mcp_server_handle(srv, "{}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"error\""));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(server_handle_tools_call_missing_name) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);

    /* tools/call with no tool name in params */
    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":50,\"method\":\"tools/call\","
                                   "\"params\":{\"arguments\":{}}}");
    ASSERT_NOT_NULL(resp);
    /* Should return error about unknown/missing tool */
    ASSERT_NOT_NULL(strstr(resp, "\"id\":50"));
    ASSERT_TRUE(strstr(resp, "error") || strstr(resp, "isError") || strstr(resp, "unknown"));
    free(resp);

    cbm_mcp_server_free(srv);
    PASS();
}

/* Run the server loop over `input` and return everything it wrote. */
static char *mcp_run_on(const char *input, int *status) {
    char *dir = th_mktempdir("cbm_mcp_loop");
    char in_path[512];
    char out_path[512];
    snprintf(in_path, sizeof(in_path), "%s/in", dir);
    snprintf(out_path, sizeof(out_path), "%s/out", dir);
    (void)th_write_file(in_path, input);
    FILE *in = cbm_fopen(in_path, "rb");
    FILE *out = cbm_fopen(out_path, "wb");
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    *status = in && out && srv ? cbm_mcp_server_run(srv, in, out) : -1;
    cbm_mcp_server_free(srv);
    fclose(in);
    fclose(out);
    long size = 0;
    char *text = (char *)mcp_read_file_bytes(out_path, &size);
    char *result = calloc((size_t)size + 1U, 1U);
    memcpy(result, text ? text : "", (size_t)size);
    free(text);
    th_rmtree(dir);
    return result;
}

/* Many messages in one write: each request is answered in turn, a notification
 * is not, and the end of the input ends the loop. */
TEST(mcp_server_run_rapid_messages) {
    int status = -1;
    char *output = mcp_run_on("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
                              "\"params\":{\"protocolVersion\":\"2025-11-25\"}}\n"
                              "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\r\n"
                              "\n"
                              "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"ping\"}\n"
                              "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/list\"}",
                              &status);
    ASSERT_EQ(status, 0);
    const char *line = output;
    for (int id = 1; id <= 3; id++) {
        char expected[32];
        snprintf(expected, sizeof(expected), "\"id\":%d", id);
        const char *end = strchr(line, '\n');
        const char *hit = strstr(line, expected);
        ASSERT_NOT_NULL(end);
        ASSERT_NOT_NULL(hit);
        ASSERT_TRUE(hit < end); /* one answer per line, in order */
        line = end + 1;
    }
    ASSERT_STR_EQ(line, "");
    free(output);
    PASS();
}

/* Content-Length framing: extra headers are allowed, the body may contain
 * newlines and its length counts bytes, and the answer is framed the same way. */
TEST(mcp_server_run_content_length_framing) {
    static const char body[] = "{\"jsonrpc\":\"2.0\",\n\"id\":\"\xd0\xb6\",\"method\":\"ping\"}";
    char input[512];
    snprintf(input, sizeof(input),
             "Content-Length: %zu\r\nContent-Type: application/json\r\n\r\n%s"
             "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"ping\"}\n",
             strlen(body), body);
    int status = -1;
    char *output = mcp_run_on(input, &status);
    ASSERT_EQ(status, 0);
    static const char header[] = "Content-Length: ";
    ASSERT_EQ(strncmp(output, header, sizeof(header) - 1U), 0);
    size_t length = (size_t)atoi(output + sizeof(header) - 1U);
    const char *framed = strstr(output, "\r\n\r\n");
    ASSERT_NOT_NULL(framed);
    framed += 4;
    ASSERT_TRUE(strlen(framed) > length);
    ASSERT_EQ(framed[length - 1U], '}');
    ASSERT_NOT_NULL(strstr(framed, "\"id\":\"\xd0\xb6\""));
    ASSERT_NOT_NULL(strstr(framed + length, "\"id\":2")); /* unframed again */
    free(output);

    /* Broken framing ends the loop without an answer instead of being guessed. */
    static const char *const broken[] = {
        "Content-Length: x\r\n\r\n{}",
        "Content-Length: 0\r\n\r\n",
        "Content-Length: 99\r\n\r\n{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}",
        "Content-Length: 4\r\nno end of the headers",
    };
    for (size_t i = 0; i < sizeof(broken) / sizeof(broken[0]); i++) {
        output = mcp_run_on(broken[i], &status);
        ASSERT_STR_EQ(output, "");
        free(output);
    }
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  POLL/GETLINE FILE* BUFFERING FIX
 * ══════════════════════════════════════════════════════════════════ */

/* Issue #235: passing an unrecognised project name to a tool crashed the
 * binary with a buffer overflow while building the "available_projects"
 * error list — collect_db_project_names overflowed projects[CBM_SZ_4K] via
 * an unsigned underflow on (out_sz - offset) once the listed names exceeded
 * the buffer. Fill a temp cache dir with enough long-named .db files to
 * exceed 4 KB, then hit the bad-project path. Under ASan a regression aborts
 * here; the fixed bounds-check keeps it clean and returns a normal error. */
#define ISSUE235_DBNAME(buf, dir, i)                                                         \
    snprintf((buf), sizeof(buf),                                                             \
             "%s/proj_%02d_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa" \
             "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.db",                      \
             (dir), (i))
TEST(tool_bad_project_name_no_overflow_issue235) {
    char cache[256];
    snprintf(cache, sizeof(cache), "/tmp/cbm-badproj-XXXXXX");
    if (!cbm_mkdtemp(cache)) {
        FAIL("fixture setup failed");
    }

    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);

    /* 40 * ~120-char names overflows the 4 KB available-projects buffer.
     * collect_db_project_names advertises each db's INTERNAL project name
     * (#704), so the fixture must hold valid dbs with long internal names —
     * not stub files — for the bounds-check path to actually be exercised. */
    enum { ISSUE235_N = 40 };
    for (int i = 0; i < ISSUE235_N; i++) {
        char name[512];
        ISSUE235_DBNAME(name, cache, i);
        char iname[256];
        snprintf(iname, sizeof(iname),
                 "proj_%02d_bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
                 "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
                 i);
        cbm_store_t *st = cbm_store_open_path(name);
        if (st) {
            cbm_store_upsert_project(st, iname, cache);
            cbm_store_close(st);
        }
    }

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{\"name\":"
             "\"search_graph\",\"arguments\":{\"label\":\"Function\","
             "\"project\":\"definitely-not-a-real-project-xyz\"}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "not found"));
    free(resp);
    cbm_mcp_server_free(srv);

    if (saved_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_copy, 1);
        free(saved_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    for (int i = 0; i < ISSUE235_N; i++) {
        char name[512];
        ISSUE235_DBNAME(name, cache, i);
        cbm_unlink(name);
        char side[540];
        snprintf(side, sizeof(side), "%s-wal", name);
        cbm_unlink(side);
        snprintf(side, sizeof(side), "%s-shm", name);
        cbm_unlink(side);
    }
    cbm_rmdir(cache);
    PASS();
}
#undef ISSUE235_DBNAME

/* Issue #235 (follow-up): with many long-named projects indexed,
 * collect_db_project_names overflowed projects[CBM_SZ_4K] and truncated the
 * LAST name MID-TOKEN, then clamped offset to out_sz-1 — emitting malformed,
 * unterminated JSON like
 *   ...,"available_projects":["a",...,"vjson_49_bbb],"count":50}
 * (unclosed string + unclosed array). build_project_list_error wrapped that
 * invalid body into the tool error, so a "project not found" reply was NOT
 * valid JSON once enough projects were indexed.
 *
 * Reproduce-first: fill an isolated cache dir with enough long INTERNAL-named
 * dbs to overflow the 4 KB buffer, hit the bad-project path, then assert the
 * ERROR BODY (the inner MCP text content) parses as valid JSON and that
 * available_projects is a JSON array whose length == count. RED on the
 * truncating code (yyjson_read returns NULL on the mid-token cut); GREEN after
 * the element-boundary fix, which only ever writes whole "name" tokens. */
#define BADPROJ_JSON_DBNAME(buf, dir, i)                                                      \
    snprintf((buf), sizeof(buf),                                                              \
             "%s/vjson_%02d_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa" \
             "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.db",                       \
             (dir), (i))
TEST(tool_bad_project_error_valid_json_issue235) {
    char cache[256];
    snprintf(cache, sizeof(cache), "/tmp/cbm-badproj-vjson-XXXXXX");
    if (!cbm_mkdtemp(cache)) {
        FAIL("fixture setup failed");
    }

    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);

    /* 50 * ~120-char INTERNAL names >> 4 KB → the available_projects buffer
     * overflows and the last name is cut mid-token on the unfixed code. */
    enum { BADPROJ_N = 50 };
    for (int i = 0; i < BADPROJ_N; i++) {
        char name[512];
        BADPROJ_JSON_DBNAME(name, cache, i);
        char iname[256];
        snprintf(iname, sizeof(iname),
                 "vjson_%02d_bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
                 "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
                 i);
        cbm_store_t *st = cbm_store_open_path(name);
        if (st) {
            cbm_store_upsert_project(st, iname, cache);
            cbm_store_close(st);
        }
    }

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    char *resp = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{\"name\":"
             "\"search_graph\",\"arguments\":{\"label\":\"Function\","
             "\"project\":\"definitely-not-a-real-project-xyz\"}}}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "not found"));

    /* The inner MCP text content is the error body built by
     * build_project_list_error. Capture its validity BEFORE cleanup so a RED
     * failure still restores the environment. */
    char *body = extract_text_content(resp);
    bool body_valid = false;
    bool aps_ok = false; /* available_projects is an array whose len == count */
    if (body) {
        yyjson_doc *bdoc = yyjson_read(body, strlen(body), 0);
        if (bdoc) {
            body_valid = true;
            yyjson_val *broot = yyjson_doc_get_root(bdoc);
            yyjson_val *aps = yyjson_obj_get(broot, "available_projects");
            yyjson_val *cnt = yyjson_obj_get(broot, "count");
            if (aps && yyjson_is_arr(aps) && cnt && yyjson_is_int(cnt)) {
                aps_ok = (yyjson_arr_size(aps) == (size_t)yyjson_get_int(cnt));
            }
            yyjson_doc_free(bdoc);
        }
    }
    free(body);
    free(resp);
    cbm_mcp_server_free(srv);

    if (saved_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_copy, 1);
        free(saved_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    for (int i = 0; i < BADPROJ_N; i++) {
        char name[512];
        BADPROJ_JSON_DBNAME(name, cache, i);
        cbm_unlink(name);
        char side[540];
        snprintf(side, sizeof(side), "%s-wal", name);
        cbm_unlink(side);
        snprintf(side, sizeof(side), "%s-shm", name);
        cbm_unlink(side);
    }
    cbm_rmdir(cache);

    /* RED on the unfixed code: mid-token truncation → invalid JSON body. */
    ASSERT_TRUE(body_valid);
    ASSERT_TRUE(aps_ok);
    PASS();
}
#undef BADPROJ_JSON_DBNAME

/* ── #704: project resolution must key on the db's INTERNAL project name ──
 *
 * Issue #704: project resolution is registry-less and filename-addressed.
 * resolve_store() opens <cache>/<passed>.db and then requires the internal
 * `projects.name` row to equal the passed name; list_projects /
 * collect_db_project_names derive the advertised name from the .db FILENAME.
 * When a db's filename != its internal name (a legacy '.'-vs-'-' username
 * twin, or a copied/renamed file) it shows up in list_projects under the
 * filename, but every query returns "project not found" — node rows are
 * tagged with the INTERNAL name, so neither the filename nor the resolve
 * path lines up. The fix makes list + resolve both key on the INTERNAL name.
 *
 * Reproduce-first fixture in an isolated CBM_CACHE_DIR:
 *   - alpha704.db  : filename == internal name "alpha704"   (control / fast path)
 *   - gamma704.db  : internal name "beta704"                (DRIFT: built as
 *                    beta704.db then renamed → filename != internal name)
 *   - ghost704.db  : 0-byte file                            (ghost / unresolvable)
 *
 * RED on buggy code / GREEN on the fix:
 *   A. list_projects advertises "beta704" (internal), NOT "gamma704" (filename),
 *      and NOT "ghost704" (0-byte filtered).
 *   B. search_graph(project="beta704") resolves via the cache-dir scan and
 *      returns the node — not the "project not found" error.
 *   C. control project "alpha704" still resolves on the fast path.
 *   D. the 0-byte ghost is not resolvable.
 *   E. addressing the drifted db by its FILENAME ("gamma704") stays not-found
 *      (we key on the internal name, never the file on disk).
 */

/* Create a file-backed project db at <dir>/<filename> whose INTERNAL project
 * name is `internal` (which may differ from the filename), holding one
 * Function node named `fn`. Returns true on success. */
static bool issue704_make_db(const char *dir, const char *filename, const char *internal,
                             const char *fn) {
    char path[700];
    snprintf(path, sizeof(path), "%s/%s", dir, filename);
    cbm_store_t *st = cbm_store_open_path(path);
    if (!st) {
        return false;
    }
    bool ok = (cbm_store_upsert_project(st, internal, dir) == CBM_STORE_OK);
    if (ok) {
        char qn[256];
        snprintf(qn, sizeof(qn), "%s.%s", internal, fn);
        cbm_node_t n = {0};
        n.project = internal;
        n.label = "Function";
        n.name = fn;
        n.qualified_name = qn;
        n.file_path = "main.cpp";
        n.start_line = 1;
        n.end_line = 2;
        ok = (cbm_store_upsert_node(st, &n) > 0);
    }
    cbm_store_close(st);
    return ok;
}

/* Cache entry classification must use exact internal names. CI workspace
 * paths can produce real project names beginning with one or more underscores. */
TEST(tool_underscore_projects_visible_in_cache_scans) {
    char cache[CBM_SZ_512];
    int path_len = snprintf(cache, sizeof(cache), "%s/cbm-uscore-cache-XXXXXX", cbm_tmpdir());
    ASSERT_TRUE(path_len > 0 && (size_t)path_len < sizeof(cache));
    ASSERT_NOT_NULL(cbm_mkdtemp(cache));
    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? cbm_strdup(saved) : NULL;
    bool setup = (!saved || saved_copy) && cbm_setenv("CBM_CACHE_DIR", cache, 1) == 0;
    bool seeded = setup &&
                  issue704_make_db(cache, "__w-org-uscorerepo.db", "__w-org-uscorerepo",
                                   "uscore_target_fn") &&
                  issue704_make_db(cache, "_renamed.db", "uscore-drift", "uscore_drift_fn") &&
                  issue704_make_db(cache, "_config-extra.db", "_config-extra", "uscore_extra_fn") &&
                  issue704_make_db(cache, CBM_CONFIG_DB_FILENAME, "hidden-config", "hidden_fn");
    cbm_mcp_server_t *srv = seeded ? cbm_mcp_server_new(NULL) : NULL;
    bool server_created = srv != NULL;
    bool listed = false;
    bool queried[3] = {false};
    bool hinted = false;
    bool hidden = false;
    if (srv) {
        char *response = cbm_mcp_handle_tool(srv, "list_projects", "{\"format\":\"json\"}");
        char *inner = response ? extract_text_content(response) : NULL;
        yyjson_doc *doc = inner ? yyjson_read(inner, strlen(inner), 0) : NULL;
        if (doc) {
            yyjson_val *root = yyjson_doc_get_root(doc);
            yyjson_val *projects = yyjson_obj_get(root, "projects");
            bool found[3] = {false};
            const char *expected[] = {"__w-org-uscorerepo", "uscore-drift", "_config-extra"};
            for (size_t i = 0; i < yyjson_arr_size(projects); i++) {
                const char *name =
                    yyjson_get_str(yyjson_obj_get(yyjson_arr_get(projects, i), "name"));
                for (size_t j = 0; j < 3; j++) {
                    found[j] = found[j] || (name && strcmp(name, expected[j]) == 0);
                }
            }
            listed = yyjson_arr_size(projects) == 3 &&
                     yyjson_get_int(yyjson_obj_get(root, "total")) == 3 && found[0] && found[1] &&
                     found[2];
            yyjson_doc_free(doc);
        }
        free(inner);
        free(response);
        const char *args[] = {
            "{\"project\":\"__w-org-uscorerepo\",\"name_pattern\":\"uscore_target_fn\"}",
            "{\"project\":\"uscorerepo\",\"name_pattern\":\"uscore_target_fn\"}",
            "{\"project\":\"uscore-drift\",\"name_pattern\":\"uscore_drift_fn\"}"};
        const char *targets[] = {"uscore_target_fn", "uscore_target_fn", "uscore_drift_fn"};
        for (size_t i = 0; i < 3; i++) {
            response = cbm_mcp_handle_tool(srv, "search_graph", args[i]);
            queried[i] = response && !strstr(response, "\"isError\":true") &&
                         !strstr(response, "project not found") && strstr(response, targets[i]);
            free(response);
        }
        response =
            cbm_mcp_handle_tool(srv, "search_graph",
                                "{\"project\":\"unknown-uscore-project\",\"name_pattern\":\".*\"}");
        hinted = response && strstr(response, "project not found") &&
                 strstr(response, "__w-org-uscorerepo") && strstr(response, "uscore-drift") &&
                 strstr(response, "_config-extra") && !strstr(response, "hidden-config");
        free(response);
        response = cbm_mcp_handle_tool(
            srv, "search_graph", "{\"project\":\"hidden-config\",\"name_pattern\":\"hidden_fn\"}");
        hidden = response && strstr(response, "project not found");
        free(response);
    }
    cbm_mcp_server_free(srv);
    bool restored = !setup || (saved_copy ? cbm_setenv("CBM_CACHE_DIR", saved_copy, 1)
                                          : cbm_unsetenv("CBM_CACHE_DIR")) == 0;
    free(saved_copy);
    bool removed = th_rmtree(cache) == 0;
    ASSERT_TRUE(setup && seeded && server_created);
    ASSERT_TRUE(restored && removed);
    ASSERT_TRUE(listed);
    ASSERT_TRUE(queried[0] && queried[1] && queried[2]);
    ASSERT_TRUE(hinted && hidden);
    PASS();
}

/* The fifth cache scan adopts an existing root owner before reindexing.
 * Ignoring its underscore name would create a second path-derived project. */
TEST(tool_reindex_reuses_underscore_root_owner) {
    char repo[CBM_SZ_4K];
    char cache[CBM_SZ_4K];
    int repo_len = snprintf(repo, sizeof(repo), "%s/cbm-uscore-repo-XXXXXX", cbm_tmpdir());
    int cache_len = snprintf(cache, sizeof(cache), "%s/cbm-uscore-root-cache-XXXXXX", cbm_tmpdir());
    ASSERT_TRUE(repo_len > 0 && (size_t)repo_len < sizeof(repo));
    ASSERT_TRUE(cache_len > 0 && (size_t)cache_len < sizeof(cache));
    bool repo_created = cbm_mkdtemp(repo) != NULL;
    bool cache_created = repo_created && cbm_mkdtemp(cache) != NULL;
    char canonical[CBM_SZ_4K];
    bool setup = cache_created && cbm_canonical_path(repo, canonical, sizeof(canonical));
    if (setup) {
        cbm_normalize_path_sep(canonical);
    }
    const char *keys[] = {"CBM_CACHE_DIR"};
    char *saved[1] = {NULL};
    bool present[1] = {false};
    for (size_t i = 0; i < 1; i++) {
        const char *value = getenv(keys[i]);
        present[i] = value != NULL;
        saved[i] = value ? cbm_strdup(value) : NULL;
        setup = setup && (!value || saved[i]);
    }
    bool env_changed = setup;
    if (setup) {
        setup = cbm_setenv(keys[0], cache, 1) == 0;
    }
    char path[CBM_SZ_4K];
    int length = setup ? snprintf(path, sizeof(path), "%s/mod.c", repo) : -1;
    FILE *source = length > 0 && (size_t)length < sizeof(path) ? cbm_fopen(path, "w") : NULL;
    bool written = source && fputs("int underscore_root_target(void) { return 1; }\n", source) >= 0;
    if (source) {
        written = fclose(source) == 0 && written;
    }
    length = setup ? snprintf(path, sizeof(path), "%s/_root-owner.db", cache) : -1;
    cbm_store_t *store =
        written && length > 0 && (size_t)length < sizeof(path) ? cbm_store_open_path(path) : NULL;
    bool seeded =
        store && cbm_store_upsert_project(store, "_root-owner", canonical) == CBM_STORE_OK;
    if (store) {
        cbm_store_close(store);
    }
    cbm_mcp_server_t *srv = seeded ? cbm_mcp_server_new(NULL) : NULL;
    bool server_created = srv != NULL;
    bool indexed = false;
    bool resolved = false;
    bool no_duplicate = false;
    if (server_created) {
        yyjson_mut_doc *args = yyjson_mut_doc_new(NULL);
        yyjson_mut_val *object = args ? yyjson_mut_obj(args) : NULL;
        char *serialized = NULL;
        if (object) {
            yyjson_mut_doc_set_root(args, object);
            if (yyjson_mut_obj_add_str(args, object, "repo_path", canonical)) {
                serialized = yyjson_mut_write(args, 0, NULL);
            }
        }
        char *response =
            serialized ? cbm_mcp_handle_tool(srv, "index_repository", serialized) : NULL;
        indexed =
            response && !strstr(response, "\"isError\":true") && strstr(response, "_root-owner");
        free(response);
        free(serialized);
        yyjson_mut_doc_free(args);
        response = cbm_mcp_handle_tool(
            srv, "search_graph",
            "{\"project\":\"_root-owner\",\"name_pattern\":\"underscore_root_target\"}");
        resolved = response && !strstr(response, "\"isError\":true") &&
                   strstr(response, "underscore_root_target") &&
                   !strstr(response, "project not found");
        free(response);
        char *derived = cbm_project_name_from_path(canonical);
        length = derived ? snprintf(path, sizeof(path), "%s/%s.db", cache, derived) : -1;
        no_duplicate = derived && strcmp(derived, "_root-owner") != 0 && length > 0 &&
                       (size_t)length < sizeof(path) && !cbm_file_exists(path);
        free(derived);
    }
    cbm_mcp_server_free(srv);
    bool restored = true;
    for (size_t i = 0; i < 1; i++) {
        if (env_changed) {
            int rc = present[i] ? cbm_setenv(keys[i], saved[i], 1) : cbm_unsetenv(keys[i]);
            restored = rc == 0 && restored;
        }
        free(saved[i]);
    }
    bool repo_removed = !repo_created || th_rmtree(repo) == 0;
    bool cache_removed = !cache_created || th_rmtree(cache) == 0;
    ASSERT_TRUE(setup && written && seeded && server_created);
    ASSERT_TRUE(restored && repo_removed && cache_removed);
    ASSERT_TRUE(indexed && resolved && no_duplicate);
    PASS();
}

TEST(tool_resolve_store_by_internal_name_issue704) {
    char cache[256];
    snprintf(cache, sizeof(cache), "/tmp/cbm-issue704-XXXXXX");
    if (!cbm_mkdtemp(cache)) {
        FAIL("fixture setup failed");
    }

    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);

    /* (1) control: filename == internal name */
    ASSERT_TRUE(issue704_make_db(cache, "alpha704.db", "alpha704", "alphaFunc704"));

    /* (2) DRIFT: build beta704.db (internal "beta704") then rename the file to
     *     gamma704.db, so filename "gamma704" != internal "beta704". */
    ASSERT_TRUE(issue704_make_db(cache, "beta704.db", "beta704", "betaFunc704"));
    char beta_path[700];
    char gamma_path[700];
    snprintf(beta_path, sizeof(beta_path), "%s/beta704.db", cache);
    snprintf(gamma_path, sizeof(gamma_path), "%s/gamma704.db", cache);
    ASSERT_EQ(rename(beta_path, gamma_path), 0);

    /* (3) ghost: 0-byte db file */
    char ghost_path[700];
    snprintf(ghost_path, sizeof(ghost_path), "%s/ghost704.db", cache);
    FILE *gp = fopen(ghost_path, "w");
    ASSERT_NOT_NULL(gp);
    fclose(gp);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);

    /* ── A: list_projects reports INTERNAL names; filters the ghost ── */
    char *list =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"list_projects\",\"arguments\":{}}}");
    ASSERT_NOT_NULL(list);
    ASSERT_NOT_NULL(strstr(list, "alpha704")); /* control */
    ASSERT_NOT_NULL(strstr(list, "beta704"));  /* internal name of drifted db (RED before) */
    ASSERT_NULL(strstr(list, "gamma704"));     /* filename must NOT be advertised (RED before) */
    ASSERT_NULL(strstr(list, "ghost704"));     /* 0-byte ghost filtered (RED before) */
    free(list);

    char *page =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"list_projects\","
                                   "\"arguments\":{\"offset\":0,\"limit\":1,"
                                   "\"format\":\"json\"}}}");
    ASSERT_NOT_NULL(page);
    /* total counts the projects the listing can actually return: alpha704 and
     * the drifted beta704. The 0-byte ghost is never a row, so it is not a
     * page either — a total that included it would leave has_more true on the
     * last page. */
    ASSERT_NOT_NULL(strstr(page, "\\\"total\\\":2"));
    ASSERT_NOT_NULL(strstr(page, "\\\"limit\\\":1"));
    ASSERT_NOT_NULL(strstr(page, "\\\"returned\\\":1"));
    ASSERT_NOT_NULL(strstr(page, "\\\"has_more\\\":true"));
    ASSERT_NOT_NULL(strstr(page, "alpha704"));
    ASSERT_NULL(strstr(page, "beta704"));
    ASSERT_NULL(strstr(page, "\\\"nodes\\\"")); /* details are opt-in */
    free(page);

    char *next_page = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":12,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"list_projects\","
             "\"arguments\":{\"offset\":1,\"limit\":1,\"metadata_only\":true}}}");
    ASSERT_NOT_NULL(next_page);
    ASSERT_NOT_NULL(strstr(next_page, "beta704"));
    ASSERT_NULL(strstr(next_page, "alpha704"));
    ASSERT_NULL(strstr(next_page, "\\\"nodes\\\"")); /* compatibility alias stays lean */
    free(next_page);

    char *details = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":13,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"list_projects\","
             "\"arguments\":{\"offset\":0,\"limit\":1,\"include_details\":true,"
             "\"format\":\"json\"}}}");
    ASSERT_NOT_NULL(details);
    ASSERT_NOT_NULL(strstr(details, "\\\"nodes\\\""));
    free(details);

    /* ── B: the drifted project resolves by its INTERNAL name ──────── */
    char *q_beta = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_graph\",\"arguments\":{"
             "\"project\":\"beta704\",\"name_pattern\":\"betaFunc704\",\"limit\":5}}}");
    ASSERT_NOT_NULL(q_beta);
    ASSERT_NOT_NULL(strstr(q_beta, "betaFunc704")); /* resolved + returned node (RED before) */
    ASSERT_NULL(strstr(q_beta, "not found"));       /* not the not-found error */
    free(q_beta);

    /* ── C: control project still resolves on the fast path ────────── */
    char *q_alpha = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_graph\",\"arguments\":{"
             "\"project\":\"alpha704\",\"name_pattern\":\"alphaFunc704\",\"limit\":5}}}");
    ASSERT_NOT_NULL(q_alpha);
    ASSERT_NOT_NULL(strstr(q_alpha, "alphaFunc704"));
    free(q_alpha);

    /* ── D: the 0-byte ghost is NOT resolvable ─────────────────────── */
    /* A query-only resolve reports the corrupt generation and leaves it in
     * place — the reply names the corruption instead of "not found". */
    char *q_ghost = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_graph\",\"arguments\":{"
             "\"project\":\"ghost704\",\"name_pattern\":\".*\",\"limit\":5}}}");
    ASSERT_NOT_NULL(q_ghost);
    ASSERT_NOT_NULL(strstr(q_ghost, "corrupt"));
    free(q_ghost);

    /* ── E: addressing the drifted db by its FILENAME stays not-found ── */
    char *q_gamma = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_graph\",\"arguments\":{"
             "\"project\":\"gamma704\",\"name_pattern\":\".*\",\"limit\":5}}}");
    ASSERT_NOT_NULL(q_gamma);
    ASSERT_NOT_NULL(strstr(q_gamma, "not found"));
    free(q_gamma);

    cbm_mcp_server_free(srv);

    /* ── cleanup ───────────────────────────────────────────────────── */
    if (saved_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_copy, 1);
        free(saved_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    char a_path[700];
    snprintf(a_path, sizeof(a_path), "%s/alpha704.db", cache);
    cbm_unlink(a_path);
    cbm_unlink(gamma_path);
    cbm_unlink(ghost_path);
    mcp_cleanup_corrupt_backups(cache, "ghost704");
    char side[740];
    snprintf(side, sizeof(side), "%s-wal", a_path);
    cbm_unlink(side);
    snprintf(side, sizeof(side), "%s-shm", a_path);
    cbm_unlink(side);
    snprintf(side, sizeof(side), "%s-wal", gamma_path);
    cbm_unlink(side);
    snprintf(side, sizeof(side), "%s-shm", gamma_path);
    cbm_unlink(side);
    cbm_rmdir(cache);
    PASS();
}

/* ── #1044: a "<name>::missed" shadow row must not hide the project ──
 *
 * The miss-graph pass inserts a second `projects` row ("<name>::missed") so
 * its nodes satisfy the FK on nodes.project. db_internal_project_name
 * required the projects table to hold EXACTLY ONE row, so any project with
 * a miss graph vanished from list_projects and the graph UI, and the
 * fallback-scan resolve path failed.
 *
 * RED on buggy code / GREEN on the fix:
 *   A. list_projects still advertises "delta1044" while the shadow row exists.
 *   B. the shadow name itself is never advertised.
 *   C. search_graph(project="delta1044") still resolves and returns the node.
 */
TEST(tool_list_projects_ignores_missed_shadow_issue1044) {
    char cache[256];
    snprintf(cache, sizeof(cache), "/tmp/cbm-issue1044-XXXXXX");
    if (!cbm_mkdtemp(cache)) {
        FAIL("fixture setup failed");
    }

    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);

    ASSERT_TRUE(issue704_make_db(cache, "delta1044.db", "delta1044", "deltaFunc1044"));

    /* Add the shadow row exactly the way the miss-graph pass does. */
    char db_path[700];
    snprintf(db_path, sizeof(db_path), "%s/delta1044.db", cache);
    cbm_store_t *st = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(st);
    ASSERT_EQ(cbm_store_upsert_project(st, "delta1044::missed", ""), CBM_STORE_OK);
    cbm_store_close(st);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);

    /* ── A + B: primary advertised, shadow hidden ─────────────────── */
    char *list =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
                                   "\"params\":{\"name\":\"list_projects\",\"arguments\":{}}}");
    ASSERT_NOT_NULL(list);
    ASSERT_NOT_NULL(strstr(list, "delta1044")); /* RED before: db skipped as ghost */
    ASSERT_NULL(strstr(list, "::missed"));      /* shadow never advertised */
    free(list);

    /* ── C: the project still resolves and returns its node ───────── */
    char *q = cbm_mcp_server_handle(
        srv, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_graph\",\"arguments\":{"
             "\"project\":\"delta1044\",\"name_pattern\":\"deltaFunc1044\",\"limit\":5}}}");
    ASSERT_NOT_NULL(q);
    ASSERT_NOT_NULL(strstr(q, "deltaFunc1044"));
    ASSERT_NULL(strstr(q, "not found"));
    free(q);

    cbm_mcp_server_free(srv);

    /* ── cleanup ───────────────────────────────────────────────────── */
    if (saved_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_copy, 1);
        free(saved_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    cbm_unlink(db_path);
    char side1044[740];
    snprintf(side1044, sizeof(side1044), "%s-wal", db_path);
    cbm_unlink(side1044);
    snprintf(side1044, sizeof(side1044), "%s-shm", db_path);
    cbm_unlink(side1044);
    cbm_rmdir(cache);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  QUERY STORE COHERENCE + READ-ONLY  (data-integrity reproductions)
 *
 *  Bug: query tools resolve the project store via resolve_store() ->
 *  cbm_store_open_path_query(), which opens the DB SQLITE_OPEN_READWRITE
 *  and runs configure_pragmas() with the WRITE pragmas
 *  (journal_mode=WAL + wal_checkpoint + synchronous). Two consequences:
 *    (a) read-only query tools MUTATE the on-disk DB (write pragmas), and
 *    (b) query tools FAIL outright on a read-only DB file / filesystem
 *        (the READWRITE open returns CANTOPEN -> resolve_store NULL ->
 *        "project not found").
 *  Both read-only tests below are written reproduce-first and are RED on the
 *  unfixed code, GREEN once query opens are READONLY with read-only
 *  pragmas.
 * ══════════════════════════════════════════════════════════════════ */

/* Reproduce-first: one MCP session caches a query connection to generation A,
 * then the fixture models an independent writer publishing generation B by
 * atomically replacing the project DB at the same cache path. Because
 * resolve_store() keys its cache only by project name, the next query can reuse
 * stale generation A. It must instead return generation B. */
TEST(query_store_reopens_after_database_replacement) {
    static const char project[] = "cbm-store-generation-refresh";
    static const char active_filename[] = "cbm-store-generation-refresh.db";
    static const char staged_filename[] = "cbm-store-generation-next.db";

    char cache[512];
    snprintf(cache, sizeof(cache), "%s/cbm-store-generation-XXXXXX", cbm_tmpdir());
    bool cache_ready = cbm_mkdtemp(cache) != NULL;
    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    if (cache_ready) {
        cbm_setenv("CBM_CACHE_DIR", cache, 1);
    }

    bool generation_a_ready =
        cache_ready && issue704_make_db(cache, active_filename, project, "GenerationA");
    cbm_mcp_server_t *srv = generation_a_ready ? cbm_mcp_server_new(NULL) : NULL;
    bool server_ready = srv != NULL;

    char args[512];
    snprintf(args, sizeof(args),
             "{\"project\":\"%s\",\"name_pattern\":\".*Generation.*\",\"limit\":10}", project);
    char *before = srv ? cbm_mcp_handle_tool(srv, "search_graph", args) : NULL;
    bool saw_generation_a = before && strstr(before, "GenerationA") != NULL;

    bool generation_b_ready =
        cache_ready && issue704_make_db(cache, staged_filename, project, "GenerationB");
    char active_path[700];
    char staged_path[700];
    snprintf(active_path, sizeof(active_path), "%s/%s", cache, active_filename);
    snprintf(staged_path, sizeof(staged_path), "%s/%s", cache, staged_filename);
    bool replaced = generation_b_ready && cbm_rename_replace(staged_path, active_path) == 0;

    char *after = (srv && replaced) ? cbm_mcp_handle_tool(srv, "search_graph", args) : NULL;
    bool saw_generation_b = after && strstr(after, "GenerationB") != NULL;
    bool retained_generation_a = after && strstr(after, "GenerationA") != NULL;

    free(before);
    free(after);
    if (srv) {
        cbm_mcp_server_free(srv);
    }
    if (cache_ready) {
        cleanup_project_db(cache, project);
        cleanup_project_db(cache, "cbm-store-generation-next");
        cbm_rmdir(cache);
    }
    restore_cache_dir(saved_copy);
    free(saved_copy);

    ASSERT_TRUE(cache_ready);
    ASSERT_TRUE(generation_a_ready);
    ASSERT_TRUE(server_ready);
    ASSERT_TRUE(saw_generation_a);
    ASSERT_TRUE(generation_b_ready);
    ASSERT_TRUE(replaced);
    ASSERT_TRUE(saw_generation_b);
    ASSERT_FALSE(retained_generation_a);
    PASS();
}

#define ROQ_PROJECT "cbm-roq-test"

/* Whole-file byte snapshot. Returns malloc'd buffer (caller frees) and
 * writes the length to *out_len. Returns NULL on failure. */
static unsigned char *roq_read_file_bytes(const char *path, long *out_len) {
    *out_len = 0;
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        return NULL;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return NULL;
    }
    long sz = ftell(fp);
    if (sz < 0) {
        fclose(fp);
        return NULL;
    }
    rewind(fp);
    unsigned char *buf = malloc((size_t)sz > 0 ? (size_t)sz : 1);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    size_t got = fread(buf, 1, (size_t)sz, fp);
    fclose(fp);
    if (got != (size_t)sz) {
        free(buf);
        return NULL;
    }
    *out_len = sz;
    return buf;
}

static int roq_file_exists(const char *path) {
    struct stat st;
    return (stat(path, &st) == 0) ? 1 : 0;
}

/* ── (a) NO-MUTATION ──────────────────────────────────────────────────
 *
 * readonly_query_does_not_mutate_db
 *
 * Create a real project DB, convert it to rollback (DELETE) journal mode
 * on disk, snapshot its exact bytes, run search_graph through the server,
 * then re-snapshot. The buggy query path runs `PRAGMA journal_mode=WAL`,
 * which rewrites the file header (1,1 -> 2,2) and spawns a -wal sidecar —
 * so the snapshots differ. The fixed READONLY path runs no write pragma,
 * so the file is byte-identical.
 *
 * The DELETE-mode fixture is what makes the mutation OBSERVABLE: on an
 * already-WAL file `journal_mode=WAL` is a silent no-op, so we deliberately
 * stage the DB in rollback mode (the same technique repro_issue557 uses to
 * plant a deterministic trigger).
 *
 * WHY RED on unfixed code:
 *   journal_mode=WAL rewrites the header -> memcmp(before, after) != 0 and
 *   a -wal file is created while the cached store is open. Both assertions
 *   that demand "unchanged" fire.
 * ─────────────────────────────────────────────────────────────────── */
TEST(readonly_query_does_not_mutate_db) {
    char tmp_cache[512];
    snprintf(tmp_cache, sizeof(tmp_cache), "%s/cbm_roq_a_XXXXXX", cbm_tmpdir());
    if (!cbm_mkdtemp(tmp_cache)) {
        ASSERT_NOT_NULL(NULL); /* setup failure */
    }
    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    cbm_setenv("CBM_CACHE_DIR", tmp_cache, 1);

    char db_path[700];
    snprintf(db_path, sizeof(db_path), "%s/%s.db", tmp_cache, ROQ_PROJECT);
    char wal_path[730];
    char shm_path[730];
    snprintf(wal_path, sizeof(wal_path), "%s-wal", db_path);
    snprintf(shm_path, sizeof(shm_path), "%s-shm", db_path);

    /* Build the DB and flip it to rollback journal mode on disk. */
    cbm_store_t *setup = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(setup);
    ASSERT_EQ(cbm_store_upsert_project(setup, ROQ_PROJECT, "/tmp/roq"), CBM_STORE_OK);
    cbm_node_t node = {.project = ROQ_PROJECT,
                       .label = "Function",
                       .name = "ReadOnlyProbe",
                       .qualified_name = "roq.mod.ReadOnlyProbe",
                       .file_path = "mod.c"};
    ASSERT_TRUE(cbm_store_upsert_node(setup, &node) > 0);
    ASSERT_EQ(cbm_store_exec(setup, "PRAGMA journal_mode=DELETE;"), 0);
    cbm_store_close(setup);

    /* Snapshot BEFORE any query. */
    long before_len = 0;
    unsigned char *before = roq_read_file_bytes(db_path, &before_len);
    ASSERT_NOT_NULL(before);

    /* Run a query tool through the server (the resolve_store path). */
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    char args[512];
    snprintf(args, sizeof(args), "{\"project\":\"%s\",\"name_pattern\":\".*ReadOnlyProbe.*\"}",
             ROQ_PROJECT);
    char *resp = cbm_mcp_handle_tool(srv, "search_graph", args);

    /* Capture sidecar state WHILE the cached store is still open (the buggy
     * RW+WAL open creates -wal here; on close it would be removed again). */
    int wal_while_open = roq_file_exists(wal_path);
    int query_ok = (resp && strstr(resp, "ReadOnlyProbe") != NULL);
    int query_failed = (resp && (strstr(resp, "not found") || strstr(resp, "not indexed")));

    cbm_mcp_server_free(srv); /* closes the store; header change is persisted */

    long after_len = 0;
    unsigned char *after = roq_read_file_bytes(db_path, &after_len);

    int identical = (before && after && before_len == after_len &&
                     memcmp(before, after, (size_t)before_len) == 0);

    if (resp) {
        free(resp);
    }
    free(before);
    free(after);
    cbm_unlink(db_path);
    cbm_unlink(wal_path);
    cbm_unlink(shm_path);
    cbm_rmdir(tmp_cache);
    if (saved_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_copy, 1);
        free(saved_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }

    ASSERT_TRUE(query_ok);        /* read path ran and returned the node */
    ASSERT_FALSE(query_failed);   /* not the "project not found" path */
    ASSERT_TRUE(identical);       /* RED on buggy code: WAL pragma rewrote header */
    ASSERT_FALSE(wal_while_open); /* RED on buggy code: RW+WAL open spawned -wal */
    PASS();
}

/* ── (b) READ-ONLY FOLDER ─────────────────────────────────────────
 *
 * The indexer leaves its database in WAL mode. Even a read-only SQLite
 * connection to such a file wants to create the -shm sidecar beside it, which a
 * read-only medium refuses; the query then has to come from the immutable-URI
 * fallback (file:..?immutable=1), not end in "project not found". An access
 * rule that denies creating files in the folder stands in for the medium. */
TEST(readonly_query_succeeds_in_readonly_folder) {
    char tmp_cache[512];
    snprintf(tmp_cache, sizeof(tmp_cache), "%s/cbm_roq_b_XXXXXX", cbm_tmpdir());
    if (!cbm_mkdtemp(tmp_cache)) {
        ASSERT_NOT_NULL(NULL); /* setup failure */
    }
    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    cbm_setenv("CBM_CACHE_DIR", tmp_cache, 1);

    char db_path[700];
    snprintf(db_path, sizeof(db_path), "%s/%s.db", tmp_cache, ROQ_PROJECT);

    /* Build the DB in its natural WAL journal mode and ensure it is cleanly
     * checkpointed (no -wal frames) so the immutable fallback can read all
     * data from the main file. */
    cbm_store_t *setup = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(setup);
    ASSERT_EQ(cbm_store_upsert_project(setup, ROQ_PROJECT, "/tmp/roq"), CBM_STORE_OK);
    cbm_node_t node = {.project = ROQ_PROJECT,
                       .label = "Function",
                       .name = "ReadOnlyProbe",
                       .qualified_name = "roq.mod.ReadOnlyProbe",
                       .file_path = "mod.c"};
    ASSERT_TRUE(cbm_store_upsert_node(setup, &node) > 0);
    (void)cbm_store_checkpoint(setup); /* fold WAL frames into the main file */
    cbm_store_close(setup);            /* clean close removes -wal/-shm */

    char rule[1100];
    snprintf(rule, sizeof(rule), "icacls \"%s\" /deny *S-1-1-0:(WD) >NUL", tmp_cache);
    ASSERT_EQ(system(rule), 0);
    char probe_path[700];
    snprintf(probe_path, sizeof(probe_path), "%s/probe", tmp_cache);
    bool folder_is_readonly = th_write_file(probe_path, "x") != 0;

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    char args[512];
    snprintf(args, sizeof(args), "{\"project\":\"%s\",\"name_pattern\":\".*ReadOnlyProbe.*\"}",
             ROQ_PROJECT);
    char *resp = cbm_mcp_handle_tool(srv, "search_graph", args);

    int query_ok = (resp && strstr(resp, "ReadOnlyProbe") != NULL);
    int query_failed = (resp && (strstr(resp, "not found") || strstr(resp, "not indexed")));

    if (resp) {
        free(resp);
    }
    cbm_mcp_server_free(srv);

    snprintf(rule, sizeof(rule), "icacls \"%s\" /remove:d *S-1-1-0 >NUL", tmp_cache);
    (void)system(rule);
    th_rmtree(tmp_cache);
    if (saved_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_copy, 1);
        free(saved_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }

    ASSERT_TRUE(folder_is_readonly);
    ASSERT_FALSE(query_failed);
    ASSERT_TRUE(query_ok);
    PASS();
}

#undef ROQ_PROJECT

/* Write the 64-file C fixture (above MIN_FILES_FOR_PARALLEL, so the gated
 * parallel extract path runs). generation 2 gives every file a second
 * definition so a re-run must re-extract all of them — an unchanged repo is an
 * incremental no-op and never reaches the memory gate. */
static bool budget_fixture_write(const char *repo, int generation) {
    for (int i = 0; i < 64; i++) {
        char path[CBM_SZ_1K];
        char body[CBM_SZ_256];
        snprintf(path, sizeof(path), "%s/f%02d.c", repo, i);
        if (generation == 1) {
            snprintf(body, sizeof(body), "int f%02d(void) { return %d; }\n", i, i);
        } else {
            snprintf(body, sizeof(body),
                     "int f%02d(void) { return %d; }\nint g%02d(void) { return f%02d() + 1; }\n", i,
                     i, i, i);
        }
        if (th_write_file(path, body) != 0) {
            return false;
        }
    }
    return true;
}

/* Parse the JSON object inside an MCP tool result. NULL when absent. */
static yyjson_doc *budget_result_doc(const char *result) {
    char *text = extract_text_content(result);
    yyjson_doc *doc = text ? yyjson_read(text, strlen(text), 0) : NULL;
    free(text);
    return doc;
}

static const char *budget_doc_str(yyjson_doc *doc, const char *key) {
    return doc ? yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(doc), key)) : NULL;
}

static int budget_doc_int(yyjson_doc *doc, const char *key, int missing) {
    yyjson_val *val = doc ? yyjson_obj_get(yyjson_doc_get_root(doc), key) : NULL;
    return val && yyjson_is_int(val) ? (int)yyjson_get_int(val) : missing;
}

/* Decision A (#1997 #832): an attempt that stays over the memory budget after
 * back-pressure fails WHOLE and the response says so — reason, numbers, hint,
 * and that the previous index still serves — instead of the generic "check
 * repo_path" error. In-process: the runner is never a marked supervisor host,
 * and the budget seam stands in for a 1 MiB machine. */
TEST(index_repository_over_budget_reports_named_reason) {
    char repo[CBM_SZ_1K];
    char cache[CBM_SZ_1K];
    snprintf(repo, sizeof(repo), "%s/cbm-mcp-budget-repo-XXXXXX", cbm_tmpdir());
    snprintf(cache, sizeof(cache), "%s/cbm-mcp-budget-cache-XXXXXX", cbm_tmpdir());
    if (!cbm_mkdtemp(repo)) {
        FAIL("cbm_mkdtemp repo failed");
    }
    if (!cbm_mkdtemp(cache)) {
        th_rmtree(repo);
        FAIL("cbm_mkdtemp cache failed");
    }
    const char *saved_cache = getenv("CBM_CACHE_DIR");
    char *saved_cache_copy = saved_cache ? strdup(saved_cache) : NULL;
    const char *saved_workers = getenv("CBM_WORKERS");
    char *saved_workers_copy = saved_workers ? strdup(saved_workers) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);
    cbm_setenv("CBM_WORKERS", "4", 1);

    bool files_ok = budget_fixture_write(repo, 1);
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    bool had_server = srv != NULL;
    char args[CBM_SZ_2K];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\"}", repo);

    /* Generation 1 at the process budget publishes. */
    char *first = srv && files_ok ? cbm_mcp_handle_tool(srv, "index_repository", args) : NULL;
    yyjson_doc *first_doc = budget_result_doc(first);
    const char *first_status = budget_doc_str(first_doc, "status");
    bool first_indexed = first_status && strcmp(first_status, "indexed") == 0;
    int nodes_first = budget_doc_int(first_doc, "nodes", -1);
    const char *first_project = budget_doc_str(first_doc, "project");
    char *project = first_project ? strdup(first_project) : NULL;
    yyjson_doc_free(first_doc);
    free(first);
    char db_path[CBM_SZ_2K];
    snprintf(db_path, sizeof(db_path), "%s/%s.db", cache, project ? project : "missing");
    long db_size_before = (long)cbm_file_size(db_path);

    /* Generation 2 at 1 MiB over a changed repo fails whole. */
    files_ok = files_ok && budget_fixture_write(repo, 2);
    size_t saved_budget = cbm_mem_budget();
    cbm_mem_set_budget_for_tests((size_t)1024 * 1024);
    char *second = srv && files_ok ? cbm_mcp_handle_tool(srv, "index_repository", args) : NULL;
    cbm_mem_set_budget_for_tests(saved_budget);
    bool second_is_error = second && strstr(second, "\"isError\":true") != NULL;
    yyjson_doc *second_doc = budget_result_doc(second);
    const char *second_status = budget_doc_str(second_doc, "status");
    const char *second_reason = budget_doc_str(second_doc, "reason");
    const char *second_previous = budget_doc_str(second_doc, "previous_index");
    const char *second_hint = budget_doc_str(second_doc, "hint");
    bool status_error = second_status && strcmp(second_status, "error") == 0;
    bool reason_named = second_reason && strcmp(second_reason, "over_memory_budget") == 0;
    bool previous_preserved = second_previous && strcmp(second_previous, "preserved") == 0;
    bool hint_names_knob = second_hint && strstr(second_hint, "CBM_MEM_BUDGET_MB") != NULL;
    /* The hint must also say that peak_rss_mb is NOT the requirement. The abort
     * fires when RSS crosses the budget, so the peak is pinned just above it by
     * construction; a caller who retries at peak+10% fails again. Measured on
     * the linux kernel 2026-09-13: aborted at 25622 MB against a 24576 MB
     * budget, but completing it took 31.75 GB. */
    bool hint_warns_peak_is_not_need = second_hint && strstr(second_hint, "STOPPED") != NULL;
    int budget_mb = budget_doc_int(second_doc, "budget_mb", -1);
    int peak_rss_mb = budget_doc_int(second_doc, "peak_rss_mb", -1);
    int suggested_mb = budget_doc_int(second_doc, "suggested_budget_mb", -1);
    yyjson_doc_free(second_doc);
    free(second);
    long db_size_after = (long)cbm_file_size(db_path);

    /* The previous generation still answers with its full graph. */
    char status_args[CBM_SZ_2K];
    snprintf(status_args, sizeof(status_args), "{\"project\":\"%s\"}", project ? project : "");
    char *status = srv && project ? cbm_mcp_handle_tool(srv, "index_status", status_args) : NULL;
    /* index_status answers in the tree format ("nodes: <n>" on its own line). */
    char *status_text = extract_text_content(status);
    const char *nodes_line = status_text ? strstr(status_text, "\nnodes: ") : NULL;
    int nodes_after = nodes_line ? (int)strtol(nodes_line + strlen("\nnodes: "), NULL, 10) : -1;
    if (nodes_after != nodes_first) {
        printf("    index_status after the failed attempt: %.400s\n",
               status_text ? status_text : "(null)");
    }
    free(status_text);
    free(status);

    cbm_mcp_server_free(srv);
    cleanup_project_db(cache, project);
    free(project);
    if (saved_workers_copy) {
        cbm_setenv("CBM_WORKERS", saved_workers_copy, 1);
    } else {
        cbm_unsetenv("CBM_WORKERS");
    }
    free(saved_workers_copy);
    restore_cache_dir(saved_cache_copy);
    free(saved_cache_copy);
    th_rmtree(cache);
    th_rmtree(repo);

    ASSERT_TRUE(files_ok);
    ASSERT_TRUE(had_server);
    ASSERT_TRUE(first_indexed);
    ASSERT_GT(nodes_first, 0);
    ASSERT_TRUE(second_is_error);
    ASSERT_TRUE(status_error);
    ASSERT_TRUE(reason_named);
    ASSERT_TRUE(previous_preserved);
    ASSERT_TRUE(hint_names_knob);
    ASSERT_TRUE(hint_warns_peak_is_not_need);
    ASSERT_EQ(budget_mb, 1);
    ASSERT_GT(peak_rss_mb, budget_mb);
    /* A CONCRETE retry value, not just the knob name: 1.5x the budget. */
    ASSERT_GT(suggested_mb, budget_mb);
    /* Preserved on disk and still served: same file size, same node count. */
    ASSERT_GT(db_size_before, 0L);
    ASSERT_EQ(db_size_after, db_size_before);
    ASSERT_EQ(nodes_after, nodes_first);
    PASS();
}

TEST(index_supervisor_gate_requires_marked_host_issue845) {
    /* #845: index_repository from an EMBEDDER of cbm_mcp_handle_tool (this test
     * binary) must index IN-PROCESS. Only a process that called
     * cbm_index_supervisor_mark_host(), the real binary's main(), may hand the
     * work to a child: a test binary started as `<self> cli --index-worker ...`
     * would run its suites again, in the child of a child of a child. */
    ASSERT_FALSE(cbm_index_supervisor_should_wrap());
    char repo[256];
    char cache[256];
    snprintf(repo, sizeof(repo), "/tmp/cbm-idx845-repo-XXXXXX");
    snprintf(cache, sizeof(cache), "/tmp/cbm-idx845-cache-XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(repo));
    ASSERT_NOT_NULL(cbm_mkdtemp(cache));
    char *saved_cache = mcp_test_env_swap("CBM_CACHE_DIR", cache);
    ASSERT_EQ(th_write_file(TH_PATH(repo, "main.c"), "int main(void) { return 0; }\n"), 0);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    char args[1024];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\",\"mode\":\"fast\"}", repo);
    char *resp = cbm_mcp_handle_tool(srv, "index_repository", args);
    ASSERT_NOT_NULL(resp);
    ASSERT_TRUE(response_contains_json_fragment(resp, "\"status\":\"indexed\""));
    free(resp);
    /* A worker leaves its log and response files under the cache; an in-process
     * run starts none. */
    ASSERT_FALSE(cbm_is_dir(TH_PATH(cache, "logs")));

    cbm_mcp_server_free(srv);
    mcp_test_env_restore("CBM_CACHE_DIR", saved_cache);
    th_rmtree(repo);
    th_rmtree(cache);
    PASS();
}

/* An embedder has no worker process to hand a background job to, so async is
 * refused instead of blocking, and status says that it knows no job. The
 * running job itself is covered through the exe in test_exe.c. */
TEST(index_repository_async_and_status_without_background_jobs_issue2144) {
    static const struct {
        const char *args;
        const char *want;
    } cases[] = {
        {"{\"repo_path\":\"Q:/nonexistent-2144\",\"async\":true}", "call without async"},
        {"{\"repo_path\":\"Q:/nonexistent-2144\",\"status\":true}",
         "no index job or index is known"},
        {"{\"repo_path\":\"Q:/nonexistent-2144\",\"async\":true,\"status\":true}", "exclusive"},
        {"{\"repo_path\":\"Q:/nonexistent-2144\",\"async\":\"true\"}", "must be booleans"},
        {"{\"repo_path\":\"Q:/nonexistent-2144\",\"status\":1}", "must be booleans"},
        {"{\"status\":true}", "status needs the repo_path"},
    };
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char *reply = cbm_mcp_handle_tool(srv, "index_repository", cases[i].args);
        ASSERT_NOT_NULL(reply);
        ASSERT_NOT_NULL(strstr(reply, "\"isError\":true"));
        ASSERT_NOT_NULL(strstr(reply, cases[i].want));
        free(reply);
    }
    cbm_mcp_server_free(srv);
    PASS();
}

/* Every properties blob the indexer writes is valid JSON (#898), whatever the
 * source puts into string arguments: quotes, backslashes, non-ASCII text, and
 * strings long enough to be cut. */
TEST(sequential_service_edge_props_are_valid_json_issue898) {
    char repo[CBM_SZ_256];
    char cache[CBM_SZ_256];
    snprintf(repo, sizeof(repo), "/tmp/cbm_seq898_XXXXXX");
    snprintf(cache, sizeof(cache), "/tmp/cbm_seq898_cache_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(repo));
    ASSERT_NOT_NULL(cbm_mkdtemp(cache));
    char *saved_cache = mcp_test_env_swap("CBM_CACHE_DIR", cache);

    char source[CBM_SZ_2K];
    char long_text[CBM_SZ_1K];
    size_t used = 0;
    while (used + 4 < 900) { /* a cut can fall into an escape or a character */
        memcpy(long_text + used, "\\\"\xd0\x96", 4);
        used += 4;
    }
    long_text[used] = '\0';
    snprintf(source, sizeof(source),
             "/** Says \"hi\" to C:\\\\temp \\ \xd0\x9f\xd1\x80\xd0\xb8 */\n"
             "void send_text(const char *queue, const char *text) {}\n"
             "void quoted() { send_text(\"a\\\"b\\\\c\\n\", \"\xd0\x9f\"); }\n"
             "void cut() { send_text(\"q\", \"%s\"); }\n",
             long_text);
    ASSERT_EQ(th_write_file(TH_PATH(repo, "queue.cpp"), source), 0);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    char args[CBM_SZ_512];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\",\"name\":\"props898\"}", repo);
    char *resp = cbm_mcp_handle_tool(srv, "index_repository", args);
    ASSERT_NOT_NULL(resp);
    ASSERT_TRUE(response_contains_json_fragment(resp, "\"status\":\"indexed\""));
    free(resp);

    cbm_store_t *store = cbm_store_open_path_query(TH_PATH(cache, "props898.db"));
    ASSERT_NOT_NULL(store);
    static const struct {
        const char *sql;
        int want; /* -1: at least one */
    } checks[] = {
        /* Not vacuous: the call edges carry the arguments. */
        {"SELECT count(*) FROM edges WHERE type='CALLS' AND properties LIKE '%args%'", -1},
        {"SELECT count(*) FROM edges WHERE properties != '' AND json_valid(properties)=0", 0},
        {"SELECT count(*) FROM nodes WHERE properties != '' AND json_valid(properties)=0", 0},
    };
    for (size_t i = 0; i < sizeof(checks) / sizeof(checks[0]); i++) {
        sqlite3_stmt *stmt = NULL;
        ASSERT_EQ(sqlite3_prepare_v2(cbm_store_get_db(store), checks[i].sql, -1, &stmt, NULL),
                  SQLITE_OK);
        ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
        int count = sqlite3_column_int(stmt, 0);
        sqlite3_finalize(stmt);
        if (checks[i].want < 0) {
            ASSERT_GT(count, 0);
        } else {
            ASSERT_EQ(count, checks[i].want);
        }
    }

    cbm_store_close(store);
    cbm_mcp_server_free(srv);
    mcp_test_env_restore("CBM_CACHE_DIR", saved_cache);
    th_rmtree(cache);
    th_rmtree(repo);
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 *  #1466 / #713 — the auto_index_limit guard
 *
 *  #1466: autoindex.skip must report the effective numeric limit.
 *  #713:  the guard must bound NON-git roots. The 0.8.x guard counted
 *         `git ls-files | wc -l`, which is 0 outside a checkout, so a plain
 *         directory of 60k files was walked in full (tens of GB RSS). The
 *         bounded discovery count applies to every root, and the skip line
 *         names the limit AND the root so the reporter can act on it.
 * ══════════════════════════════════════════════════════════════════ */

static char autoindex_skip_log[1024];
static bool autoindex_saw_done;

/* Keeps only the too_many_files skip line, so later lines cannot displace it,
 * and records whether an admitted auto-index actually ran to completion. */
static void autoindex_limit_capture_log(const char *line) {
    if (!line) {
        return;
    }
    if (strstr(line, "msg=autoindex.skip") && strstr(line, "reason=too_many_files")) {
        snprintf(autoindex_skip_log, sizeof(autoindex_skip_log), "%s", line);
    }
    if (strstr(line, "msg=autoindex.done")) {
        autoindex_saw_done = true;
    }
}

typedef struct {
    int files;     /* indexable .c files written into the root */
    int limit;     /* auto_index_limit */
    bool git_root; /* emulate a checkout via <root>/.git/HEAD (no git binary) */
} autoindex_limit_probe_t;

static bool autoindex_limit_write_fixture(const char *repodir,
                                          const autoindex_limit_probe_t *probe) {
    if (th_mkdir_p(repodir) != 0) {
        return false;
    }
    for (int i = 0; i < probe->files; i++) {
        char path[640];
        char body[96];
        snprintf(path, sizeof(path), "%s/f%d.c", repodir, i);
        snprintf(body, sizeof(body), "int f%d(void) { return %d; }\n", i, i);
        if (th_write_file(path, body) != 0) {
            return false;
        }
    }
    if (probe->git_root) {
        char gitdir[640];
        char head[700];
        snprintf(gitdir, sizeof(gitdir), "%s/.git", repodir);
        snprintf(head, sizeof(head), "%s/HEAD", gitdir);
        if (th_mkdir_p(gitdir) != 0 || th_write_file(head, "ref: refs/heads/main\n") != 0) {
            return false;
        }
    }
    return true;
}

/* Drive initialize → maybe_auto_index over a fresh root holding probe->files
 * indexable files under auto_index_limit=probe->limit. skip_out receives the
 * too_many_files warning (empty when admitted); *done_out reports whether an
 * admitted auto-index ran to completion (the server free joins the thread).
 * Returns false on fixture setup failure. */
static bool autoindex_limit_probe(const autoindex_limit_probe_t *probe, char *skip_out,
                                  size_t skip_size, bool *done_out) {
    char cache[256];
    snprintf(cache, sizeof(cache), "%s/cbm-autoindex-limit-XXXXXX", cbm_tmpdir());
    if (!cbm_mkdtemp(cache)) {
        return false;
    }

    char repodir[512];
    snprintf(repodir, sizeof(repodir), "%s/repo", cache);
    if (!autoindex_limit_write_fixture(repodir, probe)) {
        th_rmtree(cache);
        return false;
    }

    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    cbm_setenv("CBM_CACHE_DIR", cache, 1);

    char old_cwd[1024];
    if (!cbm_getcwd(old_cwd, sizeof(old_cwd)) || cbm_chdir(repodir) != 0) {
        restore_cache_dir(saved_copy);
        free(saved_copy);
        th_rmtree(cache);
        return false;
    }

    bool ok = false;
    cbm_config_t *cfg = cbm_config_open(cache);
    if (cfg) {
        char limit[32];
        snprintf(limit, sizeof(limit), "%d", probe->limit);
        cbm_config_set(cfg, CBM_CONFIG_AUTO_INDEX, "true");
        cbm_config_set(cfg, CBM_CONFIG_AUTO_INDEX_LIMIT, limit);

        cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
        if (srv) {
            autoindex_skip_log[0] = '\0';
            autoindex_saw_done = false;
            CBMLogLevel prev_level = cbm_log_get_level();
            cbm_log_set_level(CBM_LOG_INFO);
            cbm_log_set_format(CBM_LOG_FORMAT_TEXT);
            cbm_log_set_sink_ex(autoindex_limit_capture_log, CBM_LOG_SINK_REPLACE);

            cbm_mcp_server_set_config(srv, cfg);
            char *resp = cbm_mcp_server_handle(
                srv, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}");
            free(resp);
            cbm_mcp_server_free(srv); /* joins an admitted autoindex thread */

            cbm_log_set_sink(NULL);
            cbm_log_set_level(prev_level);

            snprintf(skip_out, skip_size, "%s", autoindex_skip_log);
            *done_out = autoindex_saw_done;
            ok = true;
        }
        cbm_config_close(cfg);
    }

    (void)cbm_chdir(old_cwd);
    restore_cache_dir(saved_copy);
    free(saved_copy);
    th_rmtree(cache);
    return ok;
}

/* RED before the fix: the warning carries `limit=auto_index_limit`, the config
 * key constant, instead of the configured value. */
TEST(autoindex_skip_reports_numeric_limit_issue1466) {
    autoindex_limit_probe_t probe = {.files = 2, .limit = 1, .git_root = false};
    char warning[1024];
    bool done = false;
    if (!autoindex_limit_probe(&probe, warning, sizeof(warning), &done)) {
        FAIL("fixture setup failed");
    }
    /* Not vacuous: the skip path must actually have been taken. */
    ASSERT_NOT_NULL(strstr(warning, "msg=autoindex.skip"));
    ASSERT_NOT_NULL(strstr(warning, "reason=too_many_files"));
    ASSERT_NOT_NULL(strstr(warning, "files=2"));
    ASSERT_NOT_NULL(strstr(warning, "limit=1"));
    ASSERT_NULL(strstr(warning, "limit=auto_index_limit"));
    ASSERT_FALSE(done);
    PASS();
}

/* #713 at the reporter's shape scaled down (60 files vs limit 50, from
 * 60k vs 50k): a PLAIN directory over the limit is refused, and the line
 * names the limit and the root. RED on the `git ls-files` guard (count 0 →
 * admitted → indexed) and RED while the line does not name the root. */
TEST(autoindex_limit_guards_non_git_root_issue713) {
    autoindex_limit_probe_t probe = {.files = 60, .limit = 50, .git_root = false};
    char warning[1024];
    bool done = false;
    if (!autoindex_limit_probe(&probe, warning, sizeof(warning), &done)) {
        FAIL("fixture setup failed");
    }
    ASSERT_NOT_NULL(strstr(warning, "msg=autoindex.skip"));
    ASSERT_NOT_NULL(strstr(warning, "reason=too_many_files"));
    ASSERT_NOT_NULL(strstr(warning, "limit=50"));
    const char *root = strstr(warning, "root=");
    ASSERT_NOT_NULL(root);
    ASSERT_NOT_NULL(strstr(root, "/repo"));
    ASSERT_FALSE(done);
    PASS();
}

/* The same plain directory one file UNDER the limit is admitted and indexed:
 * the guard bounds, it does not fail closed on every non-git root. */
TEST(autoindex_limit_admits_non_git_root_under_limit_issue713) {
    autoindex_limit_probe_t probe = {.files = 49, .limit = 50, .git_root = false};
    char warning[1024];
    bool done = false;
    if (!autoindex_limit_probe(&probe, warning, sizeof(warning), &done)) {
        FAIL("fixture setup failed");
    }
    ASSERT(warning[0] == '\0');
    ASSERT_TRUE(done);
    PASS();
}

/* A checkout keeps its behaviour: one bounded count for both root kinds. */
TEST(autoindex_limit_guards_git_root_issue713) {
    autoindex_limit_probe_t probe = {.files = 60, .limit = 50, .git_root = true};
    char warning[1024];
    bool done = false;
    if (!autoindex_limit_probe(&probe, warning, sizeof(warning), &done)) {
        FAIL("fixture setup failed");
    }
    ASSERT_NOT_NULL(strstr(warning, "msg=autoindex.skip"));
    ASSERT_NOT_NULL(strstr(warning, "reason=too_many_files"));
    ASSERT_NOT_NULL(strstr(warning, "limit=50"));
    ASSERT_NOT_NULL(strstr(warning, "root="));
    ASSERT_FALSE(done);
    PASS();
}

/* ── What a new session does with its root ────────────────────────
 *
 * initialize takes the working directory as the session root and either indexes
 * it (auto_index), registers it with the watcher, or says in the log why not. */
typedef struct {
    const char *session_root;
    const char *config_key; /* one extra setting, or NULL */
    const char *config_value;
    cbm_watcher_t *watcher; /* or NULL */
} session_connect_t;

static char session_connect_log[CBM_SZ_2K];

static void session_connect_capture(const char *line) {
    if (line && strstr(line, "msg=autoindex.")) {
        size_t used = strlen(session_connect_log);
        snprintf(session_connect_log + used, sizeof(session_connect_log) - used, "%s\n", line);
    }
}

/* Connect with auto_index on and a file limit no root passes: the log ends with
 * unsafe_or_unavailable_path exactly when the root got as far as the file count.
 * CBM_CACHE_DIR must already name a private folder. */
static bool session_connect(const session_connect_t *options) {
    char old_cwd[CBM_SZ_4K];
    session_connect_log[0] = '\0';
    if (!cbm_getcwd(old_cwd, sizeof(old_cwd)) || cbm_chdir(options->session_root) != 0) {
        return false;
    }
    cbm_config_t *config = cbm_config_open(cbm_resolve_cache_dir());
    cbm_mcp_server_t *srv = config ? cbm_mcp_server_new(NULL) : NULL;
    if (srv) {
        cbm_config_set(config, CBM_CONFIG_AUTO_INDEX, "true");
        cbm_config_set(config, CBM_CONFIG_AUTO_INDEX_LIMIT, "-1");
        if (options->config_key) {
            cbm_config_set(config, options->config_key, options->config_value);
        }
        cbm_mcp_server_set_config(srv, config);
        cbm_mcp_server_set_watcher(srv, options->watcher);
        CBMLogLevel level = cbm_log_get_level();
        cbm_log_set_level(CBM_LOG_INFO);
        cbm_log_set_format(CBM_LOG_FORMAT_TEXT);
        cbm_log_set_sink_ex(session_connect_capture, CBM_LOG_SINK_REPLACE);
        free(cbm_mcp_server_handle(
            srv, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}"));
        cbm_log_set_sink(NULL);
        cbm_log_set_level(level);
        cbm_mcp_server_free(srv);
    }
    cbm_config_close(config);
    (void)cbm_chdir(old_cwd);
    return srv != NULL;
}

#define SESSION_ROOT_COUNTED "reason=unsafe_or_unavailable_path"

#define SESSION_ROOT_REFUSED "reason=workspace_boundary"

/* #403, #1165: automatic indexing honors the workspace boundary an explicit
 * index_repository has, before anything of the root is counted: a system folder
 * is refused, and so is a root outside CBM_ALLOWED_ROOT (non-ASCII here). */
TEST(mcp_auto_index_honors_workspace_boundary_issue403) {
    char cache[256];
    snprintf(cache, sizeof(cache), "%s/cbm-session-root-XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(cache));
    char *saved_cache = mcp_test_env_swap("CBM_CACHE_DIR", cache);
    char *saved_allowed = mcp_test_env_swap("CBM_ALLOWED_ROOT", NULL);
    char allowed[CBM_SZ_512];
    char inside[CBM_SZ_512];
    char outside[CBM_SZ_512];
    snprintf(allowed, sizeof(allowed), "%s/\xd0\xba\xd0\xbe\xd1\x80\xd0\xb5\xd0\xbd\xd1\x8c",
             cache);
    snprintf(inside, sizeof(inside), "%s/allowed", cache);
    snprintf(outside, sizeof(outside), "%s/outside", cache);
    ASSERT_EQ(th_mkdir_p(allowed), 0);
    ASSERT_EQ(th_mkdir_p(inside), 0);
    ASSERT_EQ(th_mkdir_p(outside), 0);
    const char *windows = getenv("SystemRoot");
    ASSERT_NOT_NULL(windows);

    bool ran = session_connect(&(session_connect_t){.session_root = outside});
    bool ordinary_counted = strstr(session_connect_log, SESSION_ROOT_COUNTED) != NULL;
    ran = session_connect(&(session_connect_t){.session_root = windows}) && ran;
    bool system_refused = strstr(session_connect_log, SESSION_ROOT_REFUSED) != NULL &&
                          !strstr(session_connect_log, SESSION_ROOT_COUNTED);

    (void)cbm_setenv("CBM_ALLOWED_ROOT", inside, 1);
    ran = session_connect(&(session_connect_t){.session_root = inside}) && ran;
    bool inside_counted = strstr(session_connect_log, SESSION_ROOT_COUNTED) != NULL;
    (void)cbm_setenv("CBM_ALLOWED_ROOT", allowed, 1);
    ran = session_connect(&(session_connect_t){.session_root = outside}) && ran;
    bool outside_refused = strstr(session_connect_log, SESSION_ROOT_REFUSED) != NULL;

    mcp_test_env_restore("CBM_ALLOWED_ROOT", saved_allowed);
    mcp_test_env_restore("CBM_CACHE_DIR", saved_cache);
    th_rmtree(cache);
    ASSERT_TRUE(ran);
    ASSERT_TRUE(ordinary_counted);
    ASSERT_TRUE(system_refused);
    ASSERT_TRUE(inside_counted);
    ASSERT_TRUE(outside_refused);
    PASS();
}

/* A servable project row is a committed index. */
static bool mcp_publish_committed_index(const char *root) {
    char *project = root ? cbm_project_name_from_path(root) : NULL;
    cbm_store_t *store = project ? cbm_store_open(project) : NULL;
    bool published = store && cbm_store_upsert_project(store, project, root) == CBM_STORE_OK;
    cbm_store_close(store);
    free(project);
    return published;
}

/* An indexed session root is registered with the watcher the host passes (the
 * exe passes one only when auto_watch is on); without one, connecting works the
 * same and nothing is watched. */
TEST(mcp_connect_registers_indexed_root_with_watcher) {
    char cache[256];
    snprintf(cache, sizeof(cache), "%s/cbm-session-watch-XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(cache));
    char *saved_cache = mcp_test_env_swap("CBM_CACHE_DIR", cache);
    char repo[512];
    snprintf(repo, sizeof(repo), "%s/repo", cache);
    ASSERT_EQ(th_mkdir_p(repo), 0);
    char canonical[CBM_SZ_4K];
    ASSERT_TRUE(cbm_canonical_path(repo, canonical, sizeof(canonical)));
    cbm_normalize_path_sep(canonical);
    cbm_store_t *store = cbm_store_open_memory();
    cbm_watcher_t *watcher = cbm_watcher_new(store, NULL, NULL);
    ASSERT_NOT_NULL(watcher);

    /* Not indexed yet, and not indexed automatically (limit): nothing to watch. */
    bool ran = session_connect(&(session_connect_t){.session_root = repo, .watcher = watcher});
    int unindexed = cbm_watcher_watch_count(watcher);
    bool published = mcp_publish_committed_index(canonical);
    ran = session_connect(&(session_connect_t){.session_root = repo}) && ran;
    bool skipped = strstr(session_connect_log, "reason=already_indexed") != NULL;
    int no_watcher = cbm_watcher_watch_count(watcher);
    ran = session_connect(&(session_connect_t){.session_root = repo, .watcher = watcher}) && ran;
    int watched = cbm_watcher_watch_count(watcher);

    cbm_watcher_free(watcher);
    cbm_store_close(store);
    mcp_test_env_restore("CBM_CACHE_DIR", saved_cache);
    th_rmtree(cache);
    ASSERT_TRUE(ran);
    ASSERT_TRUE(published);
    ASSERT_EQ(unindexed, 0);
    ASSERT_TRUE(skipped);
    ASSERT_EQ(no_watcher, 0);
    ASSERT_EQ(watched, 1);
    PASS();
}

/* ── ignore_worktrees ─────────────────────────────────────────────
 *
 * With the key on, a LINKED git worktree is neither indexed automatically nor
 * by a plain index_repository call; index_worktree:true and the main checkout
 * still work. With the key unset a worktree is a project like any other. */
static bool index_refused_as_worktree(cbm_mcp_server_t *srv, const char *repo, const char *extra) {
    char args[CBM_SZ_2K];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\"%s}", repo, extra);
    char *result = cbm_mcp_handle_tool(srv, "index_repository", args);
    bool refused = result && strstr(result, "ignore_worktrees is enabled") != NULL;
    free(result);
    return refused;
}

TEST(mcp_ignore_worktrees_gates_linked_worktrees_only) {
    char base[256];
    snprintf(base, sizeof(base), "%s/cbm-worktree-XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(base));
    cbm_normalize_path_sep(base);
    char *saved_cache = mcp_test_env_swap("CBM_CACHE_DIR", base);
    char main_repo[512];
    char worktree[512];
    snprintf(main_repo, sizeof(main_repo), "%s/main", base);
    snprintf(worktree, sizeof(worktree), "%s/linked", base);
    ASSERT_EQ(th_write_file(TH_PATH(main_repo, "a.c"), "int a(void) { return 1; }\n"), 0);
    static const char *const init[] = {"init", "-q", NULL};
    static const char *const add[] = {"add", "a.c", NULL};
    static const char *const commit[] = {
        "-c", "user.name=t", "-c", "user.email=t@example.com", "commit", "-q", "-m", "init", NULL};
    const char *const link[] = {"worktree", "add", "-q", worktree, "-b", "linked", NULL};
    ASSERT_EQ(mcp_test_git(main_repo, init), 0);
    ASSERT_EQ(mcp_test_git(main_repo, add), 0);
    ASSERT_EQ(mcp_test_git(main_repo, commit), 0);
    ASSERT_EQ(mcp_test_git(main_repo, link), 0);

    /* Key unset: automatic indexing reaches the file count. */
    ASSERT_TRUE(session_connect(&(session_connect_t){.session_root = worktree}));
    ASSERT_NOT_NULL(strstr(session_connect_log, SESSION_ROOT_COUNTED));

    /* Key on: automatic indexing skips the worktree, not the main checkout. */
    ASSERT_TRUE(session_connect(&(session_connect_t){.session_root = worktree,
                                                     .config_key = CBM_CONFIG_IGNORE_WORKTREES,
                                                     .config_value = "true"}));
    ASSERT_NOT_NULL(strstr(session_connect_log, "reason=linked_worktree"));
    ASSERT_NULL(strstr(session_connect_log, SESSION_ROOT_COUNTED));
    ASSERT_TRUE(session_connect(&(session_connect_t){.session_root = main_repo}));
    ASSERT_NOT_NULL(strstr(session_connect_log, SESSION_ROOT_COUNTED));

    /* The explicit call. */
    cbm_config_t *config = cbm_config_open(base);
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(config);
    ASSERT_NOT_NULL(srv);
    ASSERT_FALSE(cbm_mcp_ignore_worktrees_enabled(srv)); /* no config attached */
    cbm_mcp_server_set_config(srv, config);
    ASSERT_TRUE(cbm_mcp_ignore_worktrees_enabled(srv));
    ASSERT_TRUE(index_refused_as_worktree(srv, worktree, ""));
    ASSERT_FALSE(index_refused_as_worktree(srv, worktree, ",\"index_worktree\":true"));
    ASSERT_FALSE(index_refused_as_worktree(srv, main_repo, ""));
    ASSERT_EQ(cbm_config_delete(config, CBM_CONFIG_IGNORE_WORKTREES), 0);
    ASSERT_FALSE(cbm_mcp_ignore_worktrees_enabled(srv));
    ASSERT_FALSE(index_refused_as_worktree(srv, worktree, ""));
    cbm_mcp_server_free(srv);
    cbm_config_close(config);

    mcp_test_env_restore("CBM_CACHE_DIR", saved_cache);
    th_rmtree(base);
    PASS();
}

/* ── Worker width ─────────────────────────────────────────────────
 *
 * A first index uses every core even when nobody asked for it: there is no graph
 * yet. Only the background refresh of an index that already serves keeps
 * headroom. The width is read from the pipeline's own log record. */
static int worker_width_logged;

static void worker_width_capture(const char *line) {
    const char *workers =
        line && strstr(line, "msg=parallel.extract.start") ? strstr(line, "workers=") : NULL;
    if (workers) {
        worker_width_logged = atoi(workers + strlen("workers="));
    }
}

TEST(index_background_refresh_keeps_headroom_first_index_does_not) {
    enum { FILES = 60 }; /* more than the sequential route takes */
    char cache[256];
    snprintf(cache, sizeof(cache), "%s/cbm-worker-width-XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(cache));
    char *saved_cache = mcp_test_env_swap("CBM_CACHE_DIR", cache);
    char *saved_workers = mcp_test_env_swap("CBM_WORKERS", NULL);
    char repo[512];
    snprintf(repo, sizeof(repo), "%s/repo", cache);
    for (int i = 0; i < FILES; i++) {
        char name[32];
        char body[64];
        snprintf(name, sizeof(name), "f%d.c", i);
        snprintf(body, sizeof(body), "int f%d(void) { return %d; }\n", i, i);
        ASSERT_EQ(th_write_file(TH_PATH(repo, name), body), 0);
    }
    char canonical[CBM_SZ_4K];
    ASSERT_TRUE(cbm_canonical_path(repo, canonical, sizeof(canonical)));
    cbm_normalize_path_sep(canonical);

    int full = cbm_default_worker_count(true);
    int headroom = cbm_pipeline_background_worker_width(full, cbm_default_worker_count(false));
    ASSERT_LT(headroom, full); /* else the cases below cannot tell them apart */
    int width[3];
    bool published = true;
    for (int i = 0; i < 3; i++) { /* first in background; refresh in background; asked for */
        if (i > 0) {
            published = mcp_publish_committed_index(canonical) && published;
        }
        cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
        char args[CBM_SZ_1K];
        snprintf(args, sizeof(args), "{\"repo_path\":\"%s\",\"_cbm_background\":%s}", canonical,
                 i < 2 ? "true" : "false");
        worker_width_logged = -1;
        CBMLogLevel level = cbm_log_get_level();
        cbm_log_set_level(CBM_LOG_INFO);
        cbm_log_set_format(CBM_LOG_FORMAT_TEXT);
        cbm_log_set_sink_ex(worker_width_capture, CBM_LOG_SINK_REPLACE);
        free(cbm_mcp_handle_tool(srv, "index_repository", args));
        cbm_log_set_sink(NULL);
        cbm_log_set_level(level);
        width[i] = worker_width_logged;
        cbm_mcp_server_free(srv);
        char *project = cbm_project_name_from_path(canonical);
        cleanup_project_db(cache, project);
        free(project);
    }
    mcp_test_env_restore("CBM_WORKERS", saved_workers);
    mcp_test_env_restore("CBM_CACHE_DIR", saved_cache);
    th_rmtree(cache);
    ASSERT_TRUE(published);
    ASSERT_EQ(width[0], full);
    ASSERT_EQ(width[1], headroom);
    ASSERT_EQ(width[2], full);
    PASS();
}

TEST(mcp_path_within_root_rejects_escape) {
    char root[512];
    char outside[512];
    snprintf(root, sizeof(root), "%s/cbm_pwr_root_XXXXXX", cbm_tmpdir());
    snprintf(outside, sizeof(outside), "%s/cbm_pwr_outside_XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(root));
    ASSERT_NOT_NULL(cbm_mkdtemp(outside));

    char inside[700];
    char target[700];
    char junction[700];
    char linked_target[900];
    snprintf(inside, sizeof(inside), "%s/inside.c", root);
    snprintf(target, sizeof(target), "%s/outside.c", outside);
    snprintf(junction, sizeof(junction), "%s/escape", root);
    snprintf(linked_target, sizeof(linked_target), "%s/outside.c", junction);
    FILE *fp = cbm_fopen(inside, "w");
    ASSERT_NOT_NULL(fp);
    fputs("int inside;\n", fp);
    fclose(fp);
    fp = cbm_fopen(target, "w");
    ASSERT_NOT_NULL(fp);
    fputs("int outside;\n", fp);
    fclose(fp);

    /* cmd's mklink takes a forward slash for an option. */
    char junction_native[sizeof(junction)];
    char outside_native[sizeof(outside)];
    snprintf(junction_native, sizeof(junction_native), "%s", junction);
    snprintf(outside_native, sizeof(outside_native), "%s", outside);
    for (char *cursor = junction_native; *cursor; cursor++) {
        if (*cursor == '/') {
            *cursor = '\\';
        }
    }
    for (char *cursor = outside_native; *cursor; cursor++) {
        if (*cursor == '/') {
            *cursor = '\\';
        }
    }
    char mklink[CBM_SZ_2K];
    snprintf(mklink, sizeof(mklink), "mklink /J \"%s\" \"%s\" >NUL", junction_native,
             outside_native);
    bool linked = system(mklink) == 0;

    ASSERT_TRUE(linked);
    ASSERT_TRUE(cbm_path_within_root(root, inside));
    ASSERT_FALSE(cbm_path_within_root(root, target));
    ASSERT_FALSE(cbm_path_within_root(root, linked_target));

    char case_alias[sizeof(root)];
    snprintf(case_alias, sizeof(case_alias), "%s", root);
    char *leaf = strrchr(case_alias, '/');
    char *backslash_leaf = strrchr(case_alias, '\\');
    if (!leaf || (backslash_leaf && backslash_leaf > leaf)) {
        leaf = backslash_leaf;
    }
    leaf = leaf ? leaf + 1 : case_alias;
    if (*leaf >= 'a' && *leaf <= 'z') {
        *leaf = (char)(*leaf - 'a' + 'A');
    } else if (*leaf >= 'A' && *leaf <= 'Z') {
        *leaf = (char)(*leaf - 'A' + 'a');
    }
    ASSERT_TRUE(cbm_path_within_root(case_alias, inside));

    char drive_root[] = {root[0], ':', '\\', '\0'};
    ASSERT_TRUE(((root[0] >= 'A' && root[0] <= 'Z') || (root[0] >= 'a' && root[0] <= 'z')) &&
                root[1] == ':');
    ASSERT_TRUE(cbm_path_within_root(drive_root, inside));

    cbm_rmdir(junction);
    cbm_unlink(inside);
    cbm_unlink(target);
    cbm_rmdir(root);
    cbm_rmdir(outside);
    PASS();
}

/* With no boundary configured at all, index_repository must still refuse roots
 * that are too broad or too sensitive to index as a unit. This is the part that
 * holds out of the box: the paths the advisories actually demonstrate are refused
 * without anyone setting an environment variable first. */
TEST(index_repository_refuses_overbroad_roots_by_default) {
    const char *saved = getenv("CBM_ALLOWED_ROOT");
    char *saved_copy = saved ? strdup(saved) : NULL;
    cbm_unsetenv("CBM_ALLOWED_ROOT");

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);

    char *resp = cbm_mcp_handle_tool(srv, "index_repository", "{\"repo_path\":\"C:/Windows\"}");
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "system, or application-install directory"));
    free(resp);

    char profile[CBM_SZ_4K];
    ASSERT_NOT_NULL(cbm_safe_getenv("HOME", profile, sizeof(profile), NULL));
    cbm_normalize_path_sep(profile);
    char args[CBM_SZ_8K];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\"}", profile);
    resp = cbm_mcp_handle_tool(srv, "index_repository", args);
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "path is a home"));
    free(resp);

    /* A drive root, however it is spelled. */
    static const char *const volume_roots[] = {"C:/", "C:\\\\", "C:/Windows/.."};
    for (size_t i = 0; i < sizeof(volume_roots) / sizeof(volume_roots[0]); i++) {
        snprintf(args, sizeof(args), "{\"repo_path\":\"%s\"}", volume_roots[i]);
        resp = cbm_mcp_handle_tool(srv, "index_repository", args);
        ASSERT_NOT_NULL(resp);
        ASSERT_NOT_NULL(strstr(resp, "cannot be indexed"));
        free(resp);
    }

    cbm_mcp_server_free(srv);
    if (saved_copy) {
        cbm_setenv("CBM_ALLOWED_ROOT", saved_copy, 1);
        free(saved_copy);
    }
    PASS();
}

/* Opt-in workspace boundary: when CBM_ALLOWED_ROOT is set, index_repository
 * must refuse a repo_path that resolves outside it. Unset (the default) imposes
 * no restriction. */
TEST(index_repository_honors_allowed_root) {
    char allowed[512];
    snprintf(allowed, sizeof(allowed), "%s/cbm_allowed_XXXXXX", cbm_tmpdir());
    if (!cbm_mkdtemp(allowed)) {
        FAIL("cbm_mkdtemp failed");
    }
    cbm_setenv("CBM_ALLOWED_ROOT", allowed, 1);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    char args[1024];
    snprintf(args, sizeof(args),
             "{\"jsonrpc\":\"2.0\",\"id\":88,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"index_repository\","
             "\"arguments\":{\"repo_path\":\"%s/../..\"}}}",
             allowed); /* resolves to a parent, outside the allowed root */
    char *resp = cbm_mcp_server_handle(srv, args);
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "outside the allowed root"));
    free(resp);

    cbm_unsetenv("CBM_ALLOWED_ROOT");
    cbm_mcp_server_free(srv);
    cbm_rmdir(allowed);
    PASS();
}

/* #1165: CBM_ALLOWED_ROOT is read as Unicode, by index_repository and by its
 * status query alike: a non-ASCII root admits what is inside it, refuses the
 * rest, and an empty value sets no boundary. */
TEST(index_repository_allowed_root_may_be_non_ascii_issue1165) {
    char *tmp = th_mktempdir("cbm_mcp_allowed");
    ASSERT_NOT_NULL(tmp);
    char base[256];
    snprintf(base, sizeof(base), "%s", tmp);
    cbm_normalize_path_sep(base);
    char cache[512];
    char allowed[512];
    char inside[640];
    char outside[640];
    snprintf(cache, sizeof(cache), "%s/cache", base);
    snprintf(allowed, sizeof(allowed),
             "%s/root_\xd0\xba\xd0\xbe\xd1\x80\xd0\xb5\xd0\xbd\xd1\x8c_\xe6\x97\xa5", base);
    snprintf(inside, sizeof(inside), "%s/repo", allowed);
    snprintf(outside, sizeof(outside), "%s/other/repo", base);
    ASSERT_EQ(th_mkdir_p(cache), 0);
    ASSERT_EQ(th_write_file(TH_PATH(inside, "a.c"), "int in_fn(void) { return 1; }\n"), 0);
    ASSERT_EQ(th_write_file(TH_PATH(outside, "a.c"), "int out_fn(void) { return 1; }\n"), 0);
    char *saved_cache = mcp_test_env_swap("CBM_CACHE_DIR", cache);
    char *saved_allowed = mcp_test_env_swap("CBM_ALLOWED_ROOT", allowed);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    static const char refusal[] = "outside the allowed root";
    const char *const repos[] = {inside, outside};
    char args[CBM_SZ_1K];
    for (int i = 0; i < 2; i++) {
        snprintf(args, sizeof(args), "{\"repo_path\":\"%s\",\"mode\":\"fast\"}", repos[i]);
        char *indexed = cbm_mcp_handle_tool(srv, "index_repository", args);
        ASSERT_NOT_NULL(indexed);
        snprintf(args, sizeof(args), "{\"repo_path\":\"%s\",\"status\":true}", repos[i]);
        char *status = cbm_mcp_handle_tool(srv, "index_repository", args);
        ASSERT_NOT_NULL(status);
        if (i == 0) {
            ASSERT_TRUE(response_contains_json_fragment(indexed, "\"status\":\"indexed\""));
            ASSERT_TRUE(response_contains_json_fragment(status, "\"state\":\"idle\""));
        } else {
            ASSERT_NOT_NULL(strstr(indexed, refusal));
            ASSERT_NOT_NULL(strstr(status, refusal));
        }
        free(indexed);
        free(status);
    }

    ASSERT_EQ(cbm_setenv("CBM_ALLOWED_ROOT", "", 1), 0);
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\",\"mode\":\"fast\"}", outside);
    char *unbounded = cbm_mcp_handle_tool(srv, "index_repository", args);
    ASSERT_NOT_NULL(unbounded);
    ASSERT_TRUE(response_contains_json_fragment(unbounded, "\"status\":\"indexed\""));
    free(unbounded);

    cbm_mcp_server_free(srv);
    mcp_test_env_restore("CBM_ALLOWED_ROOT", saved_allowed);
    mcp_test_env_restore("CBM_CACHE_DIR", saved_cache);
    th_rmtree(base);
    PASS();
}

/* ── BM25 prose search (#518 / #519) ───────────────────────────────
 *
 * Module used to be filtered out of BM25 results outright, which made the
 * prose it carries unreachable no matter how it was indexed. These cover the query side: prose is
 * findable, the excluded labels come back, and the ranked query and the count query still agree. */

static cbm_mcp_server_t *setup_prose_search_server(const char *proj) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    if (!srv) {
        return NULL;
    }
    cbm_store_t *st = cbm_mcp_server_store(srv);
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/prose");

    cbm_node_t documented = {.project = proj,
                             .label = "Class",
                             .name = "Installation",
                             .qualified_name = "prose.install.Installation",
                             .file_path = "install.h",
                             .start_line = 1,
                             .end_line = 20,
                             .properties_json = "{\"docstring\":\"provisions an ephemeral "
                                                "workstation runner and seeds the cache\"}"};
    cbm_store_upsert_node(st, &documented);

    cbm_node_t module = {.project = proj,
                         .label = "Module",
                         .name = "action.cpp",
                         .qualified_name = "prose.action",
                         .file_path = "action.cpp",
                         .start_line = 1,
                         .end_line = 40,
                         .properties_json =
                             "{\"docstring\":\"aggregates telemetry from every shard\"}"};
    cbm_store_upsert_node(st, &module);

    cbm_node_t fn = {.project = proj,
                     .label = "Function",
                     .name = "telemetryCollector",
                     .qualified_name = "prose.src.telemetryCollector",
                     .file_path = "src/collect.c",
                     .start_line = 3,
                     .end_line = 9};
    cbm_store_upsert_node(st, &fn);

    cbm_store_fts_rebuild(st, NULL, 0);
    return srv;
}

static char *prose_search(cbm_mcp_server_t *srv, const char *proj, const char *query) {
    char req[512];
    snprintf(req, sizeof(req),
             "{\"jsonrpc\":\"2.0\",\"id\":518,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"search_graph\","
             "\"arguments\":{\"project\":\"%s\",\"query\":\"%s\",\"limit\":10}}}",
             proj, query);
    char *resp = cbm_mcp_server_handle(srv, req);
    if (!resp) {
        return NULL;
    }
    char *inner = extract_text_content(resp);
    free(resp);
    return inner;
}

TEST(bm25_finds_class_by_its_comment_issue518) {
    cbm_mcp_server_t *srv = setup_prose_search_server("prose518");
    ASSERT_NOT_NULL(srv);

    /* "ephemeral" appears NOWHERE in any identifier — only in the
     * comment of the class. Before the body column it was unfindable. */
    char *inner = prose_search(srv, "prose518", "ephemeral");
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "search_mode: bm25"));
    ASSERT_NOT_NULL(strstr(inner, "prose.install.Installation"));
    ASSERT_NOT_NULL(strstr(inner, "Class"));
    free(inner);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(bm25_finds_module_by_promoted_description_issue519) {
    cbm_mcp_server_t *srv = setup_prose_search_server("prose519");
    ASSERT_NOT_NULL(srv);

    /* A file's own description, carried by its Module node. Module
     * was one of the labels the BM25 filter used to drop unconditionally. */
    char *inner = prose_search(srv, "prose519", "shard");
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "prose.action"));
    ASSERT_NOT_NULL(strstr(inner, "Module"));
    free(inner);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(bm25_results_and_total_stay_consistent_issue518) {
    /* The ranked query and the count query share an inner candidate window and
     * MIRROR each other's filter. Changing the label exclusion (or the weights)
     * in only one silently reports a total that does not describe the rows. */
    cbm_mcp_server_t *srv = setup_prose_search_server("prosecount");
    ASSERT_NOT_NULL(srv);

    char *inner = prose_search(srv, "prosecount", "telemetry");
    ASSERT_NOT_NULL(inner);
    /* Both the Module (body: "aggregates telemetry...") and the Function
     * (name: telemetryCollector) match, and both are now eligible. */
    const char *total = strstr(inner, "total: ");
    const char *results = strstr(inner, "results: ");
    ASSERT_NOT_NULL(total);
    ASSERT_NOT_NULL(results);
    int total_n = atoi(total + strlen("total: "));
    int results_n = atoi(results + strlen("results: "));
    ASSERT_EQ(total_n, 2);
    ASSERT_EQ(results_n, total_n);
    ASSERT_NOT_NULL(strstr(inner, "prose.action"));
    ASSERT_NOT_NULL(strstr(inner, "prose.src.telemetryCollector"));
    free(inner);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(bm25_identifier_match_outranks_prose_only_match_issue518) {
    /* The 0.3 body weight is what keeps prose from drowning identifiers. Both
     * candidates carry the same label boost, so the ordering here is decided by
     * the column weights alone. */
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    const char *proj = "prose-rank";
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, "/tmp/prose-rank");

    cbm_node_t by_name = {.project = proj,
                          .label = "Function",
                          .name = "reconcile",
                          .qualified_name = "pr.a.reconcile",
                          .file_path = "a.c"};
    ASSERT_TRUE(cbm_store_upsert_node(st, &by_name) > 0);

    cbm_node_t by_body = {.project = proj,
                          .label = "Function",
                          .name = "zzz",
                          .qualified_name = "pr.b.zzz",
                          .file_path = "b.c",
                          .properties_json = "{\"docstring\":\"reconcile the ledger\"}"};
    ASSERT_TRUE(cbm_store_upsert_node(st, &by_body) > 0);
    ASSERT_EQ(cbm_store_fts_rebuild(st, NULL, 0), CBM_STORE_OK);

    char *inner = prose_search(srv, proj, "reconcile");
    ASSERT_NOT_NULL(inner);
    const char *name_hit = strstr(inner, "pr.a.reconcile");
    const char *body_hit = strstr(inner, "pr.b.zzz");
    ASSERT_NOT_NULL(name_hit);        /* the identifier match */
    ASSERT_NOT_NULL(body_hit);        /* the prose-only match still SURFACES ... */
    ASSERT_TRUE(name_hit < body_hit); /* ... but never above the identifier */
    free(inner);

    cbm_mcp_server_free(srv);
    PASS();
}

TEST(bm25_searches_legacy_four_column_fts_without_error_issue518) {
    /* No index-format bump means a database whose nodes_fts predates the body
     * column is opened by the current binary. bm25()'s fifth weight must be
     * inert there, not an error: FTS5 reads a weight only for a column an
     * instance actually landed in. */
    char *td = th_mktempdir("cbm_mcp_legacy_fts");
    ASSERT_NOT_NULL(td);
    /* cbm_mcp_server_new(project) opens <cache_dir>/<project>.db, so seeding
     * the legacy table THERE is what puts the server on a pre-body database —
     * the same way a real upgrade finds one. */
    char saved_cache[512] = {0};
    const char *prev = getenv("CBM_CACHE_DIR");
    if (prev) {
        snprintf(saved_cache, sizeof(saved_cache), "%s", prev);
    }
    cbm_setenv("CBM_CACHE_DIR", td, 1);

    const char *proj = "legacyfts";
    char dbpath[600];
    snprintf(dbpath, sizeof(dbpath), "%s/%s.db", td, proj);

    sqlite3 *raw = NULL;
    ASSERT_EQ(sqlite3_open(dbpath, &raw), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(raw,
                           "CREATE VIRTUAL TABLE nodes_fts USING fts5("
                           "  name, qualified_name, label, file_path,"
                           "  content='', tokenize='unicode61 remove_diacritics 2');",
                           NULL, NULL, NULL),
              SQLITE_OK);
    sqlite3_close(raw);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(proj);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(st);
    cbm_mcp_server_set_project(srv, proj);
    cbm_store_upsert_project(st, proj, td);

    cbm_node_t fn = {.project = proj,
                     .label = "Function",
                     .name = "reconcile",
                     .qualified_name = "legacy.a.reconcile",
                     .file_path = "a.c",
                     .properties_json = "{\"docstring\":\"prose that cannot be indexed here\"}"};
    ASSERT_TRUE(cbm_store_upsert_node(st, &fn) > 0);
    ASSERT_EQ(cbm_store_fts_rebuild(st, NULL, 0), CBM_STORE_OK);

    char *inner = prose_search(srv, proj, "reconcile");
    ASSERT_NOT_NULL(inner);
    ASSERT_NOT_NULL(strstr(inner, "search_mode: bm25"));
    ASSERT_NOT_NULL(strstr(inner, "legacy.a.reconcile"));
    free(inner);

    /* Prose is absent rather than broken — a degrade, not a failure. */
    inner = prose_search(srv, proj, "indexed");
    ASSERT_NOT_NULL(inner);
    ASSERT_NULL(strstr(inner, "legacy.a.reconcile"));
    free(inner);

    cbm_mcp_server_free(srv);
    if (saved_cache[0]) {
        cbm_setenv("CBM_CACHE_DIR", saved_cache, 1);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    th_rmtree(td);
    PASS();
}

/* #2144: the tool schema advertises both flags and the description explains
 * what the call waits for and the polling pattern. */
TEST(index_repository_schema_documents_async_polling_issue2144) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    char *resp =
        cbm_mcp_server_handle(srv, "{\"jsonrpc\":\"2.0\",\"id\":2144,\"method\":\"tools/list\"}");
    cbm_mcp_server_free(srv);
    ASSERT_NOT_NULL(resp);
    ASSERT_NOT_NULL(strstr(resp, "\"async\":{\"type\":\"boolean\""));
    ASSERT_NOT_NULL(strstr(resp, "\"status\":{\"type\":\"boolean\""));
    ASSERT_NOT_NULL(strstr(resp, "Returns when C and C++ are ready"));
    ASSERT_NOT_NULL(strstr(resp, "poll with status:true"));
    free(resp);
    PASS();
}

TEST(tool_search_graph_limit_above_ceiling_is_capped) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);
    const char *project = "limit-ceiling";
    cbm_mcp_server_set_project(srv, project);
    ASSERT_EQ(cbm_store_upsert_project(store, project, "/tmp/limit-ceiling"), CBM_STORE_OK);
    enum { LIMIT_CEILING = 500, NODES = 600 };
    ASSERT_EQ(cbm_store_begin(store), CBM_STORE_OK);
    for (int i = 0; i < NODES; i++) {
        char name[32];
        char qualified_name[64];
        snprintf(name, sizeof(name), "fn_%03d", i);
        snprintf(qualified_name, sizeof(qualified_name), "limit-ceiling.m.%s", name);
        cbm_node_t node = {.project = project,
                           .label = "Function",
                           .name = name,
                           .qualified_name = qualified_name,
                           .file_path = "m.c",
                           .start_line = i + 1,
                           .end_line = i + 1};
        ASSERT_GT(cbm_store_upsert_node(store, &node), 0);
    }
    ASSERT_EQ(cbm_store_commit(store), CBM_STORE_OK);

    char *response =
        cbm_mcp_handle_tool(srv, "search_graph",
                            "{\"project\":\"limit-ceiling\",\"label\":\"Function\",\"limit\":9999,"
                            "\"format\":\"json\",\"max_output_tokens\":1000000}");
    ASSERT_NOT_NULL(response);
    char *inner = extract_text_content(response);
    ASSERT_NOT_NULL(inner);
    yyjson_doc *doc = yyjson_read(inner, strlen(inner), 0);
    ASSERT_NOT_NULL(doc);
    yyjson_val *root = yyjson_doc_get_root(doc);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(root, "returned")), LIMIT_CEILING);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(root, "total")), NODES);
    ASSERT_TRUE(yyjson_get_bool(yyjson_obj_get(root, "has_more")));
    yyjson_doc_free(doc);
    free(inner);
    free(response);
    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_trace_cursor_truncated_after_leg_is_rejected) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *st = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(st);
    const char *proj = "cursor-leg";
    cbm_mcp_server_set_project(srv, proj);
    ASSERT_EQ(cbm_store_upsert_project(st, proj, "/tmp/cursor-leg"), CBM_STORE_OK);
    cbm_node_t hub = {.project = proj,
                      .label = "Function",
                      .name = "hub",
                      .qualified_name = "cursor-leg.h.hub",
                      .file_path = "h.c",
                      .start_line = 1,
                      .end_line = 9};
    int64_t hid = cbm_store_upsert_node(st, &hub);
    ASSERT_GT(hid, 0);
    cbm_node_t callee = {.project = proj,
                         .label = "Function",
                         .name = "leaf",
                         .qualified_name = "cursor-leg.m.leaf",
                         .file_path = "m.c",
                         .start_line = 1,
                         .end_line = 3};
    int64_t lid = cbm_store_upsert_node(st, &callee);
    ASSERT_GT(lid, 0);
    cbm_edge_t e = {.project = proj, .source_id = hid, .target_id = lid, .type = "CALLS"};
    ASSERT_GT(cbm_store_insert_edge(st, &e), 0);

    /* A token that ends right after the leg character has no generation,
     * hash, hop or node fields to read; it is rejected like any other
     * malformed token. */
    static const char *const tokens[] = {"c1.o", "c1.i"};
    for (size_t t = 0; t < sizeof(tokens) / sizeof(tokens[0]); t++) {
        char req[256];
        snprintf(req, sizeof(req),
                 "{\"project\":\"cursor-leg\",\"function_name\":\"hub\","
                 "\"direction\":\"outbound\",\"limit\":5,\"cursor\":\"%s\"}",
                 tokens[t]);
        char *response = cbm_mcp_handle_tool(srv, "trace_call_path", req);
        ASSERT_NOT_NULL(response);
        char *inner = extract_text_content(response);
        free(response);
        ASSERT_NOT_NULL(inner);
        ASSERT_NOT_NULL(strstr(inner, "invalid_cursor"));
        free(inner);
    }
    cbm_mcp_server_free(srv);
    PASS();
}

TEST(tool_check_index_coverage_parse_gap_precedes_unresolved_calls) {
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    const char *project = "coverage-priority";
    cbm_mcp_server_set_project(srv, project);
    ASSERT_EQ(cbm_store_upsert_project(store, project, "/tmp/coverage-priority"), CBM_STORE_OK);
    ASSERT_EQ(cbm_store_upsert_file_hash(store, project, "mixed.cpp", "fixture", 0, 0),
              CBM_STORE_OK);
    const char *kinds[] = {"parse_partial", "parse_unusable", "oversized", "not_indexed_file"};
    const char *statuses[] = {"partial", "unusable", "skipped", "excluded"};
    for (size_t i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
        cbm_coverage_row_t rows[] = {
            {.rel_path = "mixed.cpp", .kind = "unresolved_calls", .detail = "[]"},
            {.rel_path = "mixed.cpp", .kind = kinds[i], .detail = "1-2"},
        };
        ASSERT_EQ(cbm_store_coverage_replace(store, project, rows, 2), CBM_STORE_OK);
        char *response = cbm_mcp_handle_tool(
            srv, "check_index_coverage",
            "{\"project\":\"coverage-priority\",\"paths\":[\"mixed.cpp\"],\"format\":\"json\"}");
        ASSERT_NOT_NULL(response);
        char *inner = extract_text_content(response);
        ASSERT_NOT_NULL(inner);
        yyjson_doc *doc = yyjson_read(inner, strlen(inner), 0);
        ASSERT_NOT_NULL(doc);
        yyjson_val *path = yyjson_arr_get(yyjson_obj_get(yyjson_doc_get_root(doc), "paths"), 0);
        ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(path, "status")), statuses[i]);
        ASSERT_EQ(yyjson_arr_size(yyjson_obj_get(path, "coverage")), 2);
        yyjson_doc_free(doc);
        free(inner);
        free(response);
    }
    cbm_mcp_server_free(srv);
    PASS();
}

TEST(trace_path_data_flow_filters_by_parameter_name_issue3281) {
    const char *project = "trace-param-filter-3281";
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv);
    cbm_store_t *store = cbm_mcp_server_store(srv);
    ASSERT_NOT_NULL(store);
    cbm_mcp_server_set_project(srv, project);
    ASSERT_EQ(cbm_store_upsert_project(store, project, cbm_tmpdir()), CBM_STORE_OK);

    cbm_node_t fetch = {
        .project = project,
        .label = "Function",
        .name = "fetch",
        .qualified_name = "app.fetch",
        .file_path = "app.cpp",
        .start_line = 1,
        .end_line = 2,
        .properties_json = "{\"param_names\":[\"url\",\"token\"]}",
    };
    cbm_node_t handler_a = {
        .project = project,
        .label = "Function",
        .name = "handler_a",
        .qualified_name = "app.handler_a",
        .file_path = "app.cpp",
        .start_line = 4,
        .end_line = 5,
        .properties_json = "{\"param_names\":[\"u\",\"t\"]}",
    };
    cbm_node_t handler_kw = {
        .project = project,
        .label = "Function",
        .name = "handler_kw",
        .qualified_name = "app.handler_kw",
        .file_path = "app.cpp",
        .start_line = 7,
        .end_line = 8,
        .properties_json = "{\"param_names\":[\"t\"]}",
    };
    cbm_node_t outer2 = {
        .project = project,
        .label = "Function",
        .name = "outer2",
        .qualified_name = "app.outer2",
        .file_path = "app.cpp",
        .start_line = 10,
        .end_line = 11,
        .properties_json = "{\"param_names\":[\"v\"]}",
    };
    cbm_node_t handler_const = {
        .project = project,
        .label = "Function",
        .name = "handler_const",
        .qualified_name = "app.handler_const",
        .file_path = "app.cpp",
        .start_line = 13,
        .end_line = 14,
    };
    cbm_node_t outer_const = {
        .project = project,
        .label = "Function",
        .name = "outer_const",
        .qualified_name = "app.outer_const",
        .file_path = "app.cpp",
        .start_line = 16,
        .end_line = 17,
    };
    cbm_node_t relay = {
        .project = project,
        .label = "Function",
        .name = "relay",
        .qualified_name = "app.relay",
        .file_path = "app.cpp",
        .start_line = 19,
        .end_line = 20,
        .properties_json = "{\"param_names\":[\"token\",\"url\"]}",
    };
    cbm_node_t sink = {
        .project = project,
        .label = "Function",
        .name = "sink",
        .qualified_name = "app.sink",
        .file_path = "app.cpp",
        .start_line = 22,
        .end_line = 23,
        .properties_json = "{\"param_names\":[\"s_tok\",\"s_url\"]}",
    };
    int64_t fetch_id = cbm_store_upsert_node(store, &fetch);
    int64_t a_id = cbm_store_upsert_node(store, &handler_a);
    int64_t kw_id = cbm_store_upsert_node(store, &handler_kw);
    int64_t outer2_id = cbm_store_upsert_node(store, &outer2);
    int64_t hconst_id = cbm_store_upsert_node(store, &handler_const);
    int64_t oconst_id = cbm_store_upsert_node(store, &outer_const);
    int64_t relay_id = cbm_store_upsert_node(store, &relay);
    int64_t sink_id = cbm_store_upsert_node(store, &sink);
    ASSERT_GT(fetch_id, 0);
    ASSERT_GT(a_id, 0);
    ASSERT_GT(kw_id, 0);
    ASSERT_GT(outer2_id, 0);
    ASSERT_GT(hconst_id, 0);
    ASSERT_GT(oconst_id, 0);
    ASSERT_GT(relay_id, 0);
    ASSERT_GT(sink_id, 0);

    cbm_edge_t edges[] = {
        {.project = project,
         .source_id = a_id,
         .target_id = fetch_id,
         .type = "CALLS",
         .properties_json = "{\"args\":[{\"i\":0,\"e\":\"u\"},{\"i\":1,\"e\":\"t\"}]}"},
        /* Real extractor shape: keyword arguments also carry positional index "i". */
        {.project = project,
         .source_id = kw_id,
         .target_id = fetch_id,
         .type = "CALLS",
         .properties_json = "{\"args\":[{\"i\":0,\"k\":\"token\",\"e\":\"t\"}]}"},
        {.project = project,
         .source_id = outer2_id,
         .target_id = kw_id,
         .type = "CALLS",
         .properties_json = "{\"args\":[{\"i\":0,\"e\":\"v\"}]}"},
        {.project = project,
         .source_id = hconst_id,
         .target_id = fetch_id,
         .type = "CALLS",
         .properties_json = "{\"args\":[{\"i\":0,\"k\":\"token\",\"e\":\"lit\"}]}"},
        {.project = project,
         .source_id = oconst_id,
         .target_id = hconst_id,
         .type = "CALLS",
         .properties_json = "{\"args\":[{\"i\":0,\"e\":\"1\"}]}"},
        {.project = project,
         .source_id = relay_id,
         .target_id = fetch_id,
         .type = "CALLS",
         .properties_json = "{\"args\":[{\"i\":0,\"e\":\"url\"},{\"i\":1,\"e\":\"token\"}]}"},
        {.project = project,
         .source_id = fetch_id,
         .target_id = sink_id,
         .type = "CALLS",
         .properties_json = "{\"args\":[{\"i\":0,\"e\":\"token\"},{\"i\":1,\"e\":\"url\"}]}"},
    };
    for (size_t i = 0; i < sizeof(edges) / sizeof(edges[0]); i++) {
        ASSERT_GT(cbm_store_insert_edge(store, &edges[i]), 0);
    }

    /* 1. Inbound positional "url" (index 0): handler_kw (i:0, k:"token") and outer2 must drop. */
    char *resp_url = cbm_mcp_handle_tool(
        srv, "trace_path",
        "{\"project\":\"trace-param-filter-3281\",\"function_name\":\"fetch\","
        "\"direction\":\"inbound\",\"mode\":\"data_flow\",\"parameter_name\":\"url\","
        "\"format\":\"json\"}");
    char *in_url = extract_text_content(resp_url);
    ASSERT_NOT_NULL(in_url);
    yyjson_doc *doc_url = yyjson_read(in_url, strlen(in_url), 0);
    ASSERT_NOT_NULL(doc_url);
    yyjson_val *root_url = yyjson_doc_get_root(doc_url);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(root_url, "callers_total")), 2);
    yyjson_val *row_a =
        trace_grouped_row_named(yyjson_obj_get(root_url, "callers"), "handler_a", NULL);
    ASSERT_NOT_NULL(row_a);
    yyjson_val *args_a = yyjson_arr_get(row_a, 2);
    ASSERT_EQ(yyjson_arr_size(args_a), 1);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(yyjson_arr_get(args_a, 0), "e")), "u");
    ASSERT_NOT_NULL(trace_grouped_row_named(yyjson_obj_get(root_url, "callers"), "relay", NULL));
    ASSERT_NULL(trace_grouped_row_named(yyjson_obj_get(root_url, "callers"), "handler_kw", NULL));
    ASSERT_NULL(trace_grouped_row_named(yyjson_obj_get(root_url, "callers"), "outer2", NULL));
    yyjson_doc_free(doc_url);
    free(in_url);
    free(resp_url);

    /* 2. Inbound "token": keeps hop-1 callers + hop-2 outer2 (via param t), prunes outer_const. */
    char *resp_tok = cbm_mcp_handle_tool(
        srv, "trace_path",
        "{\"project\":\"trace-param-filter-3281\",\"function_name\":\"fetch\","
        "\"direction\":\"inbound\",\"mode\":\"data_flow\",\"parameter_name\":\"token\","
        "\"format\":\"json\"}");
    char *in_tok = extract_text_content(resp_tok);
    ASSERT_NOT_NULL(in_tok);
    yyjson_doc *doc_tok = yyjson_read(in_tok, strlen(in_tok), 0);
    ASSERT_NOT_NULL(doc_tok);
    yyjson_val *root_tok = yyjson_doc_get_root(doc_tok);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(root_tok, "callers_total")), 5);
    yyjson_val *row_kw =
        trace_grouped_row_named(yyjson_obj_get(root_tok, "callers"), "handler_kw", NULL);
    ASSERT_NOT_NULL(row_kw);
    yyjson_val *row_o2 =
        trace_grouped_row_named(yyjson_obj_get(root_tok, "callers"), "outer2", NULL);
    ASSERT_NOT_NULL(row_o2);
    ASSERT_EQ(yyjson_get_int(yyjson_arr_get(row_o2, 1)), 2);
    yyjson_val *args_o2 = yyjson_arr_get(row_o2, 2);
    ASSERT_EQ(yyjson_arr_size(args_o2), 1);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(yyjson_arr_get(args_o2, 0), "e")), "v");
    ASSERT_NOT_NULL(
        trace_grouped_row_named(yyjson_obj_get(root_tok, "callers"), "handler_const", NULL));
    ASSERT_NULL(trace_grouped_row_named(yyjson_obj_get(root_tok, "callers"), "outer_const", NULL));
    yyjson_doc_free(doc_tok);
    free(in_tok);
    free(resp_tok);

    /* 3. Outbound "url" from relay(token, url): matches expression "e":"url", propagates to sink.
     */
    char *resp_out = cbm_mcp_handle_tool(
        srv, "trace_path",
        "{\"project\":\"trace-param-filter-3281\",\"function_name\":\"relay\","
        "\"direction\":\"outbound\",\"mode\":\"data_flow\",\"parameter_name\":\"url\","
        "\"format\":\"json\"}");
    char *in_out = extract_text_content(resp_out);
    ASSERT_NOT_NULL(in_out);
    yyjson_doc *doc_out = yyjson_read(in_out, strlen(in_out), 0);
    ASSERT_NOT_NULL(doc_out);
    yyjson_val *root_out = yyjson_doc_get_root(doc_out);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(root_out, "callees_total")), 2);
    yyjson_val *row_fetch =
        trace_grouped_row_named(yyjson_obj_get(root_out, "callees"), "fetch", NULL);
    ASSERT_NOT_NULL(row_fetch);
    yyjson_val *args_fetch = yyjson_arr_get(row_fetch, 2);
    ASSERT_EQ(yyjson_arr_size(args_fetch), 1);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(yyjson_arr_get(args_fetch, 0), "i")), 0);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(yyjson_arr_get(args_fetch, 0), "e")), "url");
    yyjson_val *row_sink =
        trace_grouped_row_named(yyjson_obj_get(root_out, "callees"), "sink", NULL);
    ASSERT_NOT_NULL(row_sink);
    yyjson_val *args_sink = yyjson_arr_get(row_sink, 2);
    ASSERT_EQ(yyjson_arr_size(args_sink), 1);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(yyjson_arr_get(args_sink, 0), "i")), 1);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(yyjson_arr_get(args_sink, 0), "e")), "url");
    yyjson_doc_free(doc_out);
    free(in_out);
    free(resp_out);

    /* 4. Default tree (TOON) format exercises cbm_json_writer_allocator filtered args path. */
    char *resp_tree = cbm_mcp_handle_tool(
        srv, "trace_path",
        "{\"project\":\"trace-param-filter-3281\",\"function_name\":\"relay\","
        "\"direction\":\"outbound\",\"mode\":\"data_flow\",\"parameter_name\":\"url\"}");
    char *in_tree = extract_text_content(resp_tree);
    ASSERT_NOT_NULL(in_tree);
    ASSERT_NOT_NULL(strstr(in_tree, "callees_total: 2"));
    ASSERT_NOT_NULL(strstr(in_tree, "app.fetch"));
    ASSERT_NOT_NULL(strstr(in_tree, "app.sink"));
    ASSERT_NOT_NULL(strstr(in_tree, "\\\"e\\\":\\\"url\\\""));
    ASSERT_NULL(strstr(in_tree, "\\\"e\\\":\\\"token\\\""));
    free(in_tree);
    free(resp_tree);

    /* 5. Nonexistent parameter "nosuchparam": 0 callers and 0 callees match. */
    char *resp_none = cbm_mcp_handle_tool(
        srv, "trace_path",
        "{\"project\":\"trace-param-filter-3281\",\"function_name\":\"fetch\","
        "\"direction\":\"inbound\",\"mode\":\"data_flow\",\"parameter_name\":\"nosuchparam\","
        "\"format\":\"json\"}");
    char *in_none = extract_text_content(resp_none);
    ASSERT_NOT_NULL(in_none);
    yyjson_doc *doc_none = yyjson_read(in_none, strlen(in_none), 0);
    ASSERT_NOT_NULL(doc_none);
    yyjson_val *root_none = yyjson_doc_get_root(doc_none);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(root_none, "callers_total")), 0);
    yyjson_doc_free(doc_none);
    free(in_none);
    free(resp_none);

    char *resp_out_none = cbm_mcp_handle_tool(
        srv, "trace_path",
        "{\"project\":\"trace-param-filter-3281\",\"function_name\":\"relay\","
        "\"direction\":\"outbound\",\"mode\":\"data_flow\",\"parameter_name\":\"nosuchparam\","
        "\"format\":\"json\"}");
    char *in_out_none = extract_text_content(resp_out_none);
    ASSERT_NOT_NULL(in_out_none);
    yyjson_doc *doc_out_none = yyjson_read(in_out_none, strlen(in_out_none), 0);
    ASSERT_NOT_NULL(doc_out_none);
    yyjson_val *root_out_none = yyjson_doc_get_root(doc_out_none);
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(root_out_none, "callees_total")), 0);
    yyjson_doc_free(doc_out_none);
    free(in_out_none);
    free(resp_out_none);

    cbm_mcp_server_free(srv);
    PASS();
}

SUITE(mcp) {
    RUN_TEST(tree_cell_reversibly_encodes_invalid_utf8);
    RUN_TEST(output_text_accepts_embedded_nul_as_valid_utf8);
    RUN_TEST(json_to_tree_uses_header_once_rows_without_losing_metadata);
    RUN_TEST(json_to_tree_keeps_multiline_source_readable);
    RUN_TEST(json_to_tree_quotes_dynamic_keys_without_line_injection);
    RUN_TEST(json_to_tree_preserves_embedded_nul_keys_values_and_table_cells);
    RUN_TEST(tree_table_uses_prefix_dictionary_only_when_it_materially_wins);
    RUN_TEST(jsonrpc_parse_request);
    RUN_TEST(jsonrpc_parse_notification);
    RUN_TEST(jsonrpc_parse_invalid);
    RUN_TEST(jsonrpc_parse_tools_call);
    RUN_TEST(jsonrpc_parse_string_id_issue253);
    RUN_TEST(jsonrpc_format_response_string_id_issue253);
    RUN_TEST(jsonrpc_format_response);
    RUN_TEST(jsonrpc_format_error);
    RUN_TEST(mcp_initialize_response);
    RUN_TEST(mcp_tools_list);
    RUN_TEST(mcp_tools_help_list_matches_registry);
    RUN_TEST(mcp_tools_list_latest_metadata);
    RUN_TEST(mcp_discovery_defaults_match_runtime_contract);
    RUN_TEST(mcp_metadata_byte_budget);
    RUN_TEST(mcp_tools_list_loads_structural_path_upfront);
    RUN_TEST(mcp_server_instructions_name_structural_questions);
    RUN_TEST(mcp_tools_have_behavior_annotations);
    RUN_TEST(mcp_tool_annotations_only_mutators_are_writable_issue2118);
    RUN_TEST(mcp_index_repository_declares_name_override_issue571);
    RUN_TEST(mcp_tools_array_schemas_have_items);
    RUN_TEST(mcp_search_graph_pattern_descriptions_issue2050);
    RUN_TEST(mcp_check_index_coverage_description_names_required_inputs_issue3130);
    RUN_TEST(mcp_text_result);
    RUN_TEST(mcp_text_result_omits_structured_content_for_plain_text);
    RUN_TEST(mcp_text_result_reversibly_encodes_invalid_utf8_as_standard_json);
    RUN_TEST(mcp_cancel_matches_request_id);
    RUN_TEST(mcp_text_result_error);
    RUN_TEST(mcp_get_tool_name);
    RUN_TEST(mcp_get_arguments);
    RUN_TEST(mcp_get_string_arg);
    RUN_TEST(mcp_get_int_arg);
    RUN_TEST(mcp_get_bool_arg);
    RUN_TEST(server_handle_initialize);
    RUN_TEST(server_handle_initialized_notification);
    RUN_TEST(server_handle_tools_list);
    RUN_TEST(server_handle_tools_list_defaults_to_all_tools_and_accepts_cursor);
    RUN_TEST(server_handle_logs_request_without_params);
    RUN_TEST(server_handle_failed_request_logs_its_error);
    RUN_TEST(server_handle_failed_request_log_cut_keeps_whole_characters);
    RUN_TEST(server_handle_unknown_method);
    RUN_TEST(server_handle_discover_probe_logs_info);
    RUN_TEST(tool_list_projects_empty);
    RUN_TEST(tool_list_projects_empty_cache_returns_wellformed_empty_page);
    RUN_TEST(tool_unknown_tool);
    RUN_TEST(tool_get_file_outline_returns_bounded_filtered_columnar_rows_issue469);
    RUN_TEST(tool_get_file_outline_validates_json_path_limit_and_cancel_issue469);
    RUN_TEST(tool_search_graph_basic);
    RUN_TEST(tool_search_graph_empty_hint_describes_combined_filters_issue1366);
    RUN_TEST(tool_search_graph_grouped_dotless_qn_round_trips);
    RUN_TEST(tool_overload_presentation_issue2061);
    RUN_TEST(tool_trace_totals_respect_test_filter);
    RUN_TEST(tool_trace_totals_respect_test_filter_tests_root_subtree_issue1294);
    RUN_TEST(tool_get_code_snippet_clips_whole_file_node);
    RUN_TEST(tool_get_code_snippet_file_node_uses_actual_line_count_issue2791);
    RUN_TEST(tool_get_code_snippet_pages_function_body);
    RUN_TEST(tool_get_code_snippet_omits_over_budget_whole_line);
    RUN_TEST(tool_get_code_snippet_pages_outline_rows_to_exact_budget);
    RUN_TEST(mcp_every_tool_result_is_duplication_free);
    RUN_TEST(tool_search_graph_includes_node_properties);
    RUN_TEST(tool_index_status_keeps_authoritative_ignored_total_when_rows_are_sampled);
    RUN_TEST(tool_index_status_reports_an_unreadable_count_as_an_error);
    RUN_TEST(tool_output_byte_budgets);
    RUN_TEST(tool_index_status_is_lean_by_default);
    RUN_TEST(tool_output_regression_gate);
    RUN_TEST(tool_search_graph_query_honors_file_pattern_issue552);
    RUN_TEST(tool_search_graph_bm25_reports_candidate_saturation);
    RUN_TEST(tool_search_graph_bm25_applies_label_filter);
    RUN_TEST(tool_search_graph_bm25_label_filter_selects_candidate_window);
    RUN_TEST(tool_search_graph_bm25_label_scope_keeps_rank_order);
    RUN_TEST(tool_search_graph_bm25_serves_unranked_labels_when_named);
    RUN_TEST(tool_search_graph_bm25_zero_hint_names_the_label);
    RUN_TEST(tool_search_graph_bm25_post_window_filters_rank_every_candidate);
    RUN_TEST(tool_search_graph_bm25_empty_window_ranks_every_candidate);
    RUN_TEST(tool_search_graph_bm25_ranks_exact_name_first);
    RUN_TEST(tool_search_graph_budget_preserves_long_values_and_continuation);
    RUN_TEST(mcp_resource_discovery_methods_return_empty_lists);
    RUN_TEST(tool_list_projects_scan_stops_at_request_cancellation_issue2796);
    RUN_TEST(tool_project_name_miss_scan_stops_at_request_cancellation_issue2796);
    RUN_TEST(tool_list_projects_tree_uses_one_stable_header_and_keeps_json_direct);
    RUN_TEST(tool_project_discovery_agrees_across_store_switches_issue1115);
    RUN_TEST(tool_list_projects_preserves_root_beyond_one_kib);
    RUN_TEST(tool_index_status_no_project);
    RUN_TEST(tool_check_index_coverage_finds_path_beyond_status_cap);
    RUN_TEST(tool_check_index_coverage_pages_exact_paths_and_restores_raw_diagnostics);
    RUN_TEST(tool_check_index_coverage_reports_truncation_marker_issue963);
    RUN_TEST(tool_check_index_coverage_reports_paths_scopes_and_ranges);
    RUN_TEST(tool_check_index_coverage_preserves_multiple_scope_labels);
    RUN_TEST(tool_check_index_coverage_accepts_truncated_ignored_catalog_for_fresh_path_issue1613);
    RUN_TEST(tool_check_index_coverage_freshness_uses_indexer_mtime_source_issue1714);
    RUN_TEST(tool_check_index_coverage_rejects_stale_generation);
    RUN_TEST(tool_check_index_coverage_requires_source_when_file_metadata_changed);
    RUN_TEST(tool_check_index_coverage_freshness_verifies_content_issue2585);
    RUN_TEST(tool_get_code_snippet_withholds_source_whose_content_drifted_issue2585);
    RUN_TEST(tool_responses_carry_store_generation_issue2585);
    RUN_TEST(tool_check_index_coverage_surfaces_lookup_errors);
    RUN_TEST(tool_index_status_includes_git_metadata);
    RUN_TEST(tool_index_status_fails_closed_without_indexed_checkout_identity);
    RUN_TEST(tool_index_status_omits_freshness_by_default);
    RUN_TEST(tool_index_status_freshness_verdict_current_when_indexed_checkout_matches);
    RUN_TEST(tool_index_status_freshness_verdict_stale_when_indexed_checkout_mismatches);
    RUN_TEST(tool_index_status_freshness_verdict_stale_when_tracked_changes);
    RUN_TEST(tool_index_status_freshness_verdict_unknown_when_untracked_only);
    RUN_TEST(tool_index_status_freshness_verdict_stale_when_tracked_and_untracked);
    RUN_TEST(tool_index_status_freshness_status_unavailable_non_git);
    RUN_TEST(tool_index_status_freshness_sample_cap_truncates);
    RUN_TEST(tool_trace_path_recursion_metadata_issue2816);
    RUN_TEST(tool_trace_path_recursion_union_and_edges_issue2816);
    RUN_TEST(tool_trace_path_recursion_survives_budget_floor_issue2816);
    RUN_TEST(tool_trace_call_path_not_found);
    RUN_TEST(tool_call_invalid_project_name_leaves_no_corrupt_litter_issue1425);
    RUN_TEST(tool_trace_missing_function_name);
    RUN_TEST(tool_trace_call_path_ambiguous);
    RUN_TEST(tool_trace_path_definition_beats_c_macro_c1);
    RUN_TEST(tool_trace_union_records_min_hop_across_seeds);
    RUN_TEST(tool_trace_path_possible_callees_stay_apart_from_calls);
    RUN_TEST(tool_trace_path_possible_callees_follow_the_hierarchy);
    RUN_TEST(tool_trace_path_possible_callees_filter_tests_and_non_callables);
    RUN_TEST(tool_trace_path_possible_callees_render_as_tree_table);
    RUN_TEST(tool_trace_path_possible_callees_follow_the_page);
    RUN_TEST(tool_trace_path_possible_callees_only_for_dispatching_calls);
    RUN_TEST(tool_trace_path_include_overrides_keeps_cursor_identity);
    RUN_TEST(tool_trace_path_possible_callees_yield_first_under_budget);
    RUN_TEST(tool_trace_pagination_exactly_once);
    RUN_TEST(tool_trace_paging_filters_before_window_and_hashes_effective_args);
    RUN_TEST(tool_trace_budget_never_slices_identifiers);
    RUN_TEST(tool_trace_cursor_survives_output_budget_increase);
    RUN_TEST(tool_trace_budget_drops_huge_optional_args_before_graph_row);
    RUN_TEST(tool_trace_reports_engine_saturation_as_lower_bound);
    RUN_TEST(store_bfs_edge_data_is_skippable_and_bounded);
    RUN_TEST(tool_trace_call_path_prefers_definition);
    RUN_TEST(tool_trace_call_path_resolves_partial_qualified_name);
    RUN_TEST(tool_trace_call_path_resolves_cpp_scoped_name);
    RUN_TEST(tool_get_code_snippet_path_input_points_to_file_outline);
    RUN_TEST(tool_trace_call_path_qn_fallback_frees_name_miss);
    RUN_TEST(trace_evidence_strategy_class_vocabulary_is_closed);
    RUN_TEST(tool_trace_path_unreadable_confidence_reports_not_recorded);
    RUN_TEST(tool_trace_path_evidence_is_opt_in_and_class_mapped);
    RUN_TEST(tool_trace_path_evidence_class_of_indexed_calls);
    RUN_TEST(tool_trace_path_reads_only_relevant_unresolved_evidence);
    RUN_TEST(tool_trace_path_truncated_evidence_is_conservative);
    RUN_TEST(tool_trace_path_marks_unresolved_call_totals_unknown);
    RUN_TEST(tool_trace_path_outbound_requires_project_symbol);
    RUN_TEST(tool_index_unresolved_calls_make_trace_totals_unknown);
    RUN_TEST(tool_trace_path_edge_details_use_canonical_predecessor);
    RUN_TEST(tool_trace_path_evidence_columns_align_across_optional_modes);
    RUN_TEST(tool_trace_path_evidence_columns_match_header_issue1542);
    RUN_TEST(tool_trace_call_path_depth_clamped);
    RUN_TEST(tool_trace_call_path_distinct_defs_not_over_unioned);
    RUN_TEST(tool_trace_call_path_header_declaration_unions_with_impl);
    RUN_TEST(tool_delete_project_not_found);
    RUN_TEST(tool_delete_project_waits_for_no_other_writer);
    RUN_TEST(tool_index_repository_refuses_while_project_is_locked);
    RUN_TEST(tool_search_graph_accepts_project_name_alias_issue640);
    RUN_TEST(tool_project_path_resolves_owning_project_issue1690);
    RUN_TEST(tool_container_only_project_path_requires_host_path_issue822);
    RUN_TEST(tool_project_arg_resolves_unique_tail_issue1025);
    RUN_TEST(tool_project_arg_resolves_non_ascii_folder_issue1827);
    RUN_TEST(tool_index_repository_reuses_existing_project_for_root_issue2134);
    RUN_TEST(tool_index_repository_refuses_name_override_collision_issue1578);
    RUN_TEST(tool_index_repository_refuses_derived_collision_issue1578);
    RUN_TEST(tool_index_repository_missing_path);
    RUN_TEST(tool_get_code_snippet_missing_qn);
    RUN_TEST(tool_get_code_snippet_not_found);
    RUN_TEST(search_graph_oversized_name_pattern_is_tool_error);
    RUN_TEST(tool_outer_request_scope_preserves_predispatch_cancel);
    RUN_TEST(tool_index_repository_early_raw_cancel_survives_index_entry);
    RUN_TEST(tool_corrupt_store_is_reported_and_left_in_place);
    RUN_TEST(tool_index_repository_resolves_root_path_from_project_name_issue1211);
    RUN_TEST(tool_index_repository_unknown_project_name_still_requires_repo_path);
    RUN_TEST(tool_index_repository_dot_uses_absolute_project_key);
    RUN_TEST(snippet_exact_qn);
    RUN_TEST(snippet_qn_suffix);
    RUN_TEST(snippet_unique_short_name);
    RUN_TEST(snippet_c_macro_namespace_c1);
    RUN_TEST(snippet_name_tier);
    RUN_TEST(snippet_ambiguous_short_name);
    RUN_TEST(snippet_not_found);
    RUN_TEST(snippet_fuzzy_suggestions);
    RUN_TEST(snippet_enriched_properties);
    RUN_TEST(snippet_fuzzy_last_segment);
    RUN_TEST(snippet_auto_resolve_default);
    RUN_TEST(snippet_auto_resolve_enabled);
    RUN_TEST(snippet_include_neighbors_default);
    RUN_TEST(snippet_include_neighbors_enabled);
    RUN_TEST(snippet_source_invalid_utf8);
    RUN_TEST(jsonrpc_parse_empty_string);
    RUN_TEST(jsonrpc_parse_missing_jsonrpc_field);
    RUN_TEST(jsonrpc_parse_missing_method);
    RUN_TEST(jsonrpc_parse_string_id);
    RUN_TEST(jsonrpc_parse_no_params);
    RUN_TEST(jsonrpc_parse_extra_whitespace);
    RUN_TEST(jsonrpc_parse_array_not_object);
    RUN_TEST(mcp_get_string_arg_empty_json);
    RUN_TEST(mcp_get_string_arg_empty_object);
    RUN_TEST(mcp_get_string_arg_nested_value);
    RUN_TEST(mcp_get_string_arg_int_value);
    RUN_TEST(mcp_get_int_arg_empty_json);
    RUN_TEST(mcp_get_int_arg_string_value);
    RUN_TEST(mcp_get_int_arg_bool_value);
    RUN_TEST(mcp_get_bool_arg_empty_json);
    RUN_TEST(mcp_get_bool_arg_int_value);
    RUN_TEST(mcp_get_tool_name_empty_json);
    RUN_TEST(mcp_get_tool_name_missing_name);
    RUN_TEST(mcp_get_arguments_empty_json);
    RUN_TEST(mcp_get_arguments_no_arguments_key);
    RUN_TEST(server_handle_invalid_json);
    RUN_TEST(server_handle_empty_object);
    RUN_TEST(server_handle_tools_call_missing_name);
    RUN_TEST(mcp_server_run_rapid_messages);
    RUN_TEST(mcp_server_run_content_length_framing);
    RUN_TEST(tool_bad_project_name_no_overflow_issue235);
    RUN_TEST(tool_bad_project_error_valid_json_issue235);
    RUN_TEST(tool_underscore_projects_visible_in_cache_scans);
    RUN_TEST(tool_reindex_reuses_underscore_root_owner);
    RUN_TEST(tool_resolve_store_by_internal_name_issue704);
    RUN_TEST(tool_list_projects_ignores_missed_shadow_issue1044);
    RUN_TEST(query_store_reopens_after_database_replacement);
    RUN_TEST(readonly_query_does_not_mutate_db);
    RUN_TEST(readonly_query_succeeds_in_readonly_folder);
    RUN_TEST(index_repository_over_budget_reports_named_reason);
    RUN_TEST(index_supervisor_gate_requires_marked_host_issue845);
    RUN_TEST(index_repository_async_and_status_without_background_jobs_issue2144);
    RUN_TEST(sequential_service_edge_props_are_valid_json_issue898);
    RUN_TEST(autoindex_skip_reports_numeric_limit_issue1466);
    RUN_TEST(autoindex_limit_guards_non_git_root_issue713);
    RUN_TEST(autoindex_limit_admits_non_git_root_under_limit_issue713);
    RUN_TEST(autoindex_limit_guards_git_root_issue713);
    RUN_TEST(mcp_auto_index_honors_workspace_boundary_issue403);
    RUN_TEST(mcp_connect_registers_indexed_root_with_watcher);
    RUN_TEST(mcp_ignore_worktrees_gates_linked_worktrees_only);
    RUN_TEST(index_background_refresh_keeps_headroom_first_index_does_not);
    RUN_TEST(mcp_path_within_root_rejects_escape);
    RUN_TEST(index_repository_refuses_overbroad_roots_by_default);
    RUN_TEST(index_repository_honors_allowed_root);
    RUN_TEST(index_repository_allowed_root_may_be_non_ascii_issue1165);
    RUN_TEST(bm25_finds_class_by_its_comment_issue518);
    RUN_TEST(bm25_finds_module_by_promoted_description_issue519);
    RUN_TEST(bm25_results_and_total_stay_consistent_issue518);
    RUN_TEST(bm25_identifier_match_outranks_prose_only_match_issue518);
    RUN_TEST(bm25_searches_legacy_four_column_fts_without_error_issue518);
    RUN_TEST(index_repository_schema_documents_async_polling_issue2144);
    RUN_TEST(tool_search_graph_limit_above_ceiling_is_capped);
    RUN_TEST(tool_trace_cursor_truncated_after_leg_is_rejected);
    RUN_TEST(tool_check_index_coverage_parse_gap_precedes_unresolved_calls);
    RUN_TEST(trace_path_data_flow_filters_by_parameter_name_issue3281);
}
