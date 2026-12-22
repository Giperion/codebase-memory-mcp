/*
 * test_discover.c — Tests for directory skip logic, suffix filters, and file walk.
 */
#include "test_framework.h"
#include "test_helpers.h"
#include "discover/discover.h"
#include "discover/userconfig.h"
#include "foundation/platform.h"

typedef struct {
    char *home;
    char *xdg_config_home;
} git_env_snapshot_t;

static git_env_snapshot_t save_git_env(void) {
    git_env_snapshot_t snapshot = {0};
    const char *home = getenv("HOME");
    const char *xdg = getenv("XDG_CONFIG_HOME");
    snapshot.home = home ? cbm_strdup(home) : NULL;
    snapshot.xdg_config_home = xdg ? cbm_strdup(xdg) : NULL;
    return snapshot;
}

static void restore_git_env(git_env_snapshot_t *snapshot) {
    if (snapshot->home) {
        cbm_setenv("HOME", snapshot->home, 1);
        free(snapshot->home);
    } else {
        cbm_unsetenv("HOME");
    }

    if (snapshot->xdg_config_home) {
        cbm_setenv("XDG_CONFIG_HOME", snapshot->xdg_config_home, 1);
        free(snapshot->xdg_config_home);
    } else {
        cbm_unsetenv("XDG_CONFIG_HOME");
    }
}

static bool discover_has_rel_path(const cbm_file_info_t *files, int count, const char *rel_path) {
    for (int i = 0; i < count; i++) {
        if (strcmp(files[i].rel_path, rel_path) == 0) {
            return true;
        }
    }
    return false;
}

/* ── Directory skip (always skipped) ───────────────────────────── */

TEST(skip_git) {
    ASSERT_TRUE(cbm_should_skip_dir(".git", CBM_MODE_FULL));
    PASS();
}
TEST(skip_node_modules) {
    ASSERT_TRUE(cbm_should_skip_dir("node_modules", CBM_MODE_FULL));
    PASS();
}
TEST(skip_pycache) {
    ASSERT_TRUE(cbm_should_skip_dir("__pycache__", CBM_MODE_FULL));
    PASS();
}
TEST(skip_venv) {
    ASSERT_TRUE(cbm_should_skip_dir("venv", CBM_MODE_FULL));
    PASS();
}
TEST(skip_dist) {
    ASSERT_TRUE(cbm_should_skip_dir("dist", CBM_MODE_FULL));
    PASS();
}
TEST(skip_target) {
    ASSERT_TRUE(cbm_should_skip_dir("target", CBM_MODE_FULL));
    PASS();
}
TEST(skip_vendor) {
    ASSERT_TRUE(cbm_should_skip_dir("vendor", CBM_MODE_FULL));
    PASS();
}
TEST(skip_vendored) {
    ASSERT_TRUE(cbm_should_skip_dir("vendored", CBM_MODE_FULL));
    PASS();
}
TEST(skip_terraform) {
    ASSERT_TRUE(cbm_should_skip_dir(".terraform", CBM_MODE_FULL));
    PASS();
}
TEST(skip_coverage) {
    ASSERT_TRUE(cbm_should_skip_dir("coverage", CBM_MODE_FULL));
    PASS();
}
TEST(skip_idea) {
    ASSERT_TRUE(cbm_should_skip_dir(".idea", CBM_MODE_FULL));
    PASS();
}
TEST(skip_claude) {
    ASSERT_TRUE(cbm_should_skip_dir(".claude", CBM_MODE_FULL));
    PASS();
}

/* Not skipped in full mode */
TEST(no_skip_src) {
    ASSERT_FALSE(cbm_should_skip_dir("src", CBM_MODE_FULL));
    PASS();
}
TEST(no_skip_lib) {
    ASSERT_FALSE(cbm_should_skip_dir("lib", CBM_MODE_FULL));
    PASS();
}
TEST(no_skip_docs_full) {
    ASSERT_FALSE(cbm_should_skip_dir("docs", CBM_MODE_FULL));
    PASS();
}
TEST(no_skip_test_full) {
    ASSERT_FALSE(cbm_should_skip_dir("__tests__", CBM_MODE_FULL));
    PASS();
}

/* Fast mode additional skips */
TEST(skip_fast_docs) {
    ASSERT_TRUE(cbm_should_skip_dir("docs", CBM_MODE_FAST));
    PASS();
}
TEST(skip_fast_examples) {
    ASSERT_TRUE(cbm_should_skip_dir("examples", CBM_MODE_FAST));
    PASS();
}
TEST(skip_fast_tests) {
    ASSERT_TRUE(cbm_should_skip_dir("__tests__", CBM_MODE_FAST));
    PASS();
}
TEST(skip_fast_fixtures) {
    ASSERT_TRUE(cbm_should_skip_dir("fixtures", CBM_MODE_FAST));
    PASS();
}
TEST(skip_fast_testdata) {
    ASSERT_TRUE(cbm_should_skip_dir("testdata", CBM_MODE_FAST));
    PASS();
}
TEST(skip_fast_generated) {
    ASSERT_TRUE(cbm_should_skip_dir("generated", CBM_MODE_FAST));
    PASS();
}
TEST(skip_fast_assets) {
    ASSERT_TRUE(cbm_should_skip_dir("assets", CBM_MODE_FAST));
    PASS();
}
TEST(skip_fast_3rdparty) {
    ASSERT_TRUE(cbm_should_skip_dir("third_party", CBM_MODE_FAST));
    PASS();
}
TEST(skip_fast_e2e) {
    ASSERT_TRUE(cbm_should_skip_dir("e2e", CBM_MODE_FAST));
    PASS();
}
TEST(no_skip_fast_external) {
    ASSERT_FALSE(cbm_should_skip_dir("external", CBM_MODE_FAST));
    ASSERT_FALSE(cbm_should_skip_dir("external", CBM_MODE_MODERATE));
    ASSERT_FALSE(cbm_should_skip_dir("shop-external-api", CBM_MODE_FAST));
    PASS();
}

/* ── Suffix filters ────────────────────────────────────────────── */

TEST(suffix_pyc) {
    ASSERT_TRUE(cbm_has_ignored_suffix("module.pyc", CBM_MODE_FULL));
    PASS();
}
TEST(suffix_o) {
    ASSERT_TRUE(cbm_has_ignored_suffix("main.o", CBM_MODE_FULL));
    PASS();
}
TEST(suffix_so) {
    ASSERT_TRUE(cbm_has_ignored_suffix("lib.so", CBM_MODE_FULL));
    PASS();
}
TEST(suffix_png) {
    ASSERT_TRUE(cbm_has_ignored_suffix("icon.png", CBM_MODE_FULL));
    PASS();
}
TEST(suffix_jpg) {
    ASSERT_TRUE(cbm_has_ignored_suffix("photo.jpg", CBM_MODE_FULL));
    PASS();
}
TEST(suffix_wasm) {
    ASSERT_TRUE(cbm_has_ignored_suffix("app.wasm", CBM_MODE_FULL));
    PASS();
}
TEST(suffix_db) {
    ASSERT_TRUE(cbm_has_ignored_suffix("data.db", CBM_MODE_FULL));
    PASS();
}
TEST(suffix_sqlite) {
    ASSERT_TRUE(cbm_has_ignored_suffix("store.sqlite3", CBM_MODE_FULL));
    PASS();
}
TEST(suffix_tmp) {
    ASSERT_TRUE(cbm_has_ignored_suffix("file.tmp", CBM_MODE_FULL));
    PASS();
}
TEST(suffix_tilde) {
    ASSERT_TRUE(cbm_has_ignored_suffix("file~", CBM_MODE_FULL));
    PASS();
}

/* Not ignored */
TEST(suffix_cs) {
    ASSERT_FALSE(cbm_has_ignored_suffix("App.cs", CBM_MODE_FULL));
    PASS();
}
TEST(suffix_rs) {
    ASSERT_FALSE(cbm_has_ignored_suffix("lib.rs", CBM_MODE_FAST));
    PASS();
}
TEST(suffix_c) {
    ASSERT_FALSE(cbm_has_ignored_suffix("lib.c", CBM_MODE_FULL));
    PASS();
}

/* Fast mode additional suffixes */
TEST(suffix_fast_zip) {
    ASSERT_TRUE(cbm_has_ignored_suffix("archive.zip", CBM_MODE_FAST));
    PASS();
}
TEST(suffix_fast_pdf) {
    ASSERT_TRUE(cbm_has_ignored_suffix("manual.pdf", CBM_MODE_FAST));
    PASS();
}
TEST(suffix_fast_mp3) {
    ASSERT_TRUE(cbm_has_ignored_suffix("sound.mp3", CBM_MODE_FAST));
    PASS();
}
TEST(suffix_fast_pem) {
    ASSERT_TRUE(cbm_has_ignored_suffix("cert.pem", CBM_MODE_FAST));
    PASS();
}

/* ── Filename skip (fast mode) ─────────────────────────────────── */

TEST(fn_skip_license) {
    ASSERT_TRUE(cbm_should_skip_filename("LICENSE", CBM_MODE_FAST));
    PASS();
}
TEST(fn_skip_changelog) {
    ASSERT_TRUE(cbm_should_skip_filename("CHANGELOG.md", CBM_MODE_FAST));
    PASS();
}
TEST(fn_skip_cargolock) {
    ASSERT_TRUE(cbm_should_skip_filename("Cargo.lock", CBM_MODE_FAST));
    PASS();
}

/* Not skipped in full mode */
TEST(fn_no_skip_license_full) {
    ASSERT_FALSE(cbm_should_skip_filename("LICENSE", CBM_MODE_FULL));
    PASS();
}

/* ── Fast mode patterns ────────────────────────────────────────── */

