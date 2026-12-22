/*
 * test_workspace.c — workspace boundary policy.
 *
 * The policy is a pure function over an already-canonicalized path, so most of
 * these are table tests. home_dir and cache_dir are injected.
 */
#include "../src/foundation/compat.h"
#include "test_framework.h"
#include "test_helpers.h"
#include "foundation/workspace.h"
#include "foundation/compat_fs.h"
#include "foundation/platform.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *HOME = "C:/Users/dev";
static const char *CACHE = "C:/Users/dev/.cache/codebase-memory-mcp";

TEST(ws_depth_counts_components_below_the_volume) {
    ASSERT_EQ(cbm_workspace_path_depth("C:/"), 0);
    ASSERT_EQ(cbm_workspace_path_depth("D:/repos"), 1);
    ASSERT_EQ(cbm_workspace_path_depth("D:/repos/"), 1);
    ASSERT_EQ(cbm_workspace_path_depth("D:\\repos\\app"), 2);
    ASSERT_EQ(cbm_workspace_path_depth("C:/Users//dev///x"), 3);
    /* A UNC share root is the share itself. */
    ASSERT_EQ(cbm_workspace_path_depth("//srv/share"), 0);
    ASSERT_EQ(cbm_workspace_path_depth("//srv/share/proj"), 1);
    PASS();
}

TEST(ws_volume_roots_are_absolutely_denied) {
    ASSERT_EQ(cbm_workspace_classify_root("C:/", HOME, CACHE), CBM_WS_DENY_ABSOLUTE);
    ASSERT_EQ(cbm_workspace_classify_root("C:\\", HOME, CACHE), CBM_WS_DENY_ABSOLUTE);
    ASSERT_EQ(cbm_workspace_classify_root("//srv/share", HOME, CACHE), CBM_WS_DENY_ABSOLUTE);
    PASS();
}

/* A relative or empty path is not a usable root and must not fall through as
 * allowed just because no rule matched it. */
TEST(ws_non_absolute_paths_are_denied) {
    ASSERT_EQ(cbm_workspace_classify_root("", HOME, CACHE), CBM_WS_DENY_ABSOLUTE);
    ASSERT_EQ(cbm_workspace_classify_root("relative/path", HOME, CACHE), CBM_WS_DENY_ABSOLUTE);
    /* No drive: which volume it means depends on the current directory. */
    ASSERT_EQ(cbm_workspace_classify_root("/repos/app", HOME, CACHE), CBM_WS_DENY_ABSOLUTE);
    ASSERT_EQ(cbm_workspace_classify_root(NULL, HOME, CACHE), CBM_WS_DENY_ABSOLUTE);
    PASS();
}

/* A directory directly below a drive or share is an ordinary workspace. */
TEST(ws_legitimate_shallow_roots_are_allowed) {
    ASSERT_EQ(cbm_workspace_classify_root("D:/repos", HOME, CACHE), CBM_WS_ALLOW);
    ASSERT_EQ(cbm_workspace_classify_root("//srv/share/proj", HOME, CACHE), CBM_WS_ALLOW);
    ASSERT_EQ(cbm_workspace_classify_root("C:/Users/dev/dev/app", HOME, CACHE), CBM_WS_ALLOW);
    PASS();
}

TEST(ws_home_itself_is_sensitive_but_subdirs_are_fine) {
    ASSERT_EQ(cbm_workspace_classify_root("C:/Users/dev", HOME, CACHE), CBM_WS_DENY_SENSITIVE);
    ASSERT_EQ(cbm_workspace_classify_root("C:/Users/dev/", HOME, CACHE), CBM_WS_DENY_SENSITIVE);
    ASSERT_EQ(cbm_workspace_classify_root("C:/Users/dev/projects", HOME, CACHE), CBM_WS_ALLOW);
    /* A sibling that merely shares a prefix is not the home directory. */
    ASSERT_EQ(cbm_workspace_classify_root("C:/Users/developer", HOME, CACHE), CBM_WS_ALLOW);
    PASS();
}

/* The enumeration bypass: a credential directory passes every breadth rule, so
 * it has to be named. Matched on any component, so subdirectories go too. */
