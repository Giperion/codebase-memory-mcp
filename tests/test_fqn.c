/*
 * test_fqn.c -- Tests for FQN (Fully Qualified Name) computation.
 *
 * Covers: cbm_pipeline_fqn_compute, cbm_pipeline_fqn_module,
 *         cbm_pipeline_fqn_folder, cbm_project_name_from_path.
 */
#include "test_framework.h"
#include "../src/pipeline/pipeline.h"
#include "../src/foundation/str_util.h"
#include "../src/foundation/arena.h"
#include "helpers.h"

#include <stdlib.h>
#include <string.h>

/* ── Helper: assert FQN result and free ────────────────────────── */

#define ASSERT_FQN(expr, expected)   \
    do {                             \
        char *_r = (expr);           \
        ASSERT_NOT_NULL(_r);         \
        ASSERT_STR_EQ(_r, expected); \
        free(_r);                    \
    } while (0)

/* ── Basic: project + path + name ─────────────────────────────── */

TEST(fqn_compute_basic_cpp) {
    ASSERT_FQN(cbm_pipeline_fqn_compute("myproj", "main.cpp", "main"), "myproj.main.main");
    PASS();
}

TEST(fqn_compute_basic_cs) {
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "util.cs", "parse"), "proj.util.parse");
    PASS();
}

TEST(fqn_compute_basic_c) {
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "core.c", "init"), "proj.core.init");
    PASS();
}

TEST(fqn_file_qn_distinguishes_same_stem_header_source_issue964) {
    /* NodeController.h and NodeController.cpp both stripped to
     * "NodeController", so the header's File node was merged into the .cpp's. */
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "NodeController.h", "__file__"),
               "proj.NodeController.h.__file__");
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "NodeController.cpp", "__file__"),
               "proj.NodeController.cpp.__file__");
    PASS();
}

TEST(fqn_module_qn_still_strips_extension) {
    /* The MODULE/symbol QN keeps stripping — unchanged by the File-QN fix. */
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "core.c", "init"), "proj.core.init");
    ASSERT_FQN(cbm_pipeline_fqn_module("proj", "NodeController.cpp"), "proj.NodeController");
    PASS();
}

TEST(fqn_relative_import_preserves_dotted_basename_issue1682) {
    ASSERT_FQN(
        cbm_pipeline_resolve_relative_import("libs/api/src/modules/consumer/consumer.service.cpp",
                                             "../featureX/featureX.engine"),
        "libs/api/src/modules/featureX/featureX.engine");
    ASSERT_FQN(
        cbm_pipeline_resolve_relative_import("libs/api/src/modules/moduleA/moduleA.service.cpp",
                                             "../moduleQ/moduleQ.service"),
        "libs/api/src/modules/moduleQ/moduleQ.service");
    ASSERT_FQN(cbm_pipeline_resolve_relative_import(
                   "libs/api/src/modules/moduleA/moduleA.service.cpp", "./create-thing.dto"),
               "libs/api/src/modules/moduleA/create-thing.dto");
    PASS();
}

TEST(fqn_compute_basic_rs) {
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "lib.rs", "new"), "proj.lib.new");
    PASS();
}

TEST(fqn_compute_file_sibling_distinct) {
    char *cpp = cbm_pipeline_fqn_compute("proj", "app/badge/badge.component.cpp", "__file__");
    char *h = cbm_pipeline_fqn_compute("proj", "app/badge/badge.component.h", "__file__");
    char *inl = cbm_pipeline_fqn_compute("proj", "app/badge/badge.component.inl", "__file__");
    ASSERT_NOT_NULL(cpp);
    ASSERT_NOT_NULL(h);
    ASSERT_NOT_NULL(inl);
    ASSERT_STR_NEQ(cpp, h);
    ASSERT_STR_NEQ(cpp, inl);
    ASSERT_STR_NEQ(h, inl);
    free(cpp);
    free(h);
    free(inl);
    PASS();
}

TEST(fqn_compute_symbol_still_strips) {
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "app/badge/badge.component.cpp", "BadgeComponent"),
               "proj.app.badge.badge.component.BadgeComponent");
    PASS();
}

