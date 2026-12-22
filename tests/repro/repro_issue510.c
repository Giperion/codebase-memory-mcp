/*
 * repro_issue510.c — Regression case for bug #510: ".gitignore (non repo root)
 * gaps and overrides".
 *
 * cbm_discover() loaded the root .gitignore only when a .git directory was
 * present, and the nested-gitignore path skipped the root frame. So the
 * .gitignore of a directory that is indexed directly (a package inside a
 * repository) was ignored and the files it excludes were indexed anyway.
 */
#include <foundation/compat.h>
#include "test_framework.h"
#include "test_helpers.h"
#include "discover/discover.h"

#include <string.h>
#include <stdlib.h>
#include <stdio.h>

/* ── Fixture ────────────────────────────────────────────────────────────────
 *
 * Directory layout (NOT a git repo — no .git/ subdir):
 *
 *   <tmpdir>/
 *     .gitignore        <- contains "secret.cpp"
 *     secret.cpp         <- should be EXCLUDED by .gitignore
 *     keep.cpp           <- should be INCLUDED (not matched by any pattern)
 *
 * Precondition check (to isolate the discovery layer from extraction):
 *   The root .gitignore is parseable and matches "secret.cpp".
 *   cbm_gitignore_matches(gi, "secret.cpp", false) == true.
 *   This GREEN precondition proves the matcher itself is correct; if it
 *   turns RED instead, the bug is in the matcher, not discovery.
 *
 * Primary assertion:
 *   After cbm_discover(), "secret.cpp" must NOT appear in the file list.
 *
 * The test does NOT create a .git directory, mirroring the exact scenario
 * from issue #510 Repro 1-A: indexing a sub-package directly rather than
 * the repo root.
 */
TEST(repro_issue510_nested_gitignore_honored) {
    /* --- set up temp directory --- */
    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "%s/cbm_repro510_XXXXXX", cbm_tmpdir());
    ASSERT_NOT_NULL(cbm_mkdtemp(tmpdir));

    /* Write fixture files */
    ASSERT_EQ(0, th_write_file(TH_PATH(tmpdir, ".gitignore"), "secret.cpp\n"));
    ASSERT_EQ(0, th_write_file(TH_PATH(tmpdir, "secret.cpp"),
                               "int secret() { return 111; }\n"));
    ASSERT_EQ(0, th_write_file(TH_PATH(tmpdir, "keep.cpp"),
                               "int ok() { return 1; }\n"));

    /* --- Precondition: matcher itself handles the pattern correctly --- */
    cbm_gitignore_t *gi = cbm_gitignore_parse("secret.cpp\n");
    ASSERT_NOT_NULL(gi);
    /* If this assertion fails, the bug is in the gitignore matcher, not
     * in discovery — a different bug, not #510. */
    ASSERT_TRUE(cbm_gitignore_matches(gi, "secret.cpp", false));
    cbm_gitignore_free(gi);

    /* --- Run discovery on the directory (no .git present) --- */
    cbm_file_info_t *files = NULL;
    int count = 0;
    int rc = cbm_discover(tmpdir, NULL, &files, &count);
    ASSERT_EQ(0, rc);

    /* --- Primary assertion: secret.cpp must NOT be discovered --- */
    bool secret_found = false;
    bool keep_found   = false;
    for (int i = 0; i < count; i++) {
        if (strcmp(files[i].rel_path, "secret.cpp") == 0) {
            secret_found = true;
        }
        if (strcmp(files[i].rel_path, "keep.cpp") == 0) {
            keep_found = true;
        }
    }
    cbm_discover_free(files, count);
    th_rmtree(tmpdir);

    /* keep.cpp is a C++ file and MUST be discovered. */
    ASSERT_TRUE(keep_found);

    /* secret.cpp matches the root .gitignore pattern and must be excluded. */
    ASSERT_FALSE(secret_found);

    PASS();
}

/* ── Suite ──────────────────────────────────────────────────────────────── */

SUITE(repro_issue510) {
    RUN_TEST(repro_issue510_nested_gitignore_honored);
}