TEST(ws_credential_directories_are_sensitive_at_any_depth) {
    ASSERT_EQ(cbm_workspace_classify_root("C:/Users/dev/.ssh", HOME, CACHE), CBM_WS_DENY_SENSITIVE);
    ASSERT_EQ(cbm_workspace_classify_root("C:/Users/dev/.ssh/keys", HOME, CACHE),
              CBM_WS_DENY_SENSITIVE);
    ASSERT_EQ(cbm_workspace_classify_root("C:/Users/dev/.aws", HOME, CACHE), CBM_WS_DENY_SENSITIVE);
    ASSERT_EQ(cbm_workspace_classify_root("C:/Users/dev/.gnupg", HOME, CACHE), CBM_WS_DENY_SENSITIVE);
    ASSERT_EQ(cbm_workspace_classify_root("C:/Users/dev/.kube", HOME, CACHE), CBM_WS_DENY_SENSITIVE);
    ASSERT_EQ(cbm_workspace_classify_root("C:/Users/dev/Library/Keychains", HOME, CACHE),
              CBM_WS_DENY_SENSITIVE);
    /* ... on any drive, in any case. */
    ASSERT_EQ(cbm_workspace_classify_root("D:/backup/.SSH", HOME, CACHE), CBM_WS_DENY_SENSITIVE);
    /* A name that merely contains a listed one is a different directory. */
    ASSERT_EQ(cbm_workspace_classify_root("C:/Users/dev/.sshconfig", HOME, CACHE), CBM_WS_ALLOW);
    PASS();
}

TEST(ws_windows_system_trees_are_sensitive) {
    ASSERT_EQ(cbm_workspace_classify_root("C:/Windows", HOME, CACHE), CBM_WS_DENY_SENSITIVE);
    ASSERT_EQ(cbm_workspace_classify_root("C:/Users", HOME, CACHE), CBM_WS_DENY_SENSITIVE);
    /* THE regression that matters on Windows: every user's work lives under
     * C:\Users\<name>, so matching "Users" against every component would refuse
     * every ordinary project path — including a CI runner's own workspace. Only
     * the tree root is refused. */
    ASSERT_EQ(cbm_workspace_classify_root("C:/Users/dev/projects/app", HOME, CACHE), CBM_WS_ALLOW);
    ASSERT_EQ(cbm_workspace_classify_root("C:/Users/runneradmin/work/repo", HOME, CACHE),
              CBM_WS_ALLOW);
    /* System trees are refused at any depth inside them, not just at the root. */
    ASSERT_EQ(cbm_workspace_classify_root("C:/Windows/System32", HOME, CACHE),
              CBM_WS_DENY_SENSITIVE);
    /* A project merely named after one is not one. */
    ASSERT_EQ(cbm_workspace_classify_root("C:/dev/Windows-app", HOME, CACHE), CBM_WS_ALLOW);
    ASSERT_EQ(cbm_workspace_classify_root("C:/ProgramData", HOME, CACHE), CBM_WS_DENY_SENSITIVE);
    ASSERT_EQ(cbm_workspace_classify_root("C:/Program Files/app", HOME, CACHE),
              CBM_WS_DENY_SENSITIVE);
    /* Case-insensitive: NTFS is, so a case-flipped name must not slip past. */
    ASSERT_EQ(cbm_workspace_classify_root("C:/WINDOWS", HOME, CACHE), CBM_WS_DENY_SENSITIVE);
    ASSERT_EQ(cbm_workspace_classify_root("C:/users/dev/.SSH", HOME, CACHE), CBM_WS_DENY_SENSITIVE);
    PASS();
}

TEST(ws_windows_user_programs_tree_has_exact_sensitive_boundaries) {
    static const char *const sensitive[] = {
        "C:/Users/dev/AppData/Local/Programs",
        "C:/Users/dev/AppData/Local/Programs/Antigravity",
        "D:/Users/runneradmin/AppData/Local/Programs/Editor",
        "c:\\uSeRs\\Dev\\aPpDaTa\\LoCaL\\pRoGrAmS\\IDE",
    };
    for (size_t i = 0; i < sizeof(sensitive) / sizeof(sensitive[0]); i++) {
        ASSERT_EQ(cbm_workspace_classify_root(sensitive[i], HOME, CACHE),
                  CBM_WS_DENY_SENSITIVE);
    }

    static const char *const allowed[] = {
        "C:/Users/dev/projects/app",
        "C:/Users/dev/AppData/Local",
        "C:/Users/dev/AppData/Local/Programs-src",
        "C:/Users/dev/AppData/Local/ProgramsBackup",
        "C:/workspace/Users/dev/AppData/Local/Programs",
        "C:/Users/dev/team/AppData/Local/Programs",
    };
    for (size_t i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i++) {
        ASSERT_EQ(cbm_workspace_classify_root(allowed[i], HOME, CACHE), CBM_WS_ALLOW);
    }
    PASS();
}