TEST(fqn_module_siblings_still_share) {
    ASSERT_FQN(cbm_pipeline_fqn_module("proj", "app/badge/badge.component.cpp"),
               "proj.app.badge.badge.component");
    ASSERT_FQN(cbm_pipeline_fqn_module("proj", "app/badge/badge.component.h"),
               "proj.app.badge.badge.component");
    PASS();
}

/* #769: exact __file__ QNs for component siblings. */
TEST(fqn_compute_file_sibling_exact) {
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "app/badge/badge.component.cpp", "__file__"),
               "proj.app.badge.badge.component.cpp.__file__");
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "app/badge/badge.component.h", "__file__"),
               "proj.app.badge.badge.component.h.__file__");
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "app/badge/badge.component.inl", "__file__"),
               "proj.app.badge.badge.component.inl.__file__");
    PASS();
}

TEST(fqn_compute_file_multi_extension) {
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "app/badge/badge.spec.cpp", "__file__"),
               "proj.app.badge.badge.spec.cpp.__file__");
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "archive.tar.gz", "__file__"),
               "proj.archive.tar.gz.__file__");
    PASS();
}

TEST(fqn_compute_file_no_extension) {
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "Makefile", "__file__"), "proj.Makefile.__file__");
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "LICENSE", "__file__"), "proj.LICENSE.__file__");
    PASS();
}

TEST(fqn_compute_file_index) {
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "app/index.cpp", "__file__"),
               "proj.app.index.cpp.__file__");
    PASS();
}

/* ── Nested paths ─────────────────────────────────────────────── */

TEST(fqn_compute_nested_two_levels) {
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "src/pkg/module.cpp", "FuncName"),
               "proj.src.pkg.module.FuncName");
    PASS();
}

TEST(fqn_compute_nested_three_levels) {
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "a/b/c/file.cpp", "Class"),
               "proj.a.b.c.file.Class");
    PASS();
}

TEST(fqn_compute_nested_deep) {
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "a/b/c/d/e/f/g.cpp", "fn"),
               "proj.a.b.c.d.e.f.g.fn");
    PASS();
}

/* ── __init__ files ───────────────────────────────────────── */

TEST(fqn_compute_init_with_name) {
    /* __init__ stripped when name is provided */
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "pkg/__init__.py", "MyClass"), "proj.pkg.MyClass");
    PASS();
}

TEST(fqn_compute_init_without_name) {
    /* __init__ kept when no name (module QN for the file itself) */
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "pkg/__init__.py", NULL), "proj.pkg.__init__");
    PASS();
}

TEST(fqn_compute_init_root) {
    /* __init__.py at root with name */
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "__init__.py", "X"), "proj.X");
    PASS();
}

TEST(fqn_compute_init_root_no_name) {
    /* __init__.py at root without name -- only project + __init__ (seg_count=2 > 1) */
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "__init__.py", NULL), "proj.__init__");
    PASS();
}

/* ── index files ────────────────────────────────────────── */

TEST(fqn_compute_index_with_name) {
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "pkg/index.cpp", "render"), "proj.pkg.render");
    PASS();
}

TEST(fqn_compute_index_without_name) {
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "pkg/index.cpp", NULL), "proj.pkg.index");
    PASS();
}

TEST(fqn_compute_nested_index_with_name) {
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "src/index.cpp", "App"), "proj.src.App");
    PASS();
}

TEST(fqn_compute_nested_index_without_name) {
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "src/index.cpp", NULL), "proj.src.index");
    PASS();
}

TEST(fqn_compute_nested_index_empty_name) {
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "lib/index.cpp", ""), "proj.lib.index");
    PASS();
}

TEST(fqn_compute_index_root_with_name) {
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "index.cpp", "main"), "proj.main");
    PASS();
}

TEST(fqn_compute_index_root_no_name) {
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "index.cpp", NULL), "proj.index");
    PASS();
}

/* ── Empty / NULL parameters ──────────────────────────────────── */

TEST(fqn_compute_empty_rel_path) {
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "", "func"), "proj.func");
    PASS();
}

TEST(fqn_compute_empty_name) {
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "mod.cpp", ""), "proj.mod");
    PASS();
}

TEST(fqn_compute_both_empty) {
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "", ""), "proj");
    PASS();
}

