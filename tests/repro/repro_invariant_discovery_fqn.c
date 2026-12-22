/*
 * repro_invariant_discovery_fqn.c — Table-driven invariants for:
 *
 *   PART A — Discovery hygiene: every directory name in ALWAYS_SKIP_DIRS (and
 *   the most important FAST_SKIP_DIRS entries) is skipped.
 *
 *   PART B — FQN distinctness: files that differ in directory or stem never
 *   share a module QN.
 */

#include "test_framework.h"
#include "repro_harness.h"
#include <store/store.h>
#include <discover/discover.h>
#include "test_helpers.h"

#include <string.h>
#include <stdlib.h>
#include <stdio.h>

/* ── PART A — DISCOVERY HYGIENE ───────────────────────────────────────────
 *
 * Strategy: for each candidate directory name we create a fixture:
 *
 *   <tmpdir>/
 *     src/main.cpp              <- control — MUST be discovered
 *     <skip_dir>/stub.cpp       <- canary  — must NOT be discovered
 *
 * and call cbm_discover(). FULL mode (NULL opts) does not apply FAST_SKIP_DIRS,
 * which gives the widest surface. */

/* Helper: create fixture, run cbm_discover, check canary. */
/* Returns:  0  canary NOT discovered (correct — directory skipped)            */
/*          >0  canary WAS discovered (bug — directory NOT in skip-list)       */
/*          -1  setup error                                                     */
static int check_dir_skipped(const char *dir_name, cbm_index_mode_t mode) {
    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "%s/cbm_disc_XXXXXX", cbm_tmpdir());
    if (!cbm_mkdtemp(tmpdir)) {
        return -1;
    }

    /* Control source file — must survive discovery */
    char ctrl[512];
    snprintf(ctrl, sizeof(ctrl), "%s/src/main.cpp", tmpdir);
    if (th_write_file(ctrl, "int main() { return 0; }\n") != 0) {
        th_rmtree(tmpdir);
        return -1;
    }

    /* Canary file inside the candidate directory */
    char canary[512];
    snprintf(canary, sizeof(canary), "%s/%s/stub.cpp", tmpdir, dir_name);
    if (th_write_file(canary, "int x = 1;\n") != 0) {
        th_rmtree(tmpdir);
        return -1;
    }

    cbm_discover_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.mode = mode;

    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(tmpdir, (mode == CBM_MODE_FULL) ? NULL : &opts, &files, &count);
    if (rc != 0) {
        th_rmtree(tmpdir);
        return -1;
    }

    /* Build expected canary rel_path prefix: "<dir_name>/" */
    char prefix[256];
    snprintf(prefix, sizeof(prefix), "%s/", dir_name);
    size_t prefix_len = strlen(prefix);

    int canary_found = 0;
    for (int i = 0; i < count; i++) {
        if (strncmp(files[i].rel_path, prefix, prefix_len) == 0) {
            canary_found++;
        }
    }

    cbm_discover_free(files, count);
    th_rmtree(tmpdir);
    return canary_found; /* 0 = skipped (correct), >0 = indexed (bug) */
}

/* ── PART A TEST — ALWAYS_SKIP_DIRS comprehensive table ──────────────────── */