TEST(pattern_generated) {
    ASSERT_TRUE(cbm_matches_fast_pattern("Actor.generated.h", CBM_MODE_FAST));
    PASS();
}
TEST(pattern_mock) {
    ASSERT_TRUE(cbm_matches_fast_pattern("mock_service.cpp", CBM_MODE_FAST));
    PASS();
}
TEST(pattern_test_dot) {
    ASSERT_TRUE(cbm_matches_fast_pattern("App.test.cs", CBM_MODE_FAST));
    PASS();
}
TEST(pattern_spec) {
    ASSERT_TRUE(cbm_matches_fast_pattern("App.spec.cs", CBM_MODE_FAST));
    PASS();
}

/* Not matched in full mode */
TEST(pattern_generated_full) {
    ASSERT_FALSE(cbm_matches_fast_pattern("Actor.generated.h", CBM_MODE_FULL));
    PASS();
}

/* ── File discovery (integration) — cross-platform via test_helpers.h ── */

/* A custom CBM_CACHE_DIR may legitimately sit inside a repository — tests do it
 * routinely. Walking into it would pull every other project's graph database into
 * this project's file list, so the walk prunes it by absolute path. */
TEST(discover_prunes_the_cache_tree) {
    char *base = th_mktempdir("cbm_disc_cache");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, "src/main.cpp"), "int main_value;\n");
    /* Source-looking files inside the cache must not be discovered. */
    th_write_file(TH_PATH(base, "cache/other_project/leaked.cpp"), "int leaked_value;\n");

    const char *saved = getenv("CBM_CACHE_DIR");
    char *saved_copy = saved ? strdup(saved) : NULL;
    char cache_dir[1024];
    snprintf(cache_dir, sizeof(cache_dir), "%s/cache", base);
    cbm_setenv("CBM_CACHE_DIR", cache_dir, 1);

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(base, &opts, &files, &count);

    if (saved_copy) {
        cbm_setenv("CBM_CACHE_DIR", saved_copy, 1);
        free(saved_copy);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }

    ASSERT_EQ(rc, 0);
    for (int i = 0; i < count; i++) {
        ASSERT(strstr(files[i].rel_path, "leaked.cpp") == NULL);
    }
    ASSERT_EQ(count, 1); /* only src/main.cpp */
    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