/* Absent injected context, the checks that depend on it simply do not fire —
 * they must not crash or deny everything. */
TEST(ws_null_context_disables_dependent_checks) {
    ASSERT_EQ(cbm_workspace_classify_root("C:/Users/dev", NULL, NULL), CBM_WS_ALLOW);
    /* Volume and system rules are context-free and still apply. */
    ASSERT_EQ(cbm_workspace_classify_root("C:/", NULL, NULL), CBM_WS_DENY_ABSOLUTE);
    ASSERT_EQ(cbm_workspace_classify_root("C:/Windows", NULL, NULL), CBM_WS_DENY_SENSITIVE);
    PASS();
}

TEST(ws_every_verdict_has_a_reason) {
    ASSERT_NOT_NULL(cbm_workspace_verdict_reason(CBM_WS_ALLOW));
    ASSERT_NOT_NULL(cbm_workspace_verdict_reason(CBM_WS_DENY_ABSOLUTE));
    ASSERT_NOT_NULL(cbm_workspace_verdict_reason(CBM_WS_DENY_SENSITIVE));
    /* Reasons are user-facing; a bare enum name would not help anyone. */
    ASSERT_TRUE(strlen(cbm_workspace_verdict_reason(CBM_WS_DENY_SENSITIVE)) > 20);
    PASS();
}

/* A canonical path arrives with '\\' from the resolver and with '/' from callers
 * that normalize (#1718): both spell one directory. */
TEST(ws_home_matches_across_separator_styles) {
    ASSERT_EQ(cbm_workspace_classify_root("C:\\Users\\dev", "C:/Users/dev", CACHE),
              CBM_WS_DENY_SENSITIVE);
    ASSERT_EQ(cbm_workspace_classify_root("C:/Users/dev", "C:\\Users\\dev", CACHE),
              CBM_WS_DENY_SENSITIVE);
    ASSERT_EQ(cbm_workspace_classify_root("C:\\Users\\devx", "C:/Users/dev", CACHE), CBM_WS_ALLOW);
    PASS();
}

/* The whole decision: a configured root is a boundary, being inside it does not
 * lift the policy, and every refusal names the path and the reason. */
TEST(ws_configured_root_bounds_and_does_not_override_the_policy) {
    char root[256];
    char *created = th_mktempdir("cbm_ws_root");
    ASSERT_NOT_NULL(created);
    snprintf(root, sizeof(root), "%s", created);
    cbm_normalize_path_sep(root);
    char allowed[512];
    char project[512];
    char secret[512];
    char sibling[512];
    snprintf(allowed, sizeof(allowed), "%s/allowed", root);
    snprintf(project, sizeof(project), "%s/allowed/app", root);
    snprintf(secret, sizeof(secret), "%s/allowed/.ssh", root);
    snprintf(sibling, sizeof(sibling), "%s/allowed-not", root);
    ASSERT_EQ(th_mkdir_p(project), 0);
    ASSERT_EQ(th_mkdir_p(secret), 0);
    ASSERT_EQ(th_mkdir_p(sibling), 0);

    char err[1024];
    ASSERT_TRUE(cbm_workspace_root_allowed(project, HOME, CACHE, NULL, err, sizeof(err)));
    ASSERT_TRUE(cbm_workspace_root_allowed(project, HOME, CACHE, allowed, err, sizeof(err)));
    ASSERT_TRUE(cbm_workspace_root_allowed(allowed, HOME, CACHE, allowed, err, sizeof(err)));
    ASSERT_STR_EQ(err, "");

    ASSERT_FALSE(cbm_workspace_root_allowed(sibling, HOME, CACHE, allowed, err, sizeof(err)));
    ASSERT_NOT_NULL(strstr(err, sibling));
    ASSERT_NOT_NULL(strstr(err, "outside the allowed root"));

    ASSERT_FALSE(cbm_workspace_root_allowed(secret, HOME, CACHE, allowed, err, sizeof(err)));
    ASSERT_NOT_NULL(strstr(err, secret));
    ASSERT_NOT_NULL(strstr(err, cbm_workspace_verdict_reason(CBM_WS_DENY_SENSITIVE)));

    ASSERT_FALSE(cbm_workspace_root_allowed("", HOME, CACHE, NULL, err, sizeof(err)));
    ASSERT_TRUE(err[0] != '\0');
    th_cleanup(root);
    PASS();
}