TEST(fqn_compute_null_project) {
    ASSERT_FQN(cbm_pipeline_fqn_compute(NULL, "foo.cpp", "bar"), "");
    PASS();
}

TEST(fqn_compute_null_rel_path) {
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", NULL, "fn"), "proj.fn");
    PASS();
}

TEST(fqn_compute_null_name) {
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "mod.cpp", NULL), "proj.mod");
    PASS();
}

TEST(fqn_compute_all_null) {
    ASSERT_FQN(cbm_pipeline_fqn_compute(NULL, NULL, NULL), "");
    PASS();
}

TEST(fqn_compute_null_project_null_path) {
    ASSERT_FQN(cbm_pipeline_fqn_compute(NULL, NULL, "fn"), "");
    PASS();
}

/* ── Backslash paths (Windows) ────────────────────────────────── */

TEST(fqn_compute_backslash_simple) {
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "src\\main.cpp", "run"), "proj.src.main.run");
    PASS();
}

TEST(fqn_compute_backslash_nested) {
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "a\\b\\c\\file.cpp", "X"), "proj.a.b.c.file.X");
    PASS();
}

TEST(fqn_compute_backslash_mixed) {
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "a/b\\c/d.cpp", "fn"), "proj.a.b.c.d.fn");
    PASS();
}

/* ── Multiple extensions ──────────────────────────────────────── */

TEST(fqn_compute_double_ext) {
    /* Only last extension stripped: foo.test.ts -> foo.test */
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "foo.test.cpp", "bar"), "proj.foo.test.bar");
    PASS();
}

TEST(fqn_compute_spec_ext) {
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "util.spec.cpp", "it"), "proj.util.spec.it");
    PASS();
}

/* ── Leading / trailing slashes ───────────────────────────────── */

TEST(fqn_compute_leading_slash) {
    /* Leading slash produces empty segment which is skipped */
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "/src/main.cpp", "fn"), "proj.src.main.fn");
    PASS();
}

TEST(fqn_compute_trailing_slash) {
    /* Trailing slash: path becomes empty after last /, extension strip is no-op */
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "src/", "fn"), "proj.src.fn");
    PASS();
}

TEST(fqn_compute_double_slash) {
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "a//b.cpp", "fn"), "proj.a.b.fn");
    PASS();
}

/* ── No extension ─────────────────────────────────────────────── */

TEST(fqn_compute_no_ext) {
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "Makefile", "target"), "proj.Makefile.target");
    PASS();
}

/* ── Project-only (no path, no name) ──────────────────────────── */

TEST(fqn_compute_project_only) {
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", NULL, NULL), "proj");
    PASS();
}

/* ── Non-init/index filenames that start similarly ────────────── */

TEST(fqn_compute_init_not_stripped) {
    /* __init_data__ is NOT __init__, should not be stripped */
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "pkg/__init_data__.cpp", "F"),
               "proj.pkg.__init_data__.F");
    PASS();
}

TEST(fqn_compute_index2_not_stripped) {
    /* "indexer" is NOT "index", should not be stripped */
    ASSERT_FQN(cbm_pipeline_fqn_compute("proj", "pkg/indexer.cpp", "F"), "proj.pkg.indexer.F");
    PASS();
}

/* ================================================================
 * cbm_pipeline_fqn_module
 * ================================================================ */

TEST(fqn_module_basic) {
    ASSERT_FQN(cbm_pipeline_fqn_module("proj", "src/app.cpp"), "proj.src.app");
    PASS();
}

TEST(fqn_module_cpp) {
    ASSERT_FQN(cbm_pipeline_fqn_module("proj", "cmd/server.cpp"), "proj.cmd.server");
    PASS();
}

TEST(fqn_module_init) {
    /* fqn_module passes NULL name -> __init__ kept */
    ASSERT_FQN(cbm_pipeline_fqn_module("proj", "pkg/__init__.py"), "proj.pkg.__init__");
    PASS();
}

TEST(fqn_module_index) {
    ASSERT_FQN(cbm_pipeline_fqn_module("proj", "components/index.cpp"), "proj.components.index");
    PASS();
}

TEST(fqn_module_empty_path) {
    ASSERT_FQN(cbm_pipeline_fqn_module("proj", ""), "proj");
    PASS();
}