TEST(invariant_discovery_always_skip_dirs) {
    static const char *const cases[] = {
        /* VCS */
        ".git",
        ".hg",
        ".svn",
        ".worktrees",

        /* IDE */
        ".idea",
        ".vscode",
        ".claude",

        /* Python */
        ".venv",
        "venv",
        "__pycache__",
        ".mypy_cache",
        ".pytest_cache",
        ".cache",
        ".tox",
        ".nox",
        ".ruff_cache",
        ".eggs",
        ".env",
        /* "env" left this table on 2026-11-17 (maintainer decision): it is
         * skipped only as a Python virtual environment, pinned by
         * discover_env_skipped_only_as_virtualenv in tests/test_discover.c. */
        "htmlcov",
        "site-packages",

        /* JS/TS */
        "node_modules",
        ".npm",
        ".yarn",
        ".next",
        ".nuxt",
        ".svelte-kit",
        ".angular",
        ".turbo",
        ".parcel-cache",
        ".docusaurus",
        ".expo",
        "bower_components",
        "coverage",
        ".nyc_output",
        ".pnpm-store",

        /* Build artifacts */
        "target",
        "dist",
        "obj",
        "Pods",
        "temp",
        "tmp",
        ".terraform",
        ".serverless",
        "bazel-bin",
        "bazel-out",
        "bazel-testlogs",

        /* Language caches */
        ".cargo",
        ".stack-work",
        ".dart_tool",
        "zig-cache",
        "zig-out",
        ".metals",
        ".bloop",
        ".bsp",
        ".ccls-cache",
        ".clangd",
        "elm-stuff",
        "_opam",
        ".cpcache",
        ".shadow-cljs",

        /* Deploy */
        ".vercel",
        ".netlify",
        /* The canary is program source (stub.cpp), which deploy/ and deployed/
         * keep skipping; their configuration files are indexed
         * (discover_deploy_indexes_config_files_only). */
        "deploy",
        "deployed",

        /* Misc */
        ".tmp",
        "vendor",
        "vendored",
        ".qdrant_code_embeddings",

        ".claude-worktrees",
    };

    int n = (int)(sizeof(cases) / sizeof(cases[0]));
    int failures = 0;

    for (int i = 0; i < n; i++) {
        int result = check_dir_skipped(cases[i], CBM_MODE_FULL);

        if (result < 0) {
            printf("    SETUP-ERROR  %-32s (could not create fixture)\n", cases[i]);
            failures++;
            continue;
        }

        if (result > 0) {
            printf("    REGRESSION   %-32s canary indexed\n", cases[i]);
            failures++;
        }
    }

    ASSERT_EQ(failures, 0);

    PASS();
}

/* ── PART A TEST — FAST_SKIP_DIRS table (mode != CBM_MODE_FULL) ────────────
 *
 * FAST_SKIP_DIRS entries are only skipped when mode != CBM_MODE_FULL.
 * We test them in CBM_MODE_MODERATE.
 *
 * Also a sanity-check: the same entries are NOT skipped in FULL mode
 * (so the test shows they are mode-gated, not universally skipped).
 */
TEST(invariant_discovery_fast_skip_dirs) {
    struct {
        const char *name;
    } fast_cases[] = {
        {"generated"},  {"gen"},         {"fixtures"},      {"testdata"}, {"test_data"},
        {"__tests__"},  {"__mocks__"},   {"__snapshots__"}, {"docs"},     {"doc"},
        {"examples"},   {"assets"},      {"static"},        {"public"},   {"third_party"},
        {"thirdparty"}, {"migrations"},  {"build"}, /* build is in FAST_SKIP_DIRS, not ALWAYS */
        {"bin"},        {"out"},         {"tools"},         {"scripts"},  {"samples"},
        {"e2e"},        {"integration"}, {"hack"},          {"locale"},   {"locales"},
        {"i18n"},       {"l10n"},        {"media"},
    };

    int n = (int)(sizeof(fast_cases) / sizeof(fast_cases[0]));
    int failures = 0;

    for (int i = 0; i < n; i++) {
        /* MODERATE mode: directory should be skipped */
        int moderate = check_dir_skipped(fast_cases[i].name, CBM_MODE_MODERATE);
        if (moderate < 0) {
            printf("    SETUP-ERROR  %-32s moderate\n", fast_cases[i].name);
            failures++;
            continue;
        }
        if (moderate != 0) {
            printf("    REGRESSION   %-32s not skipped in MODERATE mode\n", fast_cases[i].name);
            failures++;
        }

        /* FULL mode: directory should NOT be skipped (mode-gated) */
        int full = check_dir_skipped(fast_cases[i].name, CBM_MODE_FULL);
        if (full < 0) {
            printf("    SETUP-ERROR  %-32s full\n", fast_cases[i].name);
            failures++;
            continue;
        }
        if (full == 0) {
            /* Unexpectedly skipped in FULL mode — it crept into ALWAYS_SKIP_DIRS. */
            printf("    UNEXPECTED   %-32s skipped in FULL mode (moved to ALWAYS list?)\n",
                   fast_cases[i].name);
            /* Not a hard failure — this is informational. */
        }
    }

    ASSERT_EQ(failures, 0);
    PASS();
}

