/*
 * repro_issue557.c -- Regression case for bug #557: "cbm v0.8.1 silently deletes
 * project DBs on 'corrupt' detection -- data loss with no recovery".
 *
 * resolve_store() (src/mcp/mcp.c) opens the project DB and runs
 * cbm_store_check_integrity(), which returns false when the projects table holds
 * a root_path that is no path (e.g. "826"). It then unlinked the DB with no
 * rename and no backup, so any false-positive integrity signal lost the user's
 * index. Now EITHER the original DB file still exists, OR a backup exists at a
 * nearby path.
 *
 * TRIGGER, at the store API level: a DB with one projects row whose root_path is
 * "826", then cbm_mcp_handle_tool(srv, "search_graph", ...) on that project.
 */

#include <foundation/compat.h>
#include <foundation/compat_fs.h>
#include "test_framework.h"

#include <store/store.h>
#include <mcp/mcp.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* Project name used throughout: must pass cbm_validate_project_name().
 * Kept short and slug-safe so it is valid on every platform. */
#define REPRO557_PROJECT "cbm-repro557-test"

/* ── Helper: check whether a file exists ────────────────────────────── */

static int file_exists(const char *path) {
    struct stat st;
    return (stat(path, &st) == 0) ? 1 : 0;
}

/* Unique quarantine generations use:
 *
 *   <project>.db.corrupt.<16-hex-token>
 *
 * Only the main DB generation proves recoverability. SQLite sidecars and
 * reservation artifacts (for example, -wal, -shm, or .pending) must not make
 * the primary survival assertion pass on their own. */
static int is_hex_digit(char ch) {
    return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
}

static int is_unique_corrupt_main_name(const char *name) {
    char prefix[CBM_DIRENT_NAME_MAX];
    snprintf(prefix, sizeof(prefix), "%s.db.corrupt.", REPRO557_PROJECT);
    size_t prefix_len = strlen(prefix);
    if (strncmp(name, prefix, prefix_len) != 0) {
        return 0;
    }

    const char *token = name + prefix_len;
    if (strlen(token) != 16) {
        return 0;
    }
    for (size_t i = 0; i < 16; i++) {
        if (!is_hex_digit(token[i])) {
            return 0;
        }
    }
    return 1;
}

static int unique_corrupt_main_exists(const char *cache_dir) {
    cbm_dir_t *dir = cbm_opendir(cache_dir);
    if (!dir) {
        return 0;
    }

    int found = 0;
    cbm_dirent_t *entry;
    while ((entry = cbm_readdir(dir)) != NULL) {
        if (!is_unique_corrupt_main_name(entry->name)) {
            continue;
        }
        char path[800];
        snprintf(path, sizeof(path), "%s/%s", cache_dir, entry->name);
        if (file_exists(path)) {
            found = 1;
            break;
        }
    }
    cbm_closedir(dir);
    return found;
}

static int is_backup_artifact_name(const char *name) {
    char corrupt_prefix[CBM_DIRENT_NAME_MAX];
    char bak_prefix[CBM_DIRENT_NAME_MAX];
    snprintf(corrupt_prefix, sizeof(corrupt_prefix), "%s.db.corrupt", REPRO557_PROJECT);
    snprintf(bak_prefix, sizeof(bak_prefix), "%s.db.bak", REPRO557_PROJECT);

    size_t corrupt_len = strlen(corrupt_prefix);
    if (strncmp(name, corrupt_prefix, corrupt_len) == 0 &&
        (name[corrupt_len] == '\0' || name[corrupt_len] == '.' || name[corrupt_len] == '-')) {
        return 1;
    }

    size_t bak_len = strlen(bak_prefix);
    return strncmp(name, bak_prefix, bak_len) == 0 &&
           (name[bak_len] == '\0' || name[bak_len] == '.' || name[bak_len] == '-');
}

static void cleanup_backup_artifacts(const char *cache_dir) {
    cbm_dir_t *dir = cbm_opendir(cache_dir);
    if (!dir) {
        return;
    }

    cbm_dirent_t *entry;
    while ((entry = cbm_readdir(dir)) != NULL) {
        if (!is_backup_artifact_name(entry->name)) {
            continue;
        }
        char path[800];
        snprintf(path, sizeof(path), "%s/%s", cache_dir, entry->name);
        cbm_unlink(path);
    }
    cbm_closedir(dir);
}

