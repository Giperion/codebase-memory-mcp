/*
 * test_userconfig.c — Tests for user-defined extension→language mappings.
 *
 * Tests cbm_userconfig_load(), cbm_userconfig_lookup(), and the
 * cbm_set_user_lang_config() / cbm_language_for_extension() integration.
 */
#include "../src/foundation/compat.h"
#include "../src/foundation/compat_fs.h"
#include "../src/foundation/platform.h"
#include "test_framework.h"
#include "discover/discover.h"
#include "discover/userconfig.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── Helpers ─────────────────────────────────────────────────────── */

/* Write a JSON file to path. Returns 0 on success. */
static int write_json(const char *path, const char *json) {
    FILE *f = fopen(path, "w");
    if (!f) {
        return -1;
    }
    fputs(json, f);
    fclose(f);
    return 0;
}

/* ── Tests: project config ───────────────────────────────────────── */

TEST(userconfig_project_basic) {
    /* Write a .codebase-memory.json in a temp dir */
    char dir[256];
    snprintf(dir, sizeof(dir), "%s/uctest_proj_basic", cbm_tmpdir());
    cbm_mkdir_p(dir, 0755); /* from compat_fs.h via compat.h */

    char proj[512];
    snprintf(proj, sizeof(proj), "%s/.codebase-memory.json", dir);
    ASSERT_EQ(
        write_json(proj, "{\"extra_extensions\":{\".cin.h\":\"c++\",\".usf\":\"cpp\",\".h\":\"c\"}}"),
        0);

    cbm_userconfig_t *cfg = cbm_userconfig_load(dir);
    ASSERT_NOT_NULL(cfg);

    ASSERT_EQ(cbm_userconfig_lookup(cfg, ".cin.h"), CBM_LANG_CPP);
    ASSERT_EQ(cbm_userconfig_lookup(cfg, ".usf"), CBM_LANG_CPP);
    ASSERT_EQ(cbm_userconfig_lookup(cfg, ".h"), CBM_LANG_C);
    ASSERT_EQ(cbm_userconfig_lookup(cfg, ".rs"), CBM_LANG_COUNT); /* not in user config */

    cbm_userconfig_free(cfg);
    remove(proj);
    PASS();
}

/* Every language has its display name and a plain spelling; case is ignored. */
TEST(userconfig_language_spellings) {
    static const struct {
        const char *name;
        CBMLanguage expected;
    } names[] = {
        {"c", CBM_LANG_C},         {"C", CBM_LANG_C},         {"c++", CBM_LANG_CPP},
        {"Cpp", CBM_LANG_CPP},     {"C#", CBM_LANG_CSHARP},   {"csharp", CBM_LANG_CSHARP},
        {"CSharp", CBM_LANG_CSHARP}, {"rust", CBM_LANG_RUST}, {"RUST", CBM_LANG_RUST},
    };
    char dir[256];
    snprintf(dir, sizeof(dir), "%s/uctest_spellings", cbm_tmpdir());
    cbm_mkdir_p(dir, 0755);
    char proj[512];
    snprintf(proj, sizeof(proj), "%s/.codebase-memory.json", dir);
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        char json[128];
        snprintf(json, sizeof(json), "{\"extra_extensions\":{\".x\":\"%s\"}}", names[i].name);
        ASSERT_EQ(write_json(proj, json), 0);
        cbm_userconfig_t *cfg = cbm_userconfig_load(dir);
        ASSERT_NOT_NULL(cfg);
        CBMLanguage got = cbm_userconfig_lookup(cfg, ".x");
        cbm_userconfig_free(cfg);
        ASSERT_EQ(got, names[i].expected);
    }
    remove(proj);
    PASS();
}

/* ── Tests: global config ────────────────────────────────────────── */