TEST(fqn_module_null_path) {
    ASSERT_FQN(cbm_pipeline_fqn_module("proj", NULL), "proj");
    PASS();
}

TEST(fqn_module_null_project) {
    ASSERT_FQN(cbm_pipeline_fqn_module(NULL, "foo.cpp"), "");
    PASS();
}

TEST(fqn_module_deep) {
    ASSERT_FQN(cbm_pipeline_fqn_module("proj", "a/b/c/d/e.rs"), "proj.a.b.c.d.e");
    PASS();
}

/* ================================================================
 * cbm_pipeline_fqn_folder
 * ================================================================ */

TEST(fqn_folder_basic) {
    ASSERT_FQN(cbm_pipeline_fqn_folder("proj", "src"), "proj.src");
    PASS();
}

TEST(fqn_folder_nested) {
    ASSERT_FQN(cbm_pipeline_fqn_folder("proj", "src/pkg/util"), "proj.src.pkg.util");
    PASS();
}

TEST(fqn_folder_empty_dir) {
    ASSERT_FQN(cbm_pipeline_fqn_folder("proj", ""), "proj");
    PASS();
}

TEST(fqn_folder_null_dir) {
    ASSERT_FQN(cbm_pipeline_fqn_folder("proj", NULL), "proj");
    PASS();
}

TEST(fqn_folder_null_project) {
    ASSERT_FQN(cbm_pipeline_fqn_folder(NULL, "src"), "");
    PASS();
}

TEST(fqn_folder_backslash) {
    ASSERT_FQN(cbm_pipeline_fqn_folder("proj", "src\\pkg\\util"), "proj.src.pkg.util");
    PASS();
}

TEST(fqn_folder_backslash_mixed) {
    ASSERT_FQN(cbm_pipeline_fqn_folder("proj", "src/pkg\\util"), "proj.src.pkg.util");
    PASS();
}

TEST(fqn_folder_trailing_slash) {
    ASSERT_FQN(cbm_pipeline_fqn_folder("proj", "src/pkg/"), "proj.src.pkg");
    PASS();
}

TEST(fqn_folder_leading_slash) {
    ASSERT_FQN(cbm_pipeline_fqn_folder("proj", "/src/pkg"), "proj.src.pkg");
    PASS();
}

TEST(fqn_folder_double_slash) {
    ASSERT_FQN(cbm_pipeline_fqn_folder("proj", "a//b"), "proj.a.b");
    PASS();
}

/* ================================================================
 * cbm_project_name_from_path
 * ================================================================ */

TEST(project_name_unix_path) {
    ASSERT_FQN(cbm_project_name_from_path("/Users/dev/my-project"), "Users-dev-my-project");
    PASS();
}

TEST(project_name_windows_path) {
    ASSERT_FQN(cbm_project_name_from_path("C:\\Users\\dev\\project"), "C-Users-dev-project");
    PASS();
}

TEST(project_name_with_colons) {
    /* Colons replaced with dashes (e.g., C: drive) */
    ASSERT_FQN(cbm_project_name_from_path("C:/dev/proj"), "C-dev-proj");
    PASS();
}

TEST(project_name_multiple_slashes) {
    /* Consecutive slashes become one dash */
    ASSERT_FQN(cbm_project_name_from_path("/home///user//code"), "home-user-code");
    PASS();
}

TEST(project_name_leading_trailing_slashes) {
    /* Leading/trailing dashes trimmed */
    ASSERT_FQN(cbm_project_name_from_path("/foo/bar/"), "foo-bar");
    PASS();
}

TEST(project_name_empty) {
    ASSERT_FQN(cbm_project_name_from_path(""), "root");
    PASS();
}

TEST(project_name_null) {
    ASSERT_FQN(cbm_project_name_from_path(NULL), "root");
    PASS();
}

TEST(project_name_all_slashes) {
    /* All separators become dashes -> all trimmed -> "root" */
    ASSERT_FQN(cbm_project_name_from_path("///"), "root");
    PASS();
}

TEST(project_name_single_segment) {
    ASSERT_FQN(cbm_project_name_from_path("myproject"), "myproject");
    PASS();
}