TEST(discover_simple) {
    char *base = th_mktempdir("cbm_disc_simple");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, "src/main.cpp"), "int main_value;\n");
    th_write_file(TH_PATH(base, "src/app.cs"), "class Fixture {}\n");
    th_write_file(TH_PATH(base, "src/icon.png"), "binary\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 2); /* main.cpp + app.cs, not icon.png */

    bool found_cpp = false, found_cs = false;
    for (int i = 0; i < count; i++) {
        if (files[i].language == CBM_LANG_CPP)
            found_cpp = true;
        if (files[i].language == CBM_LANG_CSHARP)
            found_cs = true;
    }
    ASSERT_TRUE(found_cpp);
    ASSERT_TRUE(found_cs);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* A directory with more immediate subdirectories than the walk stack's
 * initial capacity must still be fully discovered — dotnet/runtime's
 * src/tests/JIT/Regression/JitBlue holds 855 sibling dirs and made the whole
 * pipeline hard-fail with files=0 (walk_push_subdir treated the fixed cap as
 * a hard error instead of growing). */
TEST(discover_wide_sibling_fanout_exceeds_initial_walk_stack) {
    char *base = th_mktempdir("cbm_disc_wide");
    ASSERT(base != NULL);

    enum { WIDE_SIBLINGS = 600 };
    for (int i = 0; i < WIDE_SIBLINGS; i++) {
        char rel[64];
        (void)snprintf(rel, sizeof(rel), "wide/d%03d/f.cs", i);
        th_write_file(TH_PATH(base, rel), "class X {}\n");
    }

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, WIDE_SIBLINGS);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

TEST(discover_bounded_count_is_allocation_free_and_limit_exact) {
    char *base = th_mktempdir("cbm_disc_bounded");
    ASSERT(base != NULL);
    th_write_file(TH_PATH(base, "src/first.c"), "int first;\n");
    th_write_file(TH_PATH(base, "src/second.cs"), "class Fixture {}\n");
    th_write_file(TH_PATH(base, "src/ignored.png"), "not source\n");

    cbm_discover_opts_t opts = {.mode = CBM_MODE_FULL};
    int limited_count = -1;
    cbm_discover_status_t limited =
        cbm_discover_count_bounded(base, &opts, 1, cbm_now_ms() + 2000, &limited_count);
    int exact_count = -1;
    cbm_discover_status_t exact =
        cbm_discover_count_bounded(base, &opts, 2, cbm_now_ms() + 2000, &exact_count);

    th_cleanup(base);
    ASSERT_EQ(limited, CBM_DISCOVER_LIMIT_EXCEEDED);
    ASSERT_EQ(limited_count, 1);
    ASSERT_EQ(exact, CBM_DISCOVER_OK);
    ASSERT_EQ(exact_count, 2);
    PASS();
}

TEST(discover_bounded_count_fails_closed_after_deadline) {
    char *base = th_mktempdir("cbm_disc_deadline");
    ASSERT(base != NULL);
    th_write_file(TH_PATH(base, "source.c"), "int source;\n");

    cbm_discover_opts_t opts = {.mode = CBM_MODE_FULL};
    int count = 99;
    cbm_discover_status_t status = cbm_discover_count_bounded(base, &opts, 100, 1, &count);

    th_cleanup(base);
    ASSERT_EQ(status, CBM_DISCOVER_ERROR);
    ASSERT_EQ(count, -1);
    PASS();
}

/* The bounded count must classify files exactly as full discovery does, also
 * where the language depends on the content (.inc), and the limit boundary stays
 * exact over that mix. */
TEST(discover_bounded_count_matches_content_probe) {
    char *base = th_mktempdir("cbm_disc_bounded_inc");
    ASSERT(base != NULL);
    th_write_file(TH_PATH(base, "keep.c"), "int keep;\n");
    th_write_file(TH_PATH(base, "gen/table.inc"), "static const int table[] = {1, 2};\n");
    th_write_file(TH_PATH(base, "recipes/base.inc"), "SUMMARY = \"recipe\"\n");
    th_write_file(TH_PATH(base, "notes"), "just some plain text\n");

    cbm_discover_opts_t opts = {.mode = CBM_MODE_FULL};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int full_rc = cbm_discover(base, &opts, &files, &count);
    bool has_table = discover_has_rel_path(files, count, "gen/table.inc");
    bool has_recipe = discover_has_rel_path(files, count, "recipes/base.inc");
    cbm_discover_free(files, count);

    int exact_count = -1;
    cbm_discover_status_t exact =
        cbm_discover_count_bounded(base, &opts, 2, cbm_now_ms() + 2000, &exact_count);
    int limited_count = -1;
    cbm_discover_status_t limited =
        cbm_discover_count_bounded(base, &opts, 1, cbm_now_ms() + 2000, &limited_count);

    th_cleanup(base);

    ASSERT_EQ(full_rc, 0);
    ASSERT_TRUE(has_table);
    ASSERT_FALSE(has_recipe);
    ASSERT_EQ(count, 2);
    ASSERT_EQ(exact, CBM_DISCOVER_OK);
    ASSERT_EQ(exact_count, 2);
    ASSERT_EQ(limited, CBM_DISCOVER_LIMIT_EXCEEDED);
    ASSERT_EQ(limited_count, 1);
    PASS();
}

TEST(discover_skips_git_dir) {
    char *base = th_mktempdir("cbm_disc_git");
    ASSERT(base != NULL);

    th_mkdir_p(TH_PATH(base, ".git"));
    th_write_file(TH_PATH(base, ".git/config"), "x\n");
    th_write_file(TH_PATH(base, "src/main.cpp"), "int main_value;\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

TEST(discover_with_gitignore) {
    char *base = th_mktempdir("cbm_disc_gi");
    ASSERT(base != NULL);

    th_mkdir_p(TH_PATH(base, ".git"));
    th_write_file(TH_PATH(base, ".gitignore"), "*.rs\n");
    th_write_file(TH_PATH(base, "src/main.cpp"), "int main_value;\n");
    th_write_file(TH_PATH(base, "src/debug.rs"), "error\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);
    ASSERT_EQ(files[0].language, CBM_LANG_CPP);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

TEST(discover_with_global_xdg_ignore) {
    git_env_snapshot_t env = save_git_env();
    char *tmp = th_mktempdir("cbm_disc_global_xdg");
    ASSERT(tmp != NULL);

    char base[512], repo[512], home[512], xdg[512], xdg_env[512];
    snprintf(base, sizeof(base), "%s", tmp);
    snprintf(repo, sizeof(repo), "%s/repo", base);
    snprintf(home, sizeof(home), "%s/home", base);
    snprintf(xdg, sizeof(xdg), "%s/xdg", base);
    snprintf(xdg_env, sizeof(xdg_env), "%s/", xdg);

    cbm_setenv("HOME", home, 1);
    cbm_setenv("XDG_CONFIG_HOME", xdg_env, 1);

    th_mkdir_p(TH_PATH(repo, ".git"));
    th_write_file(TH_PATH(repo, ".git/config"), "[core]\n");
    th_write_file(TH_PATH(xdg, "git/ignore"), "secret.cpp\nignored_dir/\n");
    th_write_file(TH_PATH(repo, "main.cpp"), "int main_value;\n");
    th_write_file(TH_PATH(repo, "secret.cpp"), "int secret_value;\n");
    th_write_file(TH_PATH(repo, "ignored_dir/thing.cpp"), "int ignored_value;\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(repo, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(discover_has_rel_path(files, count, "main.cpp"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "secret.cpp"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "ignored_dir/thing.cpp"));

    cbm_discover_free(files, count);
    restore_git_env(&env);
    th_cleanup(base);
    PASS();
}

TEST(discover_global_excludesfile_from_gitconfig_tilde) {
    git_env_snapshot_t env = save_git_env();
    char *tmp = th_mktempdir("cbm_disc_global_cfg");
    ASSERT(tmp != NULL);

    char base[512], repo[512], home[512];
    snprintf(base, sizeof(base), "%s", tmp);
    snprintf(repo, sizeof(repo), "%s/repo", base);
    snprintf(home, sizeof(home), "%s/home", base);

    cbm_setenv("HOME", home, 1);
    cbm_unsetenv("XDG_CONFIG_HOME");

    th_mkdir_p(TH_PATH(repo, ".git"));
    th_write_file(TH_PATH(repo, ".git/config"), "[core]\n");
    th_write_file(TH_PATH(home, ".gitconfig"), "[core]\n    excludesFile = ~/custom-ignore\n");
    th_write_file(TH_PATH(home, "custom-ignore"), "skip-me.cpp\n");
    th_write_file(TH_PATH(repo, "keep.cpp"), "int keep_value;\n");
    th_write_file(TH_PATH(repo, "skip-me.cpp"), "int skip_value;\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(repo, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(discover_has_rel_path(files, count, "keep.cpp"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "skip-me.cpp"));

    cbm_discover_free(files, count);
    restore_git_env(&env);
    th_cleanup(base);
    PASS();
}

TEST(discover_repo_local_excludesfile_is_ignored) {
    git_env_snapshot_t env = save_git_env();
    char *tmp = th_mktempdir("cbm_disc_repo_cfg_ignored");
    ASSERT(tmp != NULL);

    char base[512], repo[512], home[512], secret[512], config[1024];
    snprintf(base, sizeof(base), "%s", tmp);
    snprintf(repo, sizeof(repo), "%s/repo", base);
    snprintf(home, sizeof(home), "%s/home", base);
    snprintf(secret, sizeof(secret), "%s/secret-ignore", home);
    snprintf(config, sizeof(config), "[core]\n    excludesFile = %s\n", secret);

    cbm_setenv("HOME", home, 1);
    cbm_unsetenv("XDG_CONFIG_HOME");

    th_mkdir_p(TH_PATH(repo, ".git"));
    th_write_file(TH_PATH(repo, ".git/config"), config);
    th_write_file(secret, "skip-me.cpp\n");
    th_write_file(TH_PATH(repo, "keep.cpp"), "int keep_value;\n");
    th_write_file(TH_PATH(repo, "skip-me.cpp"), "int skip_value;\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(repo, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 2);
    ASSERT_TRUE(discover_has_rel_path(files, count, "keep.cpp"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "skip-me.cpp"));

    cbm_discover_free(files, count);
    restore_git_env(&env);
    th_cleanup(base);
    PASS();
}

TEST(discover_missing_global_excludes_is_noop) {
    git_env_snapshot_t env = save_git_env();
    char *tmp = th_mktempdir("cbm_disc_global_missing");
    ASSERT(tmp != NULL);

    char base[512], repo[512], home[512];
    snprintf(base, sizeof(base), "%s", tmp);
    snprintf(repo, sizeof(repo), "%s/repo", base);
    snprintf(home, sizeof(home), "%s/home", base);

    cbm_setenv("HOME", home, 1);
    cbm_unsetenv("XDG_CONFIG_HOME");

    th_mkdir_p(TH_PATH(repo, ".git"));
    th_write_file(TH_PATH(repo, ".git/config"), "[core]\n");
    th_write_file(TH_PATH(repo, "main.cpp"), "int main_value;\n");
    th_write_file(TH_PATH(repo, "would-be-global.cpp"), "int global_value;\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(repo, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 2);
    ASSERT_TRUE(discover_has_rel_path(files, count, "main.cpp"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "would-be-global.cpp"));

    cbm_discover_free(files, count);
    restore_git_env(&env);
    th_cleanup(base);
    PASS();
}

TEST(discover_cbmignore_negates_global_ignore) {
    git_env_snapshot_t env = save_git_env();
    char *tmp = th_mktempdir("cbm_disc_global_neg");
    ASSERT(tmp != NULL);

    char base[512], repo[512], home[512], xdg[512];
    snprintf(base, sizeof(base), "%s", tmp);
    snprintf(repo, sizeof(repo), "%s/repo", base);
    snprintf(home, sizeof(home), "%s/home", base);
    snprintf(xdg, sizeof(xdg), "%s/xdg", base);

    cbm_setenv("HOME", home, 1);
    cbm_setenv("XDG_CONFIG_HOME", xdg, 1);

    th_mkdir_p(TH_PATH(repo, ".git"));
    th_write_file(TH_PATH(repo, ".git/config"), "[core]\n");
    th_write_file(TH_PATH(xdg, "git/ignore"), "rescued.cpp\nblocked.cpp\n");
    th_write_file(TH_PATH(repo, ".cbmignore"), "!rescued.cpp\n");
    th_write_file(TH_PATH(repo, "main.cpp"), "int main_value;\n");
    th_write_file(TH_PATH(repo, "rescued.cpp"), "int rescued_value;\n");
    th_write_file(TH_PATH(repo, "blocked.cpp"), "int blocked_value;\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(repo, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 2);
    ASSERT_TRUE(discover_has_rel_path(files, count, "main.cpp"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "rescued.cpp"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "blocked.cpp"));

    cbm_discover_free(files, count);
    restore_git_env(&env);
    th_cleanup(base);
    PASS();
}

/* issue #234: a directory listed in the root .gitignore (e.g. "vendor/") must
 * be excluded from discovery even when untracked. */
TEST(discover_gitignore_dir_excluded_issue234) {
    char *base = th_mktempdir("cbm_disc_gi234");
    ASSERT(base != NULL);

    th_mkdir_p(TH_PATH(base, ".git"));
    th_write_file(TH_PATH(base, ".gitignore"), "vendor/\n");
    th_write_file(TH_PATH(base, "src/main.cpp"), "int appmain() { return 1; }\n");
    th_write_file(TH_PATH(base, "vendor/autoload.cpp"), "int autoload() { return 1; }\n");
    th_write_file(TH_PATH(base, "vendor/pkg/lib.cpp"), "int lib() { return 1; }\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    /* Nothing under vendor/ should be discovered. */
    for (int i = 0; i < count; i++) {
        ASSERT_TRUE(strstr(files[i].rel_path, "vendor") == NULL);
    }
    ASSERT_EQ(count, 1); /* only src/main.cpp */

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

static int disc_git(const char *dir, const char *args) {
    char cmd[1024];
    snprintf(cmd, sizeof(cmd),
             "git -C \"%s\" -c user.name=t -c user.email=t@t.io -c init.defaultBranch=master %s",
             dir, args);
    return system(cmd);
}

/* A .gitignore never hides a file git tracks: git applies ignore rules to
 * untracked paths only. cluster-api's nested `.gitignore` line `manager`,
 * meant for a built binary, hid its tracked config/manager/ kustomization.
 * Untracked ignored files stay out, also inside a directory that is entered
 * only for its tracked content. */
TEST(discover_gitignore_never_hides_tracked_files) {
    char *base = th_mktempdir("cbm_disc_tracked");
    ASSERT(base != NULL);
    if (disc_git(base, "init -q") != 0) {
        th_cleanup(base);
        FAIL("git init failed");
    }
    th_write_file(TH_PATH(base, ".gitignore"), "manager\n*.gen.cpp\n");
    th_write_file(TH_PATH(base, "main.cpp"), "int main_value;\n");
    th_write_file(TH_PATH(base, "config/manager/manager.cpp"), "int manager_value;\n");
    th_write_file(TH_PATH(base, "config/manager/scratch.cpp"), "int manager_value;\n");
    th_write_file(TH_PATH(base, "config/manager/sub/deep.cpp"), "int sub_value;\n");
    th_write_file(TH_PATH(base, "config/manager/tmp/build.cpp"), "int tmp_value;\n");
    th_write_file(TH_PATH(base, "api/types.gen.cpp"), "int api_value;\n");
    th_write_file(TH_PATH(base, "api/other.gen.cpp"), "int api_value;\n");
    int add_rc = disc_git(base, "add .gitignore main.cpp");
    int force_rc = disc_git(base, "add -f config/manager/manager.cpp config/manager/sub/deep.cpp "
                                  "api/types.gen.cpp");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(base, &opts, &files, &count);
    bool main_found = rc == 0 && discover_has_rel_path(files, count, "main.cpp");
    bool manager_found = rc == 0 && discover_has_rel_path(files, count, "config/manager/manager.cpp");
    bool deep_found = rc == 0 && discover_has_rel_path(files, count, "config/manager/sub/deep.cpp");
    bool gen_found = rc == 0 && discover_has_rel_path(files, count, "api/types.gen.cpp");
    bool scratch_found = rc == 0 && discover_has_rel_path(files, count, "config/manager/scratch.cpp");
    bool build_found = rc == 0 && discover_has_rel_path(files, count, "config/manager/tmp/build.cpp");
    bool other_found = rc == 0 && discover_has_rel_path(files, count, "api/other.gen.cpp");
    cbm_discover_free(files, count);
    th_cleanup(base);

    ASSERT_EQ(add_rc, 0);
    ASSERT_EQ(force_rc, 0);
    ASSERT_EQ(rc, 0);
    ASSERT_TRUE(main_found);
    /* Tracked: kept although .gitignore matches them or a directory above. */
    ASSERT_TRUE(manager_found);
    ASSERT_TRUE(deep_found);
    ASSERT_TRUE(gen_found);
    /* Untracked and ignored: still out, also below the entered directory. */
    ASSERT_FALSE(scratch_found);
    ASSERT_FALSE(build_found);
    ASSERT_FALSE(other_found);
    PASS();
}

TEST(discover_max_file_size) {
    char *base = th_mktempdir("cbm_disc_size");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, "small.cpp"), "small\n");
    /* Create a large file (> 1KB) */
    char bigpath[512];
    snprintf(bigpath, sizeof(bigpath), "%s/big.cpp", base);
    FILE *f = fopen(bigpath, "w");
    ASSERT(f != NULL);
    for (int i = 0; i < 200; i++) {
        fprintf(f, "// padding line %d to exceed 1KB\n", i);
    }
    fclose(f);

    cbm_discover_opts_t opts = {0};
    opts.max_file_size = 1024;
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

TEST(discover_null_path) {
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(NULL, NULL, &files, &count);
    ASSERT_EQ(rc, -1);
    PASS();
}

TEST(discover_nonexistent_path) {
    char *base = th_mktempdir("cbm_disc_noexist");
    char fake[512];
    snprintf(fake, sizeof(fake), "%s/nonexistent_12345", base ? base : "/tmp");
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(fake, NULL, &files, &count);
    ASSERT_EQ(rc, -1);
    th_cleanup(base);
    PASS();
}

TEST(discover_free_null) {
    cbm_discover_free(NULL, 0);
    PASS();
}

TEST(discover_skips_worktrees) {
    char *base = th_mktempdir("cbm_disc_wt");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, "src/main.cpp"), "int main_value;\n");
    th_write_file(TH_PATH(base, ".worktrees/feature/src/app.cpp"), "int app_value;\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);

    bool found_main = false;
    for (int i = 0; i < count; i++) {
        if (strstr(files[i].rel_path, "main.cpp"))
            found_main = true;
        ASSERT_NULL(strstr(files[i].rel_path, ".worktrees"));
    }
    ASSERT_TRUE(found_main);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

TEST(discover_cbmignore) {
    char *base = th_mktempdir("cbm_disc_cbmi");
    ASSERT(base != NULL);

    th_mkdir_p(TH_PATH(base, ".git"));
    th_write_file(TH_PATH(base, ".cbmignore"), "generated/\n*.pb.cpp\n");
    th_write_file(TH_PATH(base, "main.cpp"), "int main_value;\n");
    th_write_file(TH_PATH(base, "generated/types.cpp"), "int gen_value;\n");
    th_write_file(TH_PATH(base, "api.pb.cpp"), "int api_value;\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(strstr(files[0].rel_path, "main.cpp") != NULL);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

TEST(discover_cbmignore_stacks) {
    char *base = th_mktempdir("cbm_disc_stack");
    ASSERT(base != NULL);

    th_mkdir_p(TH_PATH(base, ".git"));
    th_write_file(TH_PATH(base, ".gitignore"), "*.rs\n");
    th_write_file(TH_PATH(base, ".cbmignore"), "docs/\n");
    th_write_file(TH_PATH(base, "main.cpp"), "int main_value;\n");
    th_write_file(TH_PATH(base, "docs/api.cpp"), "int docs_value;\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);

    bool found_docs = false;
    for (int i = 0; i < count; i++) {
        if (strstr(files[i].rel_path, "docs/"))
            found_docs = true;
    }
    ASSERT_FALSE(found_docs);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* A link inside the tree is never followed, on every walk alike, and the skip is
 * visible (#1815): a subtree dropped because it is a link must not look identical
 * to a complete index. A bounded count must skip it too, not abort (#1803). */
TEST(discover_link_is_skipped_and_reported) {
    char *base = th_mktempdir("cbm_disc_link");
    ASSERT(base != NULL);
    th_write_file(TH_PATH(base, "main.cpp"), "int main_value;\n");
    th_write_file(TH_PATH(base, "sub/helper.cpp"), "int helper_value;\n");
    ASSERT_EQ(th_make_junction(TH_PATH(base, "sub"), TH_PATH(base, "linkdir")), 0);

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    cbm_ignored_file_t *ignored = NULL;
    int ignored_count = 0;
    int ignored_total = 0;
    int rc = cbm_discover_ex2(base, &opts, &files, &count, NULL, NULL, &ignored, &ignored_count,
                              &ignored_total);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 2);
    ASSERT_TRUE(discover_has_rel_path(files, count, "main.cpp"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "sub/helper.cpp"));
    ASSERT_EQ(ignored_total, 1);
    ASSERT_EQ(ignored_count, 1);
    ASSERT_STR_EQ(ignored[0].rel_path, "linkdir");
    ASSERT_STR_EQ(ignored[0].reason, "symlink");
    cbm_discover_free(files, count);
    cbm_discover_free_ignored(ignored, ignored_count);

    int bounded = -1;
    ASSERT_EQ(cbm_discover_count_bounded(base, &opts, 50000, 0, &bounded), CBM_DISCOVER_OK);
    ASSERT_EQ(bounded, 2);
    ASSERT_EQ(th_rmtree(base), 0);
    PASS();
}

TEST(discover_new_ignore_patterns) {
    char *base = th_mktempdir("cbm_disc_newign");
    ASSERT(base != NULL);

    const char *dirs[] = {".next", ".terraform", "zig-cache", ".cargo", "elm-stuff", "bazel-out"};
    for (int i = 0; i < 6; i++) {
        char path[512];
        snprintf(path, sizeof(path), "%s/%s/file.cpp", base, dirs[i]);
        th_write_file(path, "int x_value;\n");
    }
    th_write_file(TH_PATH(base, "main.cpp"), "int main_value;\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(strstr(files[0].rel_path, "main.cpp") != NULL);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

TEST(discover_generic_dirs_full_mode) {
    char *base = th_mktempdir("cbm_disc_genfull");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, "bin/main.cpp"), "int bin_value;\n");
    th_write_file(TH_PATH(base, "build/main.cpp"), "int build_value;\n");
    th_write_file(TH_PATH(base, "out/main.cpp"), "int out_value;\n");

    cbm_discover_opts_t opts = {.mode = CBM_MODE_FULL};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 3);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

TEST(discover_generic_dirs_fast_mode) {
    char *base = th_mktempdir("cbm_disc_genfast");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, "bin/main.cpp"), "int bin_value;\n");
    th_write_file(TH_PATH(base, "build/main.cpp"), "int build_value;\n");
    th_write_file(TH_PATH(base, "out/main.cpp"), "int out_value;\n");

    cbm_discover_opts_t opts = {.mode = CBM_MODE_FAST};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 0);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

TEST(discover_deploy_excluded_full_mode) {
    char *base = th_mktempdir("cbm_disc_deploy");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, "src/main.cpp"), "int main_value;\n");
    th_write_file(TH_PATH(base, "deploy/main.cpp"), "int deploy_value;\n");
    th_write_file(TH_PATH(base, "deployed/main.cpp"), "int deployed_value;\n");

    cbm_discover_opts_t opts = {.mode = CBM_MODE_FULL};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

typedef struct {
    const char *path;
    const char *content;
    CBMLanguage language; /* the language discovery gives it; CBM_LANG_COUNT: not discovered */
} discover_case_t;

/* The language discovery gave rel_path, or CBM_LANG_COUNT when it is absent. */
static CBMLanguage discover_language_of(const cbm_file_info_t *files, int count,
                                        const char *rel_path) {
    for (int i = 0; i < count; i++) {
        if (strcmp(files[i].rel_path, rel_path) == 0) {
            return files[i].language;
        }
    }
    return CBM_LANG_COUNT;
}

/* Writes the cases under base, discovers in full mode and checks each case's
 * language (CBM_LANG_COUNT: not discovered). Returns the number of mismatches,
 * each printed, or -1 when discovery fails. */
static int discover_check_cases(const char *base, const discover_case_t *cases, size_t n) {
    for (size_t i = 0; i < n; i++) {
        th_write_file(TH_PATH(base, cases[i].path), cases[i].content);
    }
    cbm_discover_opts_t opts = {.mode = CBM_MODE_FULL};
    cbm_file_info_t *files = NULL;
    int count = 0;
    if (cbm_discover(base, &opts, &files, &count) != 0) {
        return -1;
    }
    int mismatches = 0;
    for (size_t i = 0; i < n; i++) {
        CBMLanguage got = discover_language_of(files, count, cases[i].path);
        if (got != cases[i].language) {
            fprintf(stderr, "  %s: language %d, expected %d\n", cases[i].path, (int)got,
                    (int)cases[i].language);
            mismatches++;
        }
    }
    cbm_discover_free(files, count);
    return mismatches;
}

/* A directory named env is skipped only when it is a Python virtual
 * environment: python -m venv writes pyvenv.cfg, virtualenv an activate
 * script in bin/ or Scripts/. Any other env directory, a
 * module or a folder of settings, is walked like any other. */
TEST(discover_env_skipped_only_as_virtualenv) {
    static const discover_case_t cases[] = {
        {"a/env/pyvenv.cfg", "home = /usr/bin\n", CBM_LANG_COUNT},
        {"a/env/lib/tool.cs", "class Tool {}\n", CBM_LANG_COUNT},
        {"b/env/bin/activate", "# This file must be used with source\n", CBM_LANG_COUNT},
        {"b/env/bin/tool.cs", "class Tool {}\n", CBM_LANG_COUNT},
        {"c/env/Scripts/activate", "# This file must be used with source\n", CBM_LANG_COUNT},
        {"c/env/Scripts/tool.cs", "class Tool {}\n", CBM_LANG_COUNT},
        /* conda writes conda-meta/history into every environment, and no
         * pyvenv.cfg or activate script into a named one */
        {"d/env/conda-meta/history", "==> 2026-11-18 <==\n", CBM_LANG_COUNT},
        {"d/env/lib/python3.12/os.cs", "class Os {}\n", CBM_LANG_COUNT},
        /* beside each virtual environment: walked */
        {"a/tool.cs", "class Tool {}\n", CBM_LANG_CSHARP},
        {"b/tool.cs", "class Tool {}\n", CBM_LANG_CSHARP},
        {"c/tool.cs", "class Tool {}\n", CBM_LANG_CSHARP},
        {"d/tool.cs", "class Tool {}\n", CBM_LANG_CSHARP},
        /* a marker is its exact stored name: one that differs in letter case
         * makes no virtual environment, on any platform */
        {"e/env/PYVENV.CFG", "home = /usr/bin\n", CBM_LANG_COUNT},
        {"e/env/e.cs", "class X {}\n", CBM_LANG_CSHARP},
        {"f/env/scripts/activate", "# activate\n", CBM_LANG_COUNT},
        {"f/env/f.cs", "class X {}\n", CBM_LANG_CSHARP},
        {"g/env/bin/Activate", "# activate\n", CBM_LANG_COUNT},
        {"g/env/g.cs", "class X {}\n", CBM_LANG_CSHARP},
        {"h/env/Bin/activate", "# activate\n", CBM_LANG_COUNT},
        {"h/env/h.cs", "class X {}\n", CBM_LANG_CSHARP},
        {"pkg/util/env/env.cpp", "int env_value;\n", CBM_LANG_CPP},
        {"config/env/app.rs", "fn mode() {}\n", CBM_LANG_RUST},
        {"env/settings.cs", "class Settings {}\n", CBM_LANG_CSHARP},
        /* a marker name in a directory that is not env proves nothing */
        {"tools/bin/activate.cs", "class Activate {}\n", CBM_LANG_CSHARP},
    };
    char *base = th_mktempdir("cbm_disc_env_venv");
    ASSERT(base != NULL);
    int mismatches = discover_check_cases(base, cases, sizeof(cases) / sizeof(cases[0]));
    cbm_discover_opts_t opts = {.mode = CBM_MODE_FULL};
    cbm_file_info_t *files = NULL;
    int count = 0;
    char **excluded = NULL;
    int excluded_count = 0;
    int rc = cbm_discover_ex(base, &opts, &files, &count, &excluded, &excluded_count);
    int venvs_reported = 0;
    int env_excluded = 0;
    for (int i = 0; i < excluded_count; i++) {
        venvs_reported += strcmp(excluded[i], "a/env") == 0 || strcmp(excluded[i], "b/env") == 0 ||
                          strcmp(excluded[i], "c/env") == 0 || strcmp(excluded[i], "d/env") == 0;
        size_t len = strlen(excluded[i]);
        env_excluded +=
            len >= strlen("/env") && strcmp(excluded[i] + len - strlen("/env"), "/env") == 0;
    }
    cbm_discover_free(files, count);
    cbm_discover_free_excluded(excluded, excluded_count);
    th_cleanup(base);
    ASSERT_EQ(mismatches, 0);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(venvs_reported, 4); /* each virtual environment is an excluded subtree */
    ASSERT_EQ(env_excluded, 4);   /* and no other env directory is */
    PASS();
}

/* The virtual-environment test only looks at entries inside the repository: a
 * marker reached through a link proves nothing, as discovery never follows it. */
TEST(discover_env_venv_marker_through_link_not_followed) {
    /* th_mktempdir returns one static buffer: keep the first path. */
    char outside[256];
    const char *made = th_mktempdir("cbm_disc_env_outside");
    ASSERT(made != NULL);
    snprintf(outside, sizeof(outside), "%s", made);
    th_write_file(TH_PATH(outside, "bin/activate"), "# activate\n");
    char *base = th_mktempdir("cbm_disc_env_link");
    ASSERT(base != NULL);
    th_write_file(TH_PATH(base, "d/env/env.cpp"), "int d;\n");
    /* the same layout with the marker inside the repository is a venv */
    th_write_file(TH_PATH(base, "f/env/bin/activate"), "# activate\n");
    th_write_file(TH_PATH(base, "f/env/env.cpp"), "int f;\n");
    int linked = th_make_junction(TH_PATH(outside, "bin"), TH_PATH(base, "d/env/bin"));

    cbm_discover_opts_t opts = {.mode = CBM_MODE_FULL};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(base, &opts, &files, &count);
    bool has_d = rc == 0 && discover_has_rel_path(files, count, "d/env/env.cpp");
    bool has_f = rc == 0 && discover_has_rel_path(files, count, "f/env/env.cpp");
    cbm_discover_free(files, count);
    th_cleanup(base);
    th_cleanup(outside);

    ASSERT_EQ(linked, 0);
    ASSERT_EQ(rc, 0);
    ASSERT_TRUE(has_d);
    ASSERT_FALSE(has_f);
    PASS();
}

TEST(discover_cbmignore_no_git) {
    char *base = th_mktempdir("cbm_disc_nogit");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, ".cbmignore"), "scratch/\n");
    th_write_file(TH_PATH(base, "main.cpp"), "int main_value;\n");
    th_write_file(TH_PATH(base, "scratch/tmp.cpp"), "int scratch_value;\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(strstr(files[0].rel_path, "main.cpp") != NULL);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* ── .cbmignore negation vs built-in skip dirs (issue #500) ────── */

static bool discover_excluded_contains(char **excluded, int count, const char *rel_path) {
    for (int i = 0; i < count; i++) {
        if (strcmp(excluded[i], rel_path) == 0) {
            return true;
        }
    }
    return false;
}

/* A "!obj/" negation in .cbmignore must un-skip the built-in ALWAYS_SKIP
 * "obj" dir so files inside it get discovered — and the un-skipped dir must
 * not be reported as an excluded subtree (#411 list stays coherent). */
TEST(discover_cbmignore_negates_always_skip_dir) {
    char *base = th_mktempdir("cbm_disc_cbmi_neg_obj");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, ".cbmignore"), "!obj/\n");
    th_write_file(TH_PATH(base, "main.cpp"), "int main_value;\n");
    th_write_file(TH_PATH(base, "obj/generated.cpp"), "int obj_value;\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    char **excluded = NULL;
    int excluded_count = 0;

    int rc = cbm_discover_ex(base, &opts, &files, &count, &excluded, &excluded_count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 2);
    ASSERT_TRUE(discover_has_rel_path(files, count, "main.cpp"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "obj/generated.cpp"));
    ASSERT_FALSE(discover_excluded_contains(excluded, excluded_count, "obj"));

    cbm_discover_free_excluded(excluded, excluded_count);
    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* An anchored negation ("!src/target/") un-skips only that nested dir; other
 * dirs with the same basename stay built-in-skipped. */
TEST(discover_cbmignore_negates_only_nested_skip_dir) {
    char *base = th_mktempdir("cbm_disc_cbmi_neg_nested");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, ".cbmignore"), "!src/target/\n");
    th_write_file(TH_PATH(base, "src/main.cpp"), "int src_value;\n");
    th_write_file(TH_PATH(base, "src/target/lib.cpp"), "int target_value;\n");
    th_write_file(TH_PATH(base, "other/target/lib.cpp"), "int other_value;\n");
    th_write_file(TH_PATH(base, "target/root.cpp"), "int root_value;\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 2);
    ASSERT_TRUE(discover_has_rel_path(files, count, "src/main.cpp"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "src/target/lib.cpp"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "other/target/lib.cpp"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "target/root.cpp"));

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* Negation also un-skips FAST-mode skip dirs ("docs" is in FAST_SKIP_DIRS). */
TEST(discover_cbmignore_negates_fast_skip_dir) {
    char *base = th_mktempdir("cbm_disc_cbmi_neg_fast");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, ".cbmignore"), "!docs/\n");
    th_write_file(TH_PATH(base, "main.cpp"), "int main_value;\n");
    th_write_file(TH_PATH(base, "docs/guide.cpp"), "int docs_value;\n");

    cbm_discover_opts_t opts = {.mode = CBM_MODE_FAST};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 2);
    ASSERT_TRUE(discover_has_rel_path(files, count, "main.cpp"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "docs/guide.cpp"));

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* Last-match-wins ordering: "obj/" then "!obj/" un-skips; "!obj/" then
 * "obj/" re-ignores, so the built-in skip stands. */
TEST(discover_cbmignore_negation_last_match_wins) {
    char *base = th_mktempdir("cbm_disc_cbmi_order1");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, ".cbmignore"), "obj/\n!obj/\n");
    th_write_file(TH_PATH(base, "main.cpp"), "int main_value;\n");
    th_write_file(TH_PATH(base, "obj/generated.cpp"), "int obj_value;\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 2);
    ASSERT_TRUE(discover_has_rel_path(files, count, "obj/generated.cpp"));

    cbm_discover_free(files, count);
    th_cleanup(base);

    base = th_mktempdir("cbm_disc_cbmi_order2");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, ".cbmignore"), "!obj/\nobj/\n");
    th_write_file(TH_PATH(base, "main.cpp"), "int main_value;\n");
    th_write_file(TH_PATH(base, "obj/generated.cpp"), "int obj_value;\n");

    files = NULL;
    count = 0;

    rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(discover_has_rel_path(files, count, "main.cpp"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "obj/generated.cpp"));

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* Safety-core policy (#489, #802): .git, node_modules, and the
 * worktree-internal dirs can never be un-skipped, even by an explicit
 * .cbmignore negation. Green by construction; guards the policy. */
TEST(discover_cbmignore_negation_cannot_unskip_safety_core) {
    char *base = th_mktempdir("cbm_disc_cbmi_safety");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, ".cbmignore"),
                  "!.git/\n!node_modules/\n!.worktrees/\n!.claude-worktrees/\n");
    th_write_file(TH_PATH(base, "main.cpp"), "int main_value;\n");
    th_write_file(TH_PATH(base, ".git/hooks/hook.cpp"), "int hooks_value;\n");
    th_write_file(TH_PATH(base, "node_modules/pkg/index.cs"), "class Fixture {}\n");
    th_write_file(TH_PATH(base, ".worktrees/wt/dup.cpp"), "int dup_value;\n");
    th_write_file(TH_PATH(base, ".claude-worktrees/wt/dup.cpp"), "int dup_value;\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;

    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(discover_has_rel_path(files, count, "main.cpp"));
    ASSERT_FALSE(discover_has_rel_path(files, count, ".git/hooks/hook.cpp"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "node_modules/pkg/index.cs"));
    ASSERT_FALSE(discover_has_rel_path(files, count, ".worktrees/wt/dup.cpp"));
    ASSERT_FALSE(discover_has_rel_path(files, count, ".claude-worktrees/wt/dup.cpp"));

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* ── .git/info/exclude tests (issue #489) ─────────────────────── */

/* Per-clone excludes written to .git/info/exclude (not committed) must be
 * honored the same as .gitignore.  Without this, repos that keep worktrees
 * under a path excluded only via info/exclude hit OOM during indexing. */
TEST(discover_git_info_exclude) {
    char *base = th_mktempdir("cbm_disc_exc");
    ASSERT(base != NULL);

    th_mkdir_p(TH_PATH(base, ".git/info"));
    th_write_file(TH_PATH(base, ".git/info/exclude"), "worktrees/\n");
    th_write_file(TH_PATH(base, "src/main.cpp"), "int main_value;\n");
    th_write_file(TH_PATH(base, "worktrees/feature/app.cpp"), "int app_value;\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(strstr(files[0].rel_path, "main.cpp") != NULL);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

TEST(discover_git_info_exclude_stacks_with_gitignore) {
    char *base = th_mktempdir("cbm_disc_exc_stack");
    ASSERT(base != NULL);

    th_mkdir_p(TH_PATH(base, ".git/info"));
    th_write_file(TH_PATH(base, ".gitignore"), "*.rs\n");
    th_write_file(TH_PATH(base, ".git/info/exclude"), "scratch/\n");
    th_write_file(TH_PATH(base, "main.cpp"), "int main_value;\n");
    th_write_file(TH_PATH(base, "debug.rs"), "log\n");
    th_write_file(TH_PATH(base, "scratch/tmp.cpp"), "int scratch_value;\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);

    bool found_log = false;
    bool found_scratch = false;
    for (int i = 0; i < count; i++) {
        if (strstr(files[i].rel_path, ".rs"))
            found_log = true;
        if (strstr(files[i].rel_path, "scratch"))
            found_scratch = true;
    }
    ASSERT_FALSE(found_log);
    ASSERT_FALSE(found_scratch);
    ASSERT_TRUE(strstr(files[0].rel_path, "main.cpp") != NULL);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* ── Linked-worktree ignore tests ──────────────────────────────── */

/* In a linked worktree, <repo>/.git is a regular file ("gitdir: <path>"), not a
 * directory, and info/exclude + config live in the shared common dir named by
 * <gitdir>/commondir. The discover step must follow the gitlink so per-clone
 * excludes are honored exactly as in an ordinary checkout. Regression for the
 * worktree gap left by issue #489 (which only handled .git as a directory). */
TEST(discover_worktree_info_exclude) {
    char *base = th_mktempdir("cbm_disc_wt_exc");
    ASSERT(base != NULL);

    /* Worktree gitlink -> per-worktree gitdir (relative to the worktree root). */
    th_write_file(TH_PATH(base, ".git"), "gitdir: maingit/worktrees/wt\n");
    /* Per-worktree gitdir points back to the shared common dir via commondir. */
    th_mkdir_p(TH_PATH(base, "maingit/worktrees/wt"));
    th_write_file(TH_PATH(base, "maingit/worktrees/wt/commondir"), "../..\n");
    /* Shared exclude lives in the common dir, not the per-worktree gitdir. */
    th_mkdir_p(TH_PATH(base, "maingit/info"));
    th_write_file(TH_PATH(base, "maingit/info/exclude"), "build/\n");

    th_write_file(TH_PATH(base, "src/main.cpp"), "int main_value;\n");
    th_write_file(TH_PATH(base, "build/gen.cpp"), "int build_value;\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(strstr(files[0].rel_path, "main.cpp") != NULL);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* Committed .gitignore must still apply in a worktree even when commondir is
 * absent (older gitdir layouts): the gitlink resolver falls back to the gitdir
 * itself, and the root .gitignore is loaded unconditionally (issue #510). */
TEST(discover_worktree_committed_gitignore) {
    char *base = th_mktempdir("cbm_disc_wt_gi");
    ASSERT(base != NULL);

    th_write_file(TH_PATH(base, ".git"), "gitdir: maingit/worktrees/wt\n");
    th_mkdir_p(TH_PATH(base, "maingit/worktrees/wt"));
    th_write_file(TH_PATH(base, ".gitignore"), "build/\n");

    th_write_file(TH_PATH(base, "src/main.cpp"), "int main_value;\n");
    th_write_file(TH_PATH(base, "build/gen.cpp"), "int build_value;\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(strstr(files[0].rel_path, "main.cpp") != NULL);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* ── Enclosing-repo .gitignore tests (issue #510, second half) ──── */

/* repo_path itself has no .git (indexing a git-less subfolder of a larger
 * repo). The enclosing repo's root .gitignore must still be honored, exactly
 * as `git status`/`git check-ignore` run from that subfolder would. Before
 * this fix, resolve_git_common_dir() only ever stat'd repo_path/.git
 * directly and gave up, so the enclosing repo's rules were silently never
 * consulted. */
TEST(discover_enclosing_repo_gitignore_issue510) {
    char *base = th_mktempdir("cbm_disc_enc_gi");
    ASSERT(base != NULL);

    th_mkdir_p(TH_PATH(base, ".git"));
    th_write_file(TH_PATH(base, ".gitignore"), "secret.cs\n");
    th_write_file(TH_PATH(base, "pkg/secret.cs"), "class Fixture {}\n");
    th_write_file(TH_PATH(base, "pkg/keep.cs"), "class Fixture {}\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(TH_PATH(base, "pkg"), &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(strstr(files[0].rel_path, "keep.cs") != NULL);
    ASSERT_FALSE(discover_has_rel_path(files, count, "secret.cs"));

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* The enclosing repo's <common>/info/exclude (per-clone, uncommitted) must
 * be honored the same way once the enclosing root is found, exactly as it
 * already is for a repo_path that carries its own .git (issue #489). */
TEST(discover_enclosing_repo_info_exclude) {
    char *base = th_mktempdir("cbm_disc_enc_exc");
    ASSERT(base != NULL);

    th_mkdir_p(TH_PATH(base, ".git/info"));
    th_write_file(TH_PATH(base, ".git/info/exclude"), "scratch/\n");
    th_write_file(TH_PATH(base, "pkg/main.cs"), "class Fixture {}\n");
    th_write_file(TH_PATH(base, "pkg/scratch/tmp.cs"), "class Fixture {}\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(TH_PATH(base, "pkg"), &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(strstr(files[0].rel_path, "main.cs") != NULL);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* Precedence: the indexed directory's own .gitignore is more specific than
 * the enclosing repo's root .gitignore and must still win on conflict,
 * matching git's shallow-to-deep rule (a later, deeper pattern overrides an
 * earlier, shallower one). Without this, folding the enclosing root in
 * ahead of repo_path's own .gitignore in the wrong order would let a root
 * pattern silently re-ignore a file the subfolder's own .gitignore
 * un-ignores. */
TEST(discover_enclosing_repo_gitignore_local_overrides) {
    char *base = th_mktempdir("cbm_disc_enc_gi_ovr");
    ASSERT(base != NULL);

    th_mkdir_p(TH_PATH(base, ".git"));
    th_write_file(TH_PATH(base, ".gitignore"), "*.cs\n");
    th_write_file(TH_PATH(base, "pkg/.gitignore"), "!keep.cs\n");
    th_write_file(TH_PATH(base, "pkg/keep.cs"), "class Fixture {}\n");
    th_write_file(TH_PATH(base, "pkg/drop.cs"), "class Fixture {}\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(TH_PATH(base, "pkg"), &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(strstr(files[0].rel_path, "keep.cs") != NULL);
    ASSERT_FALSE(discover_has_rel_path(files, count, "drop.cs"));

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* An enclosing repo's patterns are ANCHORED to the enclosing repo's own root,
 * never to the indexed subfolder. Folding them into the subfolder's matcher
 * re-anchors every rooted pattern one or more levels too deep, in both
 * directions. The four tests below pin the four cases; each expectation was
 * taken from `git check-ignore` run inside the subfolder on an identical
 * fixture, so they encode git's behaviour, not ours.
 *
 * Direction 1 — silent index loss, the worst failure mode for discovery:
 * `/secret.cs` at the enclosing root means "secret.cs in the ROOT", so git
 * indexes pkg/secret.cs. Re-anchored onto pkg it becomes "secret.cs in pkg"
 * and the file vanishes from the index with no diagnostic. */
TEST(discover_enclosing_rooted_pattern_not_reanchored) {
    char *base = th_mktempdir("cbm_disc_enc_anchor");
    ASSERT(base != NULL);

    th_mkdir_p(TH_PATH(base, ".git"));
    th_write_file(TH_PATH(base, ".gitignore"), "/secret.cs\n");
    th_write_file(TH_PATH(base, "pkg/secret.cs"), "class Fixture {}\n");
    th_write_file(TH_PATH(base, "pkg/keep.cs"), "class Fixture {}\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(TH_PATH(base, "pkg"), &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    /* git check-ignore inside pkg: both files INDEXED. */
    ASSERT_EQ(count, 2);
    ASSERT_TRUE(discover_has_rel_path(files, count, "secret.cs"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "keep.cs"));

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* Direction 2 — the mirror: a pattern the enclosing repo anchors THROUGH the
 * indexed subfolder ("pkg/scratch/") no longer matches once rel_path is
 * relative to pkg, so a directory git excludes gets walked and indexed. */
TEST(discover_enclosing_info_exclude_rooted_subpath) {
    char *base = th_mktempdir("cbm_disc_enc_exc_sub");
    ASSERT(base != NULL);

    th_mkdir_p(TH_PATH(base, ".git/info"));
    th_write_file(TH_PATH(base, ".git/info/exclude"), "pkg/scratch/\n");
    th_write_file(TH_PATH(base, "pkg/main.cs"), "class Fixture {}\n");
    th_write_file(TH_PATH(base, "pkg/scratch/tmp.cs"), "class Fixture {}\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(TH_PATH(base, "pkg"), &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    /* git check-ignore inside pkg: scratch/tmp.cs IGNORED, main.cs indexed. */
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(discover_has_rel_path(files, count, "main.cs"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "scratch/tmp.cs"));

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* git consults the .gitignore of EVERY directory between the enclosing root
 * and the indexed one, not just the root's. Here only <root>/a/.gitignore has
 * an opinion, and it is rooted at a/ — so it needs both the intermediate file
 * to be loaded at all and its patterns to be matched relative to a/. */
TEST(discover_enclosing_intermediate_gitignore) {
    char *base = th_mktempdir("cbm_disc_enc_mid");
    ASSERT(base != NULL);

    th_mkdir_p(TH_PATH(base, ".git"));
    th_write_file(TH_PATH(base, "a/.gitignore"), "/b/drop.cs\n");
    th_write_file(TH_PATH(base, "a/b/drop.cs"), "class Fixture {}\n");
    th_write_file(TH_PATH(base, "a/b/keep.cs"), "class Fixture {}\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(TH_PATH(base, "a/b"), &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    /* git check-ignore inside a/b: drop.cs IGNORED, keep.cs indexed. */
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(discover_has_rel_path(files, count, "keep.cs"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "drop.cs"));

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* Precedence among ancestors: the deeper .gitignore wins over the shallower
 * one, negations included. <root>/.gitignore ignores every *.cs;
 * <root>/a/.gitignore re-includes b/keep.cs. Merging both into one matcher
 * would decide this by file order instead of by depth. */
TEST(discover_enclosing_deeper_ancestor_negation_wins) {
    char *base = th_mktempdir("cbm_disc_enc_neg");
    ASSERT(base != NULL);

    th_mkdir_p(TH_PATH(base, ".git"));
    th_write_file(TH_PATH(base, ".gitignore"), "*.cs\n");
    th_write_file(TH_PATH(base, "a/.gitignore"), "!/b/keep.cs\n");
    th_write_file(TH_PATH(base, "a/b/drop.cs"), "class Fixture {}\n");
    th_write_file(TH_PATH(base, "a/b/keep.cs"), "class Fixture {}\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(TH_PATH(base, "a/b"), &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    /* git check-ignore inside a/b: drop.cs IGNORED, keep.cs indexed. */
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(discover_has_rel_path(files, count, "keep.cs"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "drop.cs"));

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* ── Nested .gitignore tests (issue #178) ──────────────────────── */

TEST(discover_nested_gitignore) {
    char *base = th_mktempdir("cbm_disc_ngi");
    ASSERT(base != NULL);

    th_mkdir_p(TH_PATH(base, ".git"));
    th_write_file(TH_PATH(base, "main.cpp"), "int main_value;\n");
    th_write_file(TH_PATH(base, "webapp/.gitignore"), "generated/\n");
    th_write_file(TH_PATH(base, "webapp/src/routes.cs"), "class Fixture {}\n");
    th_write_file(TH_PATH(base, "webapp/generated/types.cs"), "class Fixture {}\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);

    bool found_generated = false;
    bool found_routes = false;
    for (int i = 0; i < count; i++) {
        if (strstr(files[i].rel_path, "generated"))
            found_generated = true;
        if (strstr(files[i].rel_path, "routes.cs"))
            found_routes = true;
    }
    ASSERT_FALSE(found_generated);
    ASSERT_TRUE(found_routes);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

TEST(discover_nested_gitignore_stacks_with_root) {
    char *base = th_mktempdir("cbm_disc_ngi_stack");
    ASSERT(base != NULL);

    th_mkdir_p(TH_PATH(base, ".git"));
    th_write_file(TH_PATH(base, ".gitignore"), "*.rs\n");
    th_write_file(TH_PATH(base, "webapp/.gitignore"), ".output/\n");
    th_write_file(TH_PATH(base, "main.cpp"), "int main_value;\n");
    th_write_file(TH_PATH(base, "error.rs"), "error log\n");
    th_write_file(TH_PATH(base, "webapp/src/app.cs"), "class Fixture {}\n");
    th_write_file(TH_PATH(base, "webapp/.output/data.cs"), "class Fixture {}\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);

    bool found_log = false;
    bool found_output = false;
    bool found_main = false;
    bool found_app = false;
    for (int i = 0; i < count; i++) {
        if (strstr(files[i].rel_path, ".rs"))
            found_log = true;
        if (strstr(files[i].rel_path, ".output"))
            found_output = true;
        if (strstr(files[i].rel_path, "main.cpp"))
            found_main = true;
        if (strstr(files[i].rel_path, "app.cs"))
            found_app = true;
    }
    ASSERT_FALSE(found_log);
    ASSERT_FALSE(found_output);
    ASSERT_TRUE(found_main);
    ASSERT_TRUE(found_app);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* A repository may have one nested .gitignore per package. Ownership is
 * cumulative across the walk, not bounded by the traversal depth, so more than
 * 64 sibling matchers must remain valid for both full discovery and the
 * allocation-free bounded count. */
TEST(discover_many_nested_gitignores_do_not_exhaust_matcher_ownership) {
    enum { PACKAGE_COUNT = 65 };
    char *base = th_mktempdir("cbm_disc_many_ngi");
    ASSERT(base != NULL);

    bool fixture_ready = true;
    for (int i = 0; i < PACKAGE_COUNT; i++) {
        char ignore_path[1024];
        char source_path[1024];
        int ignore_written =
            snprintf(ignore_path, sizeof(ignore_path), "%s/package-%02d/.gitignore", base, i);
        int source_written =
            snprintf(source_path, sizeof(source_path), "%s/package-%02d/source.cpp", base, i);
        fixture_ready = fixture_ready && ignore_written > 0 &&
                        (size_t)ignore_written < sizeof(ignore_path) && source_written > 0 &&
                        (size_t)source_written < sizeof(source_path) &&
                        th_write_file(ignore_path, "ignored.tmp\n") == 0 &&
                        th_write_file(source_path, "int fixture_value;\n") == 0;
    }

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int discover_rc = fixture_ready ? cbm_discover(base, &opts, &files, &count) : -1;
    int bounded_count = -1;
    cbm_discover_status_t bounded_status =
        fixture_ready
            ? cbm_discover_count_bounded(base, &opts, PACKAGE_COUNT + 1, 0, &bounded_count)
            : CBM_DISCOVER_ERROR;

    cbm_discover_free(files, count);
    th_cleanup(base);

    ASSERT_TRUE(fixture_ready);
    ASSERT_EQ(discover_rc, 0);
    ASSERT_EQ(count, PACKAGE_COUNT);
    ASSERT_EQ(bounded_status, CBM_DISCOVER_OK);
    ASSERT_EQ(bounded_count, PACKAGE_COUNT);
    PASS();
}

/* ── Nested .gitignore BELOW another .gitignore (issue #1973) ─────── */

/* Laravel layout: storage/.gitignore exists (here: EMPTY) and
 * storage/dump/.gitignore contains "*". git ignores every file under
 * storage/dump/; the walk used to load only the SHALLOWEST nested .gitignore
 * on a path (try_load_nested_gitignore() bailed once a frame carried a
 * local matcher), so the deeper "*" was never consulted and thousands of
 * ignored JSON dumps were discovered — the #1973 OOM kill. The bounded count walks
 * the same frames and must agree. */
TEST(discover_nested_gitignore_below_ancestor_gitignore_issue1973) {
    enum { DUMP_FILES = 20 };
    char *base = th_mktempdir("cbm_disc_ngi_1973");
    ASSERT(base != NULL);

    th_mkdir_p(TH_PATH(base, ".git"));
    th_write_file(TH_PATH(base, ".gitignore"), "node_modules/\n");
    th_write_file(TH_PATH(base, "storage/.gitignore"), "");
    th_write_file(TH_PATH(base, "storage/dump/.gitignore"), "*\n");
    th_write_file(TH_PATH(base, "app/x.cpp"), "int appFn() { return 1; }\n");
    th_write_file(TH_PATH(base, "storage/dump/nested/deep.cs"), "class Fixture {}\n");
    bool fixture_ready = true;
    for (int i = 0; i < DUMP_FILES; i++) {
        char rel[64];
        snprintf(rel, sizeof(rel), "storage/dump/%05d.cs", i);
        fixture_ready = fixture_ready &&
                        th_write_file(TH_PATH(base, rel), "class Fixture {}\n") == 0;
    }
    ASSERT_TRUE(fixture_ready);

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    for (int i = 0; i < count; i++) {
        ASSERT(strstr(files[i].rel_path, "storage/dump/") == NULL);
    }
    ASSERT_TRUE(discover_has_rel_path(files, count, "app/x.cpp"));
    ASSERT_EQ(count, 1);
    cbm_discover_free(files, count);

    int bounded_count = -1;
    cbm_discover_status_t bounded_status =
        cbm_discover_count_bounded(base, &opts, DUMP_FILES + 2, 0, &bounded_count);
    ASSERT_EQ(bounded_status, CBM_DISCOVER_OK);
    ASSERT_EQ(bounded_count, 1);

    th_cleanup(base);
    PASS();
}

/* Precedence between .gitignore files on one path is git's: patterns in a
 * deeper file override those in a shallower one, and every ancestor's
 * patterns still apply to the subtree. A negation in the deepest file
 * re-includes a file its ancestor ignores; siblings the deeper file does not
 * mention stay ignored; a root pattern still reaches two levels down. */
TEST(discover_nested_gitignore_negation_overrides_ancestor_pattern) {
    char *base = th_mktempdir("cbm_disc_ngi_neg");
    ASSERT(base != NULL);

    th_mkdir_p(TH_PATH(base, ".git"));
    th_write_file(TH_PATH(base, ".gitignore"), "*.rs\n");
    th_write_file(TH_PATH(base, "storage/.gitignore"), "*.cs\n");
    th_write_file(TH_PATH(base, "storage/dump/.gitignore"), "!keep.cs\n");
    th_write_file(TH_PATH(base, "app/x.cpp"), "int appFn() { return 1; }\n");
    th_write_file(TH_PATH(base, "storage/top.cs"), "class Fixture {}\n");
    th_write_file(TH_PATH(base, "storage/dump/keep.cs"), "class Fixture {}\n");
    th_write_file(TH_PATH(base, "storage/dump/drop.cs"), "class Fixture {}\n");
    th_write_file(TH_PATH(base, "storage/dump/run.rs"), "log line\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_TRUE(discover_has_rel_path(files, count, "app/x.cpp"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "storage/dump/keep.cs"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "storage/top.cs"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "storage/dump/drop.cs"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "storage/dump/run.rs"));
    ASSERT_EQ(count, 2);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* Three nesting levels: the deepest file wins for the paths it names, an
 * intermediate negation reaches through an EMPTY .gitignore below it, and the
 * root pattern still governs everything outside the re-included subtree. */
TEST(discover_nested_gitignore_three_levels_deeper_file_wins) {
    char *base = th_mktempdir("cbm_disc_ngi_3lvl");
    ASSERT(base != NULL);

    th_mkdir_p(TH_PATH(base, ".git"));
    th_write_file(TH_PATH(base, ".gitignore"), "*.cs\n");
    th_write_file(TH_PATH(base, "a/.gitignore"), "!*.cs\n");
    th_write_file(TH_PATH(base, "a/b/.gitignore"), "");
    th_write_file(TH_PATH(base, "a/b/c/.gitignore"), "drop.cs\n");
    th_write_file(TH_PATH(base, "main.cpp"), "class X {}\n");
    th_write_file(TH_PATH(base, "root.cs"), "class Fixture {}\n");
    th_write_file(TH_PATH(base, "a/x.cs"), "class Fixture {}\n");
    th_write_file(TH_PATH(base, "a/b/x.cs"), "class Fixture {}\n");
    th_write_file(TH_PATH(base, "a/b/c/keep.cs"), "class Fixture {}\n");
    th_write_file(TH_PATH(base, "a/b/c/drop.cs"), "class Fixture {}\n");

    cbm_discover_opts_t opts = {0};
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(base, &opts, &files, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_TRUE(discover_has_rel_path(files, count, "main.cpp"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "a/x.cs"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "a/b/x.cs"));
    ASSERT_TRUE(discover_has_rel_path(files, count, "a/b/c/keep.cs"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "root.cs"));
    ASSERT_FALSE(discover_has_rel_path(files, count, "a/b/c/drop.cs"));
    ASSERT_EQ(count, 4);

    cbm_discover_free(files, count);
    th_cleanup(base);
    PASS();
}

/* ── Suite ─────────────────────────────────────────────────────── */

SUITE(discover) {
    RUN_TEST(discover_prunes_the_cache_tree);
    /* Directory skip — always */
    RUN_TEST(skip_git);
    RUN_TEST(skip_node_modules);
    RUN_TEST(skip_pycache);
    RUN_TEST(skip_venv);
    RUN_TEST(skip_dist);
    RUN_TEST(skip_target);
    RUN_TEST(skip_vendor);
    RUN_TEST(skip_vendored);
    RUN_TEST(skip_terraform);
    RUN_TEST(skip_coverage);
    RUN_TEST(skip_idea);
    RUN_TEST(skip_claude);

    /* Not skipped */
    RUN_TEST(no_skip_src);
    RUN_TEST(no_skip_lib);
    RUN_TEST(no_skip_docs_full);
    RUN_TEST(no_skip_test_full);

    /* Fast mode directory skips */
    RUN_TEST(skip_fast_docs);
    RUN_TEST(skip_fast_examples);
    RUN_TEST(skip_fast_tests);
    RUN_TEST(skip_fast_fixtures);
    RUN_TEST(skip_fast_testdata);
    RUN_TEST(skip_fast_generated);
    RUN_TEST(skip_fast_assets);
    RUN_TEST(skip_fast_3rdparty);
    RUN_TEST(skip_fast_e2e);
    RUN_TEST(no_skip_fast_external);

    /* Suffix filters */
    RUN_TEST(suffix_pyc);
    RUN_TEST(suffix_o);
    RUN_TEST(suffix_so);
    RUN_TEST(suffix_png);
    RUN_TEST(suffix_jpg);
    RUN_TEST(suffix_wasm);
    RUN_TEST(suffix_db);
    RUN_TEST(suffix_sqlite);
    RUN_TEST(suffix_tmp);
    RUN_TEST(suffix_tilde);
    RUN_TEST(suffix_c);
    RUN_TEST(suffix_fast_zip);
    RUN_TEST(suffix_fast_pdf);
    RUN_TEST(suffix_fast_mp3);
    RUN_TEST(suffix_fast_pem);

    /* Filename skip */
    RUN_TEST(fn_skip_license);
    RUN_TEST(fn_skip_changelog);
    RUN_TEST(fn_no_skip_license_full);

    /* Fast mode patterns */
    RUN_TEST(pattern_mock);
    RUN_TEST(pattern_test_dot);
    RUN_TEST(pattern_spec);

    /* Shebang fallback for extensionless scripts (issue #1199) */

    /* .d: D source vs make/cargo dep-info */

    /* Integration tests (cross-platform) */
    RUN_TEST(discover_simple);
    RUN_TEST(discover_wide_sibling_fanout_exceeds_initial_walk_stack);
    RUN_TEST(discover_bounded_count_is_allocation_free_and_limit_exact);
    RUN_TEST(discover_bounded_count_fails_closed_after_deadline);
    RUN_TEST(discover_skips_git_dir);
    RUN_TEST(discover_with_gitignore);
    RUN_TEST(discover_with_global_xdg_ignore);
    RUN_TEST(discover_global_excludesfile_from_gitconfig_tilde);
    RUN_TEST(discover_repo_local_excludesfile_is_ignored);
    RUN_TEST(discover_missing_global_excludes_is_noop);
    RUN_TEST(discover_cbmignore_negates_global_ignore);
    RUN_TEST(discover_gitignore_dir_excluded_issue234);
    RUN_TEST(discover_gitignore_never_hides_tracked_files);
    RUN_TEST(discover_max_file_size);
    RUN_TEST(discover_null_path);
    RUN_TEST(discover_nonexistent_path);
    RUN_TEST(discover_free_null);

    /* Skipped directories and .cbmignore */
    RUN_TEST(discover_skips_worktrees);
    RUN_TEST(discover_cbmignore);
    RUN_TEST(discover_cbmignore_stacks);
    RUN_TEST(discover_new_ignore_patterns);
    RUN_TEST(discover_generic_dirs_full_mode);
    RUN_TEST(discover_generic_dirs_fast_mode);
    RUN_TEST(discover_deploy_excluded_full_mode);
    RUN_TEST(discover_env_skipped_only_as_virtualenv);
    RUN_TEST(discover_cbmignore_no_git);

    /* .cbmignore negation vs built-in skip dirs (issue #500) */
    RUN_TEST(discover_cbmignore_negates_always_skip_dir);
    RUN_TEST(discover_cbmignore_negates_only_nested_skip_dir);
    RUN_TEST(discover_cbmignore_negates_fast_skip_dir);
    RUN_TEST(discover_cbmignore_negation_last_match_wins);
    RUN_TEST(discover_cbmignore_negation_cannot_unskip_safety_core);

    /* .git/info/exclude support (issue #489) */
    RUN_TEST(discover_git_info_exclude);
    RUN_TEST(discover_git_info_exclude_stacks_with_gitignore);

    /* Linked-worktree ignore resolution (gitlink + commondir) */
    RUN_TEST(discover_worktree_info_exclude);
    RUN_TEST(discover_worktree_committed_gitignore);

    /* Enclosing-repo .gitignore resolution (issue #510, second half) */
    RUN_TEST(discover_enclosing_repo_gitignore_issue510);
    RUN_TEST(discover_enclosing_repo_info_exclude);
    RUN_TEST(discover_enclosing_repo_gitignore_local_overrides);
    RUN_TEST(discover_enclosing_rooted_pattern_not_reanchored);
    RUN_TEST(discover_enclosing_info_exclude_rooted_subpath);
    RUN_TEST(discover_enclosing_intermediate_gitignore);
    RUN_TEST(discover_enclosing_deeper_ancestor_negation_wins);

    /* Nested .gitignore tests (issue #178) */
    RUN_TEST(discover_nested_gitignore);
    RUN_TEST(discover_nested_gitignore_stacks_with_root);
    RUN_TEST(discover_many_nested_gitignores_do_not_exhaust_matcher_ownership);

    /* Nested .gitignore below another .gitignore (issue #1973) */
    RUN_TEST(discover_nested_gitignore_below_ancestor_gitignore_issue1973);
    RUN_TEST(discover_nested_gitignore_negation_overrides_ancestor_pattern);
    RUN_TEST(discover_nested_gitignore_three_levels_deeper_file_wins);

    /* A symlink must not abort a bounded count (auto-index admission, #1803) */
    RUN_TEST(suffix_cs);
    RUN_TEST(suffix_rs);
    RUN_TEST(fn_skip_cargolock);
    RUN_TEST(pattern_generated);
    RUN_TEST(pattern_generated_full);
    RUN_TEST(discover_bounded_count_matches_content_probe);
    RUN_TEST(discover_link_is_skipped_and_reported);
    RUN_TEST(discover_env_venv_marker_through_link_not_followed);
}