TEST(userconfig_global_via_env) {
    /* Point the config dir to a temp dir through APPDATA. */
    char cfg_dir[256];
    snprintf(cfg_dir, sizeof(cfg_dir), "%s/uctest_global_appdata", cbm_tmpdir());

    char app_dir[512];
    snprintf(app_dir, sizeof(app_dir), "%s/codebase-memory-mcp", cfg_dir);
    cbm_mkdir_p(app_dir, 0755);

    char global_path[768];
    snprintf(global_path, sizeof(global_path), "%s/config.json", app_dir);
    ASSERT_EQ(
        write_json(global_path, "{\"extra_extensions\":{\".usf\":\"c++\"}}"),
        0);

    char old_appdata[512] = "";
    cbm_safe_getenv("APPDATA", old_appdata, sizeof(old_appdata), NULL);
    cbm_setenv("APPDATA", cfg_dir, 1);
    cbm_userconfig_t *cfg = cbm_userconfig_load(NULL); /* no project dir */
    if (old_appdata[0]) {
        cbm_setenv("APPDATA", old_appdata, 1);
    } else {
        cbm_unsetenv("APPDATA");
    }

    ASSERT_NOT_NULL(cfg);
    ASSERT_EQ(cbm_userconfig_lookup(cfg, ".usf"), CBM_LANG_CPP);

    cbm_userconfig_free(cfg);
    remove(global_path);
    PASS();
}

/* ── Tests: project wins over global ────────────────────────────── */

TEST(userconfig_project_wins_over_global) {
    /* Global says .xyz → c#; project says .xyz → rust; .only is global */
    char cfg_dir[256];
    snprintf(cfg_dir, sizeof(cfg_dir), "%s/uctest_priority_appdata", cbm_tmpdir());

    char app_dir[512];
    snprintf(app_dir, sizeof(app_dir), "%s/codebase-memory-mcp", cfg_dir);
    cbm_mkdir_p(app_dir, 0755);

    char global_path[768];
    snprintf(global_path, sizeof(global_path), "%s/config.json", app_dir);
    ASSERT_EQ(
        write_json(global_path, "{\"extra_extensions\":{\".xyz\":\"c#\",\".only\":\"c#\"}}"),
        0);

    char proj_dir[256];
    snprintf(proj_dir, sizeof(proj_dir), "%s/uctest_priority_proj", cbm_tmpdir());
    cbm_mkdir_p(proj_dir, 0755);

    char proj_path[512];
    snprintf(proj_path, sizeof(proj_path), "%s/.codebase-memory.json", proj_dir);
    ASSERT_EQ(
        write_json(proj_path, "{\"extra_extensions\":{\".xyz\":\"rust\"}}"),
        0);

    char old_appdata[512] = "";
    cbm_safe_getenv("APPDATA", old_appdata, sizeof(old_appdata), NULL);
    cbm_setenv("APPDATA", cfg_dir, 1);
    cbm_userconfig_t *cfg = cbm_userconfig_load(proj_dir);
    if (old_appdata[0]) {
        cbm_setenv("APPDATA", old_appdata, 1);
    } else {
        cbm_unsetenv("APPDATA");
    }

    ASSERT_NOT_NULL(cfg);
    /* Project definition (rust) must win */
    ASSERT_EQ(cbm_userconfig_lookup(cfg, ".xyz"), CBM_LANG_RUST);
    ASSERT_EQ(cbm_userconfig_lookup(cfg, ".only"), CBM_LANG_CSHARP);

    cbm_userconfig_free(cfg);
    remove(global_path);
    remove(proj_path);
    PASS();
}

/* ── Tests: unknown language values are skipped ──────────────────── */

TEST(userconfig_unknown_lang_skipped) {
    char dir[256];
    snprintf(dir, sizeof(dir), "%s/uctest_unknown_lang", cbm_tmpdir());
    cbm_mkdir_p(dir, 0755);

    char proj[512];
    snprintf(proj, sizeof(proj), "%s/.codebase-memory.json", dir);
    /* "klingon" is not a valid language; ".wasm" should be silently skipped */
    ASSERT_EQ(
        write_json(proj,
                   "{\"extra_extensions\":{\".wasm\":\"klingon\",\".py\":\"python\",\".usf\":\"c++\"}}"),
        0);

    cbm_userconfig_t *cfg = cbm_userconfig_load(dir);
    ASSERT_NOT_NULL(cfg);

    /* .wasm with unknown lang → not in config */
    ASSERT_EQ(cbm_userconfig_lookup(cfg, ".wasm"), CBM_LANG_COUNT);
    /* a language this index does not support is unknown, too */
    ASSERT_EQ(cbm_userconfig_lookup(cfg, ".py"), CBM_LANG_COUNT);
    /* .usf with valid lang → present */
    ASSERT_EQ(cbm_userconfig_lookup(cfg, ".usf"), CBM_LANG_CPP);

    cbm_userconfig_free(cfg);
    remove(proj);
    PASS();
}