TEST(project_name_mixed_separators) {
    /* Mix of forward slash, backslash, colon */
    ASSERT_FQN(cbm_project_name_from_path("C:\\Users/dev:proj"), "C-Users-dev-proj");
    PASS();
}

TEST(project_name_already_dashed) {
    /* Dashes are preserved, not collapsed unless from separator conversion */
    ASSERT_FQN(cbm_project_name_from_path("/my-great-project"), "my-great-project");
    PASS();
}

TEST(project_name_deep_path) {
    ASSERT_FQN(cbm_project_name_from_path("/a/b/c/d/e/f/g"), "a-b-c-d-e-f-g");
    PASS();
}

TEST(project_name_colon_only) {
    /* Single colon -> single dash -> trimmed -> root */
    ASSERT_FQN(cbm_project_name_from_path(":"), "root");
    PASS();
}

TEST(project_name_backslash_only) {
    ASSERT_FQN(cbm_project_name_from_path("\\"), "root");
    PASS();
}

TEST(project_name_consecutive_colons) {
    ASSERT_FQN(cbm_project_name_from_path("a::b"), "a-b");
    PASS();
}

/* issue #349: every derived project name must satisfy cbm_validate_project_name,
 * else the project is indexed + shown by list_projects but resolve_store rejects
 * the name → index_status/search_graph report project-not-found. */
TEST(project_name_always_validator_safe_issue349) {
    static const char *const paths[] = {
        "/home/u/my project", /* space */
        "/srv/app@v2",        /* @ */
        "/data/cxx/proj+1",   /* + */
        "/x/.hidden/repo",    /* leading-dot segment */
        "/x/a..b/repo",       /* .. sequence */
        "/Users/dev/caf\xc3\xa9"
        "app",                       /* non-ASCII (UTF-8) bytes */
        "C:\\Work\\Big Repo (2024)", /* space + parens + backslash */
        NULL,
    };
    for (int i = 0; paths[i]; i++) {
        char *name = cbm_project_name_from_path(paths[i]);
        ASSERT_NOT_NULL(name);
        ASSERT_TRUE(cbm_validate_project_name(name));
        free(name);
    }
    PASS();
}

TEST(project_name_encodes_unicode_segments_issue571) {
    char *got = cbm_project_name_from_path(
        "/Users/yunxin/Desktop/\xe5\xbc\x80\xe5\x8f\x91/"
        "\xe5\x90\x8e\xe7\xab\xaf/"
        "\xe4\xbf\xa1\xe7\xa7\x9f\xe9\xa3\x8e\xe6\x8e\xa7\xe9\x80\x9a\xe5\x90\x8e\xe7\xab\xaf");
    ASSERT_NOT_NULL(got);
    ASSERT_STR_EQ(got, "Users-yunxin-Desktop-e5bc80e58f91-e5908ee7abaf-"
                       "e4bfa1e7a79fe9a38ee68ea7e9809ae5908ee7abaf");
    ASSERT_TRUE(cbm_validate_project_name(got));
    free(got);
    PASS();
}

TEST(project_name_unicode_segments_do_not_collide_issue571) {
    char *first = cbm_project_name_from_path("/Users/dev/\xe5\xbc\x80\xe5\x8f\x91");
    char *second = cbm_project_name_from_path("/Users/dev/\xe5\x90\x8e\xe7\xab\xaf");
    ASSERT_NOT_NULL(first);
    ASSERT_NOT_NULL(second);
    ASSERT_STR_NEQ(first, second);
    /* Distinct is not enough: each name must carry the hex image of its own
     * non-ASCII segment, so the segment is preserved rather than replaced. */
    ASSERT_NOT_NULL(strstr(first, "e5bc80e58f91"));
    ASSERT_NOT_NULL(strstr(second, "e5908ee7abaf"));
    ASSERT_TRUE(cbm_validate_project_name(first));
    ASSERT_TRUE(cbm_validate_project_name(second));
    free(first);
    free(second);
    PASS();
}

/* issue #624: #571 preserves non-ASCII path segments by hex-encoding each byte
 * (1 byte -> 2 hex chars), so a DEEP non-ASCII path triples in length and can
 * blow past the filesystem's 255-byte filename-component limit. Then
 * "<cache>/<name>.db" is un-openable (ENAMETOOLONG). The derived name must be
 * length-capped (with a hash suffix that disambiguates otherwise-identical
 * prefixes) while staying validator-safe — and SHORT names must NOT drift. */