/* ── PART A TEST — Control file must always survive ─────────────────────── */

TEST(invariant_discovery_control_always_found) {
    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "%s/cbm_ctrl_XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(tmpdir));

    ASSERT_EQ(0, th_write_file(TH_PATH(tmpdir, "src/main.cpp"), "int main() { return 0; }\n"));

    /* Throw in a few skip-dirs alongside to confirm they don't interfere */
    ASSERT_EQ(0, th_write_file(TH_PATH(tmpdir, "node_modules/a/b.js"), "module.exports = {};\n"));
    ASSERT_EQ(0, th_write_file(TH_PATH(tmpdir, ".git/config"), "[core]\n"));
    ASSERT_EQ(0, th_write_file(TH_PATH(tmpdir, "vendor/dep/lib.c"), "int x = 0;\n"));

    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(tmpdir, NULL, &files, &count);
    ASSERT_EQ(0, rc);

    bool main_found = false;
    for (int i = 0; i < count; i++) {
        if (strcmp(files[i].rel_path, "src/main.cpp") == 0) {
            main_found = true;
        }
    }
    cbm_discover_free(files, count);
    th_rmtree(tmpdir);

    /* Control: must always be found regardless of neighbouring skip-dirs. */
    ASSERT_TRUE(main_found);
    PASS();
}

/* ── Helper: count distinct qualified_names among nodes by name ─────────── */
/* Returns the number of DISTINCT qualified_name strings found. */
/* This catches the case where node_count > 1 but QNs collapsed to the same. */
static int count_distinct_qns(cbm_store_t *store, const char *project, const char *sym_name) {
    cbm_node_t *nodes = NULL;
    int node_count = 0;
    int rc = cbm_store_find_nodes_by_name(store, project, sym_name, &nodes, &node_count);
    if (rc != CBM_STORE_OK) {
        return -1;
    }

    /* Collect all qualified_names into a small stack-array and count uniques */
    /* Use a simple O(n^2) scan — n is tiny (2-3 nodes in fixture tests) */
    enum { MAX_QNS = 32 };
    const char *seen[MAX_QNS];
    int distinct = 0;

    for (int i = 0; i < node_count && distinct < MAX_QNS; i++) {
        const char *qn = nodes[i].qualified_name;
        if (!qn) {
            continue;
        }
        int dup = 0;
        for (int j = 0; j < distinct; j++) {
            if (strcmp(seen[j], qn) == 0) {
                dup = 1;
                break;
            }
        }
        if (!dup) {
            seen[distinct++] = qn;
        }
    }

    cbm_store_free_nodes(nodes, node_count);
    return distinct;
}

TEST(invariant_fqn_different_dirs_same_stem) {
    static const char util[] = "void util_init(void) {}\n"
                               "void util_free(void) {}\n";
    static const RFile files[] = {{"a/util.c", util}, {"b/util.c", util}};

    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, files, 2);
    ASSERT_NOT_NULL(store);
    int distinct = count_distinct_qns(store, lp.project, "util_init");
    rh_cleanup(&lp, store);
    ASSERT_EQ(distinct, 2);
    PASS();
}

TEST(invariant_fqn_underscore_is_part_of_the_stem) {
    static const RFile files[] = {
        {"mod.cpp", "void setup() {}\n"},
        {"mod_test.cpp", "void setup() {}\n"},
    };

    RProj lp;
    cbm_store_t *store = rh_index_files(&lp, files, 2);
    ASSERT_NOT_NULL(store);
    int distinct = count_distinct_qns(store, lp.project, "setup");
    rh_cleanup(&lp, store);
    ASSERT_EQ(distinct, 2);
    PASS();
}

SUITE(repro_invariant_discovery_fqn) {
    RUN_TEST(invariant_discovery_control_always_found);
    RUN_TEST(invariant_discovery_always_skip_dirs);
    RUN_TEST(invariant_discovery_fast_skip_dirs);
    RUN_TEST(invariant_fqn_different_dirs_same_stem);
    RUN_TEST(invariant_fqn_underscore_is_part_of_the_stem);
}