/* ── Tests: missing files are silently ignored ───────────────────── */

TEST(userconfig_missing_files_ok) {
    /* Point to a non-existent repo dir */
    cbm_userconfig_t *cfg = cbm_userconfig_load("/tmp/__nonexistent_repo_12345__");
    ASSERT_NOT_NULL(cfg); /* must not return NULL — just empty */
    ASSERT_EQ(cfg->count, 0);
    cbm_userconfig_free(cfg);
    PASS();
}

/* ── Tests: integration with cbm_language_for_extension ─────────── */

TEST(userconfig_integration_override) {
    /* The process-global config overrides the built-in table, compound
     * extensions included (#258). */
    char dir[256];
    snprintf(dir, sizeof(dir), "%s/uctest_integ", cbm_tmpdir());
    cbm_mkdir_p(dir, 0755);

    char proj[512];
    snprintf(proj, sizeof(proj), "%s/.codebase-memory.json", dir);
    ASSERT_EQ(
        write_json(proj, "{\"extra_extensions\":{\".usf\":\"c++\",\".gen.h\":\"c\",\".inl\":\"c\"}}"),
        0);

    cbm_userconfig_t *cfg = cbm_userconfig_load(dir);
    ASSERT_NOT_NULL(cfg);

    ASSERT_EQ(cbm_language_for_extension(".usf"), CBM_LANG_COUNT);
    ASSERT_EQ(cbm_language_for_filename("a.gen.h"), CBM_LANG_CPP);

    cbm_set_user_lang_config(cfg);
    ASSERT_EQ(cbm_language_for_extension(".usf"), CBM_LANG_CPP);
    ASSERT_EQ(cbm_language_for_extension(".inl"), CBM_LANG_C); /* built in as C++ */
    ASSERT_EQ(cbm_language_for_filename("a.gen.h"), CBM_LANG_C);
    ASSERT_EQ(cbm_language_for_filename("a.b.gen.h"), CBM_LANG_C);
    ASSERT_EQ(cbm_language_for_filename("a.h"), CBM_LANG_CPP);
    /* Built-in extensions still work */
    ASSERT_EQ(cbm_language_for_extension(".rs"), CBM_LANG_RUST);

    /* Clean up global state */
    cbm_set_user_lang_config(NULL);
    cbm_userconfig_free(cfg);
    remove(proj);
    PASS();
}

/* ── Tests: free is NULL-safe ────────────────────────────────────── */

TEST(userconfig_free_null) {
    cbm_userconfig_free(NULL); /* must not crash */
    PASS();
}

/* ── Tests: what the loaded config was read from ────────────────── */

typedef struct {
    char dir[1024];
    char path[1280];
} source_fixture_t;

static bool source_fixture(source_fixture_t *f) {
    int n = snprintf(f->dir, sizeof(f->dir), "%s/uc_source_XXXXXX", cbm_tmpdir());
    if (n < 0 || (size_t)n >= sizeof(f->dir) || !cbm_mkdtemp(f->dir))
        return false;
    n = snprintf(f->path, sizeof(f->path), "%s/.codebase-memory.json", f->dir);
    return n > 0 && (size_t)n < sizeof(f->path);
}

static int source_write(const char *path, const char *bytes) {
    FILE *file = cbm_fopen(path, "wb");
    if (!file) return -1;
    size_t len = strlen(bytes);
    bool ok = fwrite(bytes, 1, len, file) == len;
    if (fclose(file) != 0) ok = false;
    return ok ? 0 : -1;
}