#define FQN_CAP_UNDER_TEST 200
TEST(project_name_length_capped_issue624) {
    /* 开 = U+5F00, UTF-8 "\xe5\xbc\x80" (3 bytes -> 6 hex chars). 60 copies makes
     * the raw hex-encoded name ~360 chars, well past the 200-byte cap. */
    static const char KAI[] = "\xe5\xbc\x80";
    char deepA[512];
    char deepB[512];
    const char *prefix = "/Users/dev/";
    size_t p = strlen(prefix);
    memcpy(deepA, prefix, p);
    for (int i = 0; i < 60; i++) {
        memcpy(deepA + p, KAI, 3);
        p += 3;
    }
    /* deepB shares the entire deep prefix and differs ONLY in the trailing seg */
    memcpy(deepB, deepA, p);
    memcpy(deepA + p, "/alpha", 7); /* includes NUL */
    memcpy(deepB + p, "/omega", 7);

    char *nameA = cbm_project_name_from_path(deepA);
    char *nameB = cbm_project_name_from_path(deepB);
    ASSERT_NOT_NULL(nameA);
    ASSERT_NOT_NULL(nameB);

    /* (a) capped: name must fit within the filename-component budget */
    ASSERT_LTE(strlen(nameA), FQN_CAP_UNDER_TEST);
    ASSERT_LTE(strlen(nameB), FQN_CAP_UNDER_TEST);
    /* (b) still a valid project name (resolve_store must accept it) */
    ASSERT_TRUE(cbm_validate_project_name(nameA));
    ASSERT_TRUE(cbm_validate_project_name(nameB));
    /* (c) two deep paths differing only in the trailing segment must NOT
     * collide after capping — the hash suffix disambiguates them. */
    ASSERT_STR_NEQ(nameA, nameB);

    free(nameA);
    free(nameB);

    /* Short CJK path (the issue #571 case) must be UNCHANGED — no drift. */
    char *shortName = cbm_project_name_from_path(
        "/Users/yunxin/Desktop/\xe5\xbc\x80\xe5\x8f\x91/"
        "\xe5\x90\x8e\xe7\xab\xaf/"
        "\xe4\xbf\xa1\xe7\xa7\x9f\xe9\xa3\x8e\xe6\x8e\xa7\xe9\x80\x9a\xe5\x90\x8e\xe7\xab\xaf");
    ASSERT_NOT_NULL(shortName);
    ASSERT_LTE(strlen(shortName), FQN_CAP_UNDER_TEST);
    ASSERT_STR_EQ(shortName, "Users-yunxin-Desktop-e5bc80e58f91-e5908ee7abaf-"
                             "e4bfa1e7a79fe9a38ee68ea7e9809ae5908ee7abaf");
    free(shortName);

    PASS();
}