/* ── Test ─────────────────────────────────────────────────────────────
 *
 * repro_issue557_corrupt_db_not_silently_deleted
 *
 * Precondition (must be GREEN to prove the setup is correct):
 *   The DB file exists at db_path after we create and populate it.
 *   If this fires RED, the temp dir or store creation failed -- not #557.
 *
 * The failing assertion (RED on buggy code):
 *   After resolve_store() detects bad_root_path and runs its cleanup path,
 *   EITHER the DB file still exists OR a backup file exists.
 *   On buggy code: neither exists -- ASSERT_TRUE fires.
 * ─────────────────────────────────────────────────────────────────── */

TEST(repro_issue557_corrupt_db_not_silently_deleted) {
    /* ── Step 1: redirect CBM_CACHE_DIR to a temp dir ─────────────────
     *
     * cbm_resolve_cache_dir() checks the CBM_CACHE_DIR env var first.
     * Pointing it at a fresh temp dir ensures:
     *   - the test DB is isolated from the user's real cache
     *   - we know the exact db_path before the MCP call
     *
     * The static buffer in cbm_resolve_cache_dir() is updated on the
     * next call because it re-reads CBM_CACHE_DIR each time.  We must
     * also call cbm_mkdir on the directory before opening the store.
     */
    char tmp_cache[512];
    snprintf(tmp_cache, sizeof(tmp_cache), "/tmp/cbm_repro557_XXXXXX");
    if (!cbm_mkdtemp(tmp_cache)) {
        /* mkdtemp failed -- cannot run the test */
        ASSERT_NOT_NULL(NULL); /* marks setup failure clearly */
    }

    /* Set the env var so all subsequent cbm_resolve_cache_dir() calls
     * return tmp_cache. */
    ASSERT_EQ(cbm_setenv("CBM_CACHE_DIR", tmp_cache, 1), 0);

    /* ── Step 2: build the DB path we will inspect ────────────────────
     *
     * project_db_path() in mcp.c computes:  <cache_dir>/<project>.db
     * Mirror the same formula here so db_path matches exactly.
     */
    char db_path[700];
    snprintf(db_path, sizeof(db_path), "%s/%s.db", tmp_cache, REPRO557_PROJECT);

    /* ── Step 3: create the DB via cbm_store_open_path() ──────────────
     *
     * cbm_store_open_path() calls store_open_internal() with
     * SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, then runs init_schema()
     * to create all tables including `projects`.  This gives us a
     * fully-structured DB at db_path.
     */
    cbm_store_t *setup_store = cbm_store_open_path(db_path);
    ASSERT_NOT_NULL(setup_store); /* precondition: store creation must work */

    /* ── Step 4: insert a project row with a bad root_path ────────────
     *
     * root_path = "826" is the exact numeric string from the binary
     * evidence in the issue report and confirmed by the integrity check
     * SQL in cbm_store_check_integrity():
     *
     *   SELECT root_path FROM projects
     *   WHERE root_path != ''
     *   AND NOT (substr(root_path,1,1) = '/'
     *     OR substr(...) BETWEEN 'A' AND 'Z'
     *     OR substr(...) BETWEEN 'a' AND 'z')
     *   LIMIT 1;
     *
     * '8' does not satisfy any of the three path-start conditions, so
     * the query returns the row and cbm_store_check_integrity() returns
     * false -- which is the exact trigger for the destroying path.
     *
     * cbm_store_upsert_project() is the store's own public API for
     * writing project rows (used by the pipeline on every full index).
     */
    int rc = cbm_store_upsert_project(setup_store, REPRO557_PROJECT, "826");
    ASSERT_EQ(rc, CBM_STORE_OK); /* precondition: row must be written */

    cbm_store_close(setup_store);
    setup_store = NULL;

    /* ── Step 5: verify the DB exists before triggering the MCP path ──
     *
     * This is the precondition that confirms setup succeeded.
     * If this fires RED, something in Steps 2-4 broke -- not #557.
     */
    ASSERT_TRUE(file_exists(db_path)); /* precondition: DB must exist now */

    /* ── Step 6: drive resolve_store() via cbm_mcp_handle_tool ────────
     *
     * search_graph is the lightest query tool that reaches resolve_store().
     * The tool handler calls resolve_store(srv, project) which:
     *   1. Calls cbm_store_open_path_query(path) -- opens read-write/no-create.
     *      The DB was created in step 3 so SQLITE_OPEN_READWRITE succeeds.
     *   2. Calls cbm_store_check_integrity() -- returns false (root_path="826").
     *   3. Closes the store and calls cbm_unlink(path) at mcp.c:803.
     *      Then cbm_unlink(wal_path) and cbm_unlink(shm_path).
     *   4. Returns NULL (resolve_store() returns NULL on corrupt detection).
     *
     * We do not assert anything about the search_graph response -- the
     * response is irrelevant (it will be an error about the project not
     * being found).  What matters is the side-effect on db_path.
     */
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_NOT_NULL(srv); /* precondition: server must initialise */

    char args[512];
    snprintf(args, sizeof(args),
             "{\"project\":\"%s\","
             "\"query\":\"Function\","
             "\"limit\":1}",
             REPRO557_PROJECT);

    char *resp = cbm_mcp_handle_tool(srv, "search_graph", args);
    /* Response may be NULL or an error string -- we do not assert on it.
     * The side-effect (unlink) is what we are testing. */
    if (resp) {
        free(resp);
    }
    cbm_mcp_server_free(srv);

    /* ── Step 7: PRIMARY ASSERTION -- the DB must survive ─────────────
     *
     * Correct behaviour: the DB is quarantined (renamed to a backup path)
     * rather than silently destroyed.  We accept either:
     *   (a) the original DB still exists at db_path (zero deletion), or
     *   (b) a backup file exists at a conventional backup path.
     *
     * Accepted backup forms from the suggested fix in #557:
     *   "<db_path>.corrupt.<16-hex-token>" -- unique quarantine generation
     *   "<db_path>.corrupt"                -- legacy plain rename
     *   "<db_path>.bak"                    -- simpler alternative
     *
     * WHY RED on buggy code:
     *   cbm_unlink(path) at mcp.c:803 removes the file.
     *   No rename to .corrupt or .bak is performed.
     *   db_still_exists == 0 and backup_exists == 0.
     *   ASSERT_TRUE(0) fires -- RED.
     */
    int db_still_exists = file_exists(db_path);

    char backup_corrupt[720], backup_bak[720];
    snprintf(backup_corrupt, sizeof(backup_corrupt), "%s.corrupt", db_path);
    snprintf(backup_bak, sizeof(backup_bak), "%s.bak", db_path);
    int backup_exists = unique_corrupt_main_exists(tmp_cache) || file_exists(backup_corrupt) ||
                        file_exists(backup_bak);

    /* Clean up temp dir (best effort -- before the assertion so the dir
     * is removed even when the assertion fails and longjmp unwinds). */
    cbm_unlink(db_path);
    char wal[730], shm[730];
    snprintf(wal, sizeof(wal), "%s-wal", db_path);
    snprintf(shm, sizeof(shm), "%s-shm", db_path);
    cbm_unlink(wal);
    cbm_unlink(shm);
    cleanup_backup_artifacts(tmp_cache);
    cbm_rmdir(tmp_cache);

    (void)cbm_unsetenv("CBM_CACHE_DIR");

    /*
     * THE KEY ASSERTION -- must be RED on unpatched code:
     *
     *   db_still_exists  -- 1 if the DB was preserved in-place (zero-delete fix)
     *   backup_exists    -- 1 if a main .corrupt generation or .bak rename exists
     *
     * On buggy code: both are 0 because cbm_unlink() ran with no backup.
     * On fixed code: at least one is 1.
     */
    ASSERT_TRUE(db_still_exists || backup_exists);

    PASS();
}

/* ── Suite ─────────────────────────────────────────────────────────── */
SUITE(repro_issue557) {
    RUN_TEST(repro_issue557_corrupt_db_not_silently_deleted);
}