static void source_fixture_close(source_fixture_t *f) {
    (void)remove(f->path);
    (void)cbm_rmdir(f->path);
    (void)cbm_rmdir(f->dir);
}

/* The digest stands for the exact bytes that were read, so a changed, emptied,
 * malformed or missing file each gives another one. */
TEST(userconfig_source_digest_follows_the_file) {
    static const char *const contents[] = {
        NULL, /* no file */
        "",
        "{ incomplete",
        " {\"extra_extensions\":{\".snap\":\"c\"}} \n",
        " {\"extra_extensions\":{\".snap\":\"c++\"}} \n",
    };
    enum { COUNT = sizeof(contents) / sizeof(contents[0]) };
    static const CBMLanguage languages[COUNT] = {CBM_LANG_COUNT, CBM_LANG_COUNT, CBM_LANG_COUNT,
                                                 CBM_LANG_C, CBM_LANG_CPP};
    source_fixture_t f;
    ASSERT(source_fixture(&f));
    char digests[COUNT][CBM_SHA256_HEX_LEN + 1];
    bool stable = true;
    bool mapped = true;
    for (int i = 0; i < COUNT; i++) {
        ASSERT_TRUE(!contents[i] || source_write(f.path, contents[i]) == 0);
        cbm_userconfig_t *first = cbm_userconfig_load(f.dir);
        cbm_userconfig_t *second = cbm_userconfig_load(f.dir);
        ASSERT_NOT_NULL(first);
        ASSERT_NOT_NULL(second);
        stable = stable && strcmp(first->project_source_sha256, second->project_source_sha256) == 0;
        mapped = mapped && cbm_userconfig_lookup(first, ".snap") == languages[i];
        memcpy(digests[i], first->project_source_sha256, sizeof(digests[i]));
        cbm_userconfig_free(first);
        cbm_userconfig_free(second);
    }
    source_fixture_close(&f);
    ASSERT_TRUE(stable);
    ASSERT_TRUE(mapped);
    for (int i = 0; i < COUNT; i++) {
        ASSERT_EQ(strlen(digests[i]), CBM_SHA256_HEX_LEN);
        for (int j = 0; j < i; j++) {
            ASSERT_STR_NEQ(digests[i], digests[j]);
        }
    }
    PASS();
}

/* 64 KiB is read, one byte more is refused as a whole. */
TEST(userconfig_source_size_limit) {
    static const char head[] = "{\"extra_extensions\":{\".snap\":\"c\"}}";
    enum { LIMIT = 65536 };
    source_fixture_t f;
    ASSERT(source_fixture(&f));
    static char bytes[LIMIT + 2];
    memset(bytes, ' ', LIMIT + 1);
    memcpy(bytes, head, sizeof(head) - 1);
    ASSERT_EQ(source_write(f.path, bytes), 0);
    cbm_userconfig_t *oversized = cbm_userconfig_load(f.dir);
    bytes[LIMIT] = '\0';
    ASSERT_EQ(source_write(f.path, bytes), 0);
    cbm_userconfig_t *maximum = cbm_userconfig_load(f.dir);
    bool refused = oversized && cbm_userconfig_lookup(oversized, ".snap") == CBM_LANG_COUNT;
    bool accepted = maximum && cbm_userconfig_lookup(maximum, ".snap") == CBM_LANG_C;
    cbm_userconfig_free(oversized);
    cbm_userconfig_free(maximum);
    source_fixture_close(&f);
    ASSERT(refused);
    ASSERT(accepted);
    PASS();
}

/* ── Suite ──────────────────────────────────────────────────────── */

SUITE(userconfig) {
    RUN_TEST(userconfig_source_digest_follows_the_file);
    RUN_TEST(userconfig_source_size_limit);
    RUN_TEST(userconfig_project_basic);
    RUN_TEST(userconfig_language_spellings);
    RUN_TEST(userconfig_global_via_env);
    RUN_TEST(userconfig_project_wins_over_global);
    RUN_TEST(userconfig_unknown_lang_skipped);
    RUN_TEST(userconfig_missing_files_ok);
    RUN_TEST(userconfig_integration_override);
    RUN_TEST(userconfig_free_null);
}