SUITE(fqn) {
    /* fqn_compute: basic extensions */
    RUN_TEST(fqn_compute_basic_cpp);
    RUN_TEST(fqn_compute_basic_cs);
    RUN_TEST(fqn_compute_basic_c);
    RUN_TEST(fqn_file_qn_distinguishes_same_stem_header_source_issue964);
    RUN_TEST(fqn_module_qn_still_strips_extension);
    RUN_TEST(fqn_relative_import_preserves_dotted_basename_issue1682);
    RUN_TEST(fqn_compute_basic_rs);
    RUN_TEST(fqn_compute_file_sibling_distinct);
    RUN_TEST(fqn_compute_symbol_still_strips);
    RUN_TEST(fqn_module_siblings_still_share);
    RUN_TEST(fqn_compute_file_sibling_exact);
    RUN_TEST(fqn_compute_file_multi_extension);
    RUN_TEST(fqn_compute_file_no_extension);
    RUN_TEST(fqn_compute_file_index);

    /* fqn_compute: nested paths */
    RUN_TEST(fqn_compute_nested_two_levels);
    RUN_TEST(fqn_compute_nested_three_levels);
    RUN_TEST(fqn_compute_nested_deep);

    /* fqn_compute: __init__ files */
    RUN_TEST(fqn_compute_init_with_name);
    RUN_TEST(fqn_compute_init_without_name);
    RUN_TEST(fqn_compute_init_root);
    RUN_TEST(fqn_compute_init_root_no_name);

    /* fqn_compute: index files */
    RUN_TEST(fqn_compute_index_with_name);
    RUN_TEST(fqn_compute_index_without_name);
    RUN_TEST(fqn_compute_nested_index_with_name);
    RUN_TEST(fqn_compute_nested_index_without_name);
    RUN_TEST(fqn_compute_nested_index_empty_name);
    RUN_TEST(fqn_compute_index_root_with_name);
    RUN_TEST(fqn_compute_index_root_no_name);

    /* fqn_compute: empty / NULL parameters */
    RUN_TEST(fqn_compute_empty_rel_path);
    RUN_TEST(fqn_compute_empty_name);
    RUN_TEST(fqn_compute_both_empty);
    RUN_TEST(fqn_compute_null_project);
    RUN_TEST(fqn_compute_null_rel_path);
    RUN_TEST(fqn_compute_null_name);
    RUN_TEST(fqn_compute_all_null);
    RUN_TEST(fqn_compute_null_project_null_path);

    /* fqn_compute: backslash (Windows) */
    RUN_TEST(fqn_compute_backslash_simple);
    RUN_TEST(fqn_compute_backslash_nested);
    RUN_TEST(fqn_compute_backslash_mixed);

    /* fqn_compute: multiple extensions */
    RUN_TEST(fqn_compute_double_ext);
    RUN_TEST(fqn_compute_spec_ext);

    /* fqn_compute: leading / trailing slashes */
    RUN_TEST(fqn_compute_leading_slash);
    RUN_TEST(fqn_compute_trailing_slash);
    RUN_TEST(fqn_compute_double_slash);

    /* fqn_compute: edge cases */
    RUN_TEST(fqn_compute_no_ext);
    RUN_TEST(fqn_compute_project_only);
    RUN_TEST(fqn_compute_init_not_stripped);
    RUN_TEST(fqn_compute_index2_not_stripped);

    /* fqn_module */
    RUN_TEST(fqn_module_basic);
    RUN_TEST(fqn_module_cpp);
    RUN_TEST(fqn_module_init);
    RUN_TEST(fqn_module_index);
    RUN_TEST(fqn_module_empty_path);
    RUN_TEST(fqn_module_null_path);
    RUN_TEST(fqn_module_null_project);
    RUN_TEST(fqn_module_deep);

    /* fqn_folder */
    RUN_TEST(fqn_folder_basic);
    RUN_TEST(fqn_folder_nested);
    RUN_TEST(fqn_folder_empty_dir);
    RUN_TEST(fqn_folder_null_dir);
    RUN_TEST(fqn_folder_null_project);
    RUN_TEST(fqn_folder_backslash);
    RUN_TEST(fqn_folder_backslash_mixed);
    RUN_TEST(fqn_folder_trailing_slash);
    RUN_TEST(fqn_folder_leading_slash);
    RUN_TEST(fqn_folder_double_slash);

    /* project_name_from_path */
    RUN_TEST(project_name_unix_path);
    RUN_TEST(project_name_windows_path);
    RUN_TEST(project_name_with_colons);
    RUN_TEST(project_name_multiple_slashes);
    RUN_TEST(project_name_leading_trailing_slashes);
    RUN_TEST(project_name_empty);
    RUN_TEST(project_name_null);
    RUN_TEST(project_name_all_slashes);
    RUN_TEST(project_name_single_segment);
    RUN_TEST(project_name_mixed_separators);
    RUN_TEST(project_name_already_dashed);
    RUN_TEST(project_name_deep_path);
    RUN_TEST(project_name_always_validator_safe_issue349);
    RUN_TEST(project_name_encodes_unicode_segments_issue571);
    RUN_TEST(project_name_unicode_segments_do_not_collide_issue571);
    RUN_TEST(project_name_length_capped_issue624);
    RUN_TEST(project_name_colon_only);
    RUN_TEST(project_name_backslash_only);
    RUN_TEST(project_name_consecutive_colons);
}