/* ── Environment helpers ────────────────────────────────────────────────── */

static char *ws_env_save(const char *name) {
    const char *value = getenv(name);
    return value ? strdup(value) : NULL;
}

static void ws_env_restore(const char *name, char *saved) {
    if (saved) {
        (void)cbm_setenv(name, saved, 1);
        free(saved);
    } else {
        (void)cbm_unsetenv(name);
    }
}

/* The policy compares the home directory against canonical paths, so the
 * helper must hand out the canonical form; a temp path may carry a short (8.3)
 * component. */
TEST(ws_home_dir_is_resolved) {
    char *created = th_mktempdir("cbm_ws_home");
    ASSERT_NOT_NULL(created);
    char real[256];
    snprintf(real, sizeof(real), "%s", created);
    char expected[4096];
    ASSERT_TRUE(cbm_canonical_path(real, expected, sizeof(expected)));
    cbm_normalize_path_sep(expected);

    char *saved_home = ws_env_save("HOME");
    ASSERT_EQ(cbm_setenv("HOME", real, 1), 0);
    const char *home = cbm_workspace_home_dir();
    bool resolved = home && strcmp(home, expected) == 0;
    ws_env_restore("HOME", saved_home);
    th_cleanup(real);

    ASSERT_TRUE(resolved);
    PASS();
}

/* A home directory reached through a link is still the home directory when a
 * caller presents its resolved path. A junction needs no privilege. */
TEST(ws_linked_home_classified_as_home) {
    char root[256];
    char *created = th_mktempdir("cbm_ws_link");
    ASSERT_NOT_NULL(created);
    snprintf(root, sizeof(root), "%s", created);
    char real[512];
    char link[512];
    snprintf(real, sizeof(real), "%s/real", root);
    snprintf(link, sizeof(link), "%s/link", root);
    ASSERT_EQ(th_mkdir_p(real), 0);
    ASSERT_EQ(th_make_junction(real, link), 0);
    char canonical[4096];
    ASSERT_TRUE(cbm_canonical_path(real, canonical, sizeof(canonical)));

    char *saved_home = ws_env_save("HOME");
    ASSERT_EQ(cbm_setenv("HOME", link, 1), 0);
    cbm_ws_verdict_t verdict =
        cbm_workspace_classify_root(canonical, cbm_workspace_home_dir(), NULL);
    ws_env_restore("HOME", saved_home);
    ASSERT_EQ(th_rmtree(root), 0);
    ASSERT_EQ(verdict, CBM_WS_DENY_SENSITIVE);
    PASS();
}

SUITE(workspace) {
    RUN_TEST(ws_depth_counts_components_below_the_volume);
    RUN_TEST(ws_volume_roots_are_absolutely_denied);
    RUN_TEST(ws_non_absolute_paths_are_denied);
    RUN_TEST(ws_legitimate_shallow_roots_are_allowed);
    RUN_TEST(ws_home_itself_is_sensitive_but_subdirs_are_fine);
    RUN_TEST(ws_credential_directories_are_sensitive_at_any_depth);
    RUN_TEST(ws_windows_system_trees_are_sensitive);
    RUN_TEST(ws_windows_user_programs_tree_has_exact_sensitive_boundaries);
    RUN_TEST(ws_null_context_disables_dependent_checks);
    RUN_TEST(ws_every_verdict_has_a_reason);
    RUN_TEST(ws_home_matches_across_separator_styles);
    RUN_TEST(ws_configured_root_bounds_and_does_not_override_the_policy);
    RUN_TEST(ws_home_dir_is_resolved);
    RUN_TEST(ws_linked_home_classified_as_home);
}
