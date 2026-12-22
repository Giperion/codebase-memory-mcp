/*
 * test_extraction_imports.c — Table-driven IMPORT extraction cases for Rust and C#
 * (C and C++ includes: test_extraction.c, c_imports*).
 *
 * This is the EXTRACTION layer only: does cbm_extract_file() populate r->imports
 * for each syntactic form? The graph IMPORTS edges are downstream.
 *
 * CBMImport.module_path  — the full using/use path string
 * CBMImport.local_name   — last segment or alias name
 */

#include "test_framework.h"
#include "cbm.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

/* ── Helpers ──────────────────────────────────────────────────────────────── */

/* Return 1 if any extracted import has module_path containing path_substr. */
static int imp_has(CBMFileResult *r, const char *path_substr) {
    for (int i = 0; i < r->imports.count; i++) {
        if (r->imports.items[i].module_path &&
            strstr(r->imports.items[i].module_path, path_substr) != NULL)
            return 1;
    }
    return 0;
}

/* Return 1 if any extracted import has local_name equal to local. */
static int imp_local(CBMFileResult *r, const char *local) {
    for (int i = 0; i < r->imports.count; i++) {
        if (r->imports.items[i].local_name &&
            strcmp(r->imports.items[i].local_name, local) == 0)
            return 1;
    }
    return 0;
}

/* Convenience extract wrapper. */
static CBMFileResult *do_extract(const char *src, CBMLanguage lang,
                                  const char *path) {
    return cbm_extract_file(src, (int)strlen(src), lang, "testproj", path,
                             0, NULL, NULL);
}

/*
 * Table-driven case struct.
 * expected[] is a NULL-terminated list of substrings that MUST each appear in
 * some extracted import's module_path.  min_count is the minimum number of
 * imports the extractor must produce.
 */
typedef struct {
    CBMLanguage  lang;
    const char  *path;          /* fake file path for language detection */
    const char  *src;           /* source snippet */
    const char  *expected[16];  /* NULL-terminated substrings of module_path */
    int          min_count;     /* r->imports.count must be >= this */
    const char  *label;         /* human-readable case name for diagnostics */
} import_case_t;

/*
 * Run one table entry; returns 0 on pass, 1 on failure.
 * Prints a diagnostic line on failure so failures are self-describing.
 */
static int run_import_case(const import_case_t *tc) {
    CBMFileResult *r = do_extract(tc->src, tc->lang, tc->path);
    if (!r) {
        printf("  FAIL [%s]: cbm_extract_file returned NULL\n", tc->label);
        return 1;
    }
    if (r->has_error) {
        printf("  FAIL [%s]: extractor reported error\n", tc->label);
        cbm_free_result(r);
        return 1;
    }
    int fail = 0;
    if (r->imports.count < tc->min_count) {
        printf("  FAIL [%s]: imports.count=%d want>=%d\n",
               tc->label, r->imports.count, tc->min_count);
        fail = 1;
    }
    for (int e = 0; tc->expected[e] != NULL; e++) {
        if (!imp_has(r, tc->expected[e])) {
            printf("  FAIL [%s]: no import with module_path containing \"%s\" "
                   "(count=%d)\n",
                   tc->label, tc->expected[e], r->imports.count);
            fail = 1;
        }
    }
    cbm_free_result(r);
    return fail;
}

/* Run an array of cases; accumulate failures and return total. */
static int run_cases(const import_case_t *cases, int n) {
    int failures = 0;
    for (int i = 0; i < n; i++) {
        failures += run_import_case(&cases[i]);
    }
    return failures;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Rust — parse_rust_imports (text-based: strips "use "/";" from whole node).
 *
 * The whole `use` text is the module_path, so grouped and aliased forms are
 * matched as substrings.
 * ═══════════════════════════════════════════════════════════════════════════ */

static const import_case_t rust_cases[] = {
    /* simple use */
    { CBM_LANG_RUST, "a.rs",
      "use std::collections::HashMap;\nfn main() {}\n",
      {"std::collections::HashMap", NULL}, 1, "rust_simple" },

    /* crate-root use */
    { CBM_LANG_RUST, "b.rs",
      "use crate::config::Config;\nfn main() {}\n",
      {"crate::config::Config", NULL}, 1, "rust_crate_root" },

    /* self-reference in braces */
    { CBM_LANG_RUST, "c.rs",
      "use std::io::{self, Write};\nfn main() {}\n",
      {"std::io", NULL}, 1, "rust_grouped_self_write" },

    /* braced multi-item */
    { CBM_LANG_RUST, "d.rs",
      "use std::sync::{Arc, Mutex, RwLock};\nfn main() {}\n",
      {"std::sync", NULL}, 1, "rust_grouped_3" },

    /* wildcard glob */
    { CBM_LANG_RUST, "e.rs",
      "use std::prelude::v1::*;\nfn main() {}\n",
      {"std::prelude", NULL}, 1, "rust_glob" },

    /* alias rename */
    { CBM_LANG_RUST, "f.rs",
      "use std::collections::HashMap as Map;\nfn main() {}\n",
      {"std::collections::HashMap", NULL}, 1, "rust_alias" },

    /* external crate */
    { CBM_LANG_RUST, "g.rs",
      "use serde::{Serialize, Deserialize};\nfn main() {}\n",
      {"serde", NULL}, 1, "rust_serde_grouped" },

    /* super:: relative */
    { CBM_LANG_RUST, "h.rs",
      "use super::utils::helper;\nfn main() {}\n",
      {"super::utils::helper", NULL}, 1, "rust_super" },

    /* multiple use statements */
    { CBM_LANG_RUST, "i.rs",
      "use std::fs;\nuse std::io::Read;\nuse std::path::PathBuf;\nfn main() {}\n",
      {"std::fs", "std::io::Read", "std::path::PathBuf", NULL}, 3, "rust_multi" },

    /* nested braces */
    { CBM_LANG_RUST, "j.rs",
      "use std::{collections::HashMap, io::{BufRead, BufReader}};\nfn main() {}\n",
      {"std::", NULL}, 1, "rust_nested_braces" },

    /* tokio async */
    { CBM_LANG_RUST, "k.rs",
      "use tokio::runtime::Runtime;\nuse tokio::sync::mpsc;\nfn main() {}\n",
      {"tokio::runtime::Runtime", "tokio::sync::mpsc", NULL}, 2, "rust_tokio" },

    /* pub use (re-export) */
    { CBM_LANG_RUST, "l.rs",
      "pub use crate::error::Error;\nfn main() {}\n",
      {"crate::error::Error", NULL}, 1, "rust_pub_use" },

    /* std + external + crate mix */
    { CBM_LANG_RUST, "m.rs",
      "use std::fmt;\nuse log::info;\nuse crate::db::Database;\nfn main() {}\n",
      {"std::fmt", "log::info", "crate::db::Database", NULL}, 3, "rust_mixed" },

    /* deeply nested path */
    { CBM_LANG_RUST, "n.rs",
      "use actix_web::web::{Data, Json, Path};\nfn main() {}\n",
      {"actix_web::web", NULL}, 1, "rust_actix" },

    /* use inside function body — may not be at root cursor level */
    { CBM_LANG_RUST, "o.rs",
      "fn main() {\n    use std::collections::BTreeMap;\n    let _ = BTreeMap::<i32,i32>::new();\n}\n",
      {NULL}, 0, "rust_use_in_fn" },  /* count may be 0 (root-only scan) — no assert */
};

TEST(rust_import_table) {
    int failures = run_cases(rust_cases, (int)(sizeof(rust_cases)/sizeof(rust_cases[0])));
    if (failures > 0) {
        printf("  %d rust import case(s) failed\n", failures);
        return 1;
    }
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════════
 * C# — parse_generic_imports("using_directive") → generic_import_from_text.
 *
 * generic_import_from_text strips the first word ("using") and trailing ";".
 * So "using System.Collections.Generic;" → module_path="System.Collections.Generic".
 * Alias form "using F = System.IO.File;" → module_path="F = System.IO.File"
 *   (includes "F = " prefix — has_import("System.IO.File") STILL matches as
 *    substring, so alias cases may be GREEN at the module_path level).
 * Static using "using static System.Math;" → module_path="static System.Math"
 *   — has_import("System.Math") matches as substring → GREEN.
 * ═══════════════════════════════════════════════════════════════════════════ */

static const import_case_t csharp_cases[] = {
    /* simple namespace */
    { CBM_LANG_CSHARP, "A.cs",
      "using System;\npublic class A {}\n",
      {"System", NULL}, 1, "cs_simple" },

    /* nested namespace */
    { CBM_LANG_CSHARP, "B.cs",
      "using System.Collections.Generic;\npublic class B {}\n",
      {"System.Collections.Generic", NULL}, 1, "cs_nested" },

    /* static using */
    { CBM_LANG_CSHARP, "C.cs",
      "using static System.Math;\npublic class C {}\n",
      {"System.Math", NULL}, 1, "cs_static" },

    /* alias using */
    { CBM_LANG_CSHARP, "D.cs",
      "using F = System.IO.File;\npublic class D {}\n",
      {"System.IO.File", NULL}, 1, "cs_alias" },

    /* multiple usings */
    { CBM_LANG_CSHARP, "E.cs",
      "using System;\nusing System.IO;\nusing System.Text;\nusing System.Linq;\n"
      "public class E {}\n",
      {"System", "System.IO", "System.Text", "System.Linq", NULL}, 4, "cs_multi" },

    /* LINQ */
    { CBM_LANG_CSHARP, "F.cs",
      "using System.Linq;\nusing System.Collections.Generic;\npublic class F {}\n",
      {"System.Linq", "System.Collections.Generic", NULL}, 2, "cs_linq" },

    /* ASP.NET Core */
    { CBM_LANG_CSHARP, "G.cs",
      "using Microsoft.AspNetCore.Mvc;\nusing Microsoft.AspNetCore.Http;\n"
      "public class G : ControllerBase {}\n",
      {"Microsoft.AspNetCore.Mvc", "Microsoft.AspNetCore.Http", NULL}, 2, "cs_aspnet" },

    /* Entity Framework */
    { CBM_LANG_CSHARP, "H.cs",
      "using Microsoft.EntityFrameworkCore;\nusing System.ComponentModel.DataAnnotations;\n"
      "public class H {}\n",
      {"Microsoft.EntityFrameworkCore", "System.ComponentModel.DataAnnotations", NULL}, 2,
      "cs_ef" },

    /* Newtonsoft.Json */
    { CBM_LANG_CSHARP, "I.cs",
      "using Newtonsoft.Json;\nusing Newtonsoft.Json.Linq;\npublic class I {}\n",
      {"Newtonsoft.Json", NULL}, 2, "cs_json" },

    /* multiple aliases */
    { CBM_LANG_CSHARP, "J.cs",
      "using Dict = System.Collections.Generic.Dictionary<string, int>;\n"
      "using Str = System.String;\npublic class J {}\n",
      {"System.Collections.Generic.Dictionary", "System.String", NULL}, 2, "cs_multi_alias" },

    /* Xunit test */
    { CBM_LANG_CSHARP, "K.cs",
      "using Xunit;\nusing FluentAssertions;\npublic class K {}\n",
      {"Xunit", "FluentAssertions", NULL}, 2, "cs_xunit" },

    /* global using (C# 10+) — may or may not be a using_directive */
    { CBM_LANG_CSHARP, "L.cs",
      "global using System;\nglobal using System.Threading.Tasks;\npublic class L {}\n",
      {"System", "System.Threading.Tasks", NULL}, 2, "cs_global_using" },

    /* mixed: regular, static, alias */
    { CBM_LANG_CSHARP, "M.cs",
      "using System;\nusing static System.Console;\nusing Path = System.IO.Path;\n"
      "public class M {}\n",
      {"System", "System.Console", "System.IO.Path", NULL}, 3, "cs_mixed" },

    /* threading */
    { CBM_LANG_CSHARP, "N.cs",
      "using System.Threading;\nusing System.Threading.Tasks;\nusing System.Threading.Channels;\n"
      "public class N {}\n",
      {"System.Threading", "System.Threading.Tasks", "System.Threading.Channels", NULL}, 3,
      "cs_threading" },

    /* Azure SDK */
    { CBM_LANG_CSHARP, "O.cs",
      "using Azure.Storage.Blobs;\nusing Azure.Identity;\npublic class O {}\n",
      {"Azure.Storage.Blobs", "Azure.Identity", NULL}, 2, "cs_azure" },
};

TEST(csharp_import_table) {
    int failures = run_cases(csharp_cases, (int)(sizeof(csharp_cases)/sizeof(csharp_cases[0])));
    if (failures > 0) {
        printf("  %d csharp import case(s) failed\n", failures);
        return 1;
    }
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Cross-language: zero-import guard.
 *
 * Files with NO import statements should produce imports.count == 0.
 * This ensures the extractors don't fabricate phantom imports.
 * ═══════════════════════════════════════════════════════════════════════════ */

typedef struct {
    CBMLanguage  lang;
    const char  *path;
    const char  *src;
    const char  *label;
} zero_import_case_t;

static const zero_import_case_t zero_cases[] = {
    { CBM_LANG_RUST,       "a.rs",   "fn main() { println!(\"hello\"); }\n",
      "rust_no_imports" },
    { CBM_LANG_CSHARP,     "A.cs",   "public class A { static void Main() {} }\n",
      "cs_no_imports" },
};

TEST(zero_imports_guard) {
    int failures = 0;
    int n = (int)(sizeof(zero_cases)/sizeof(zero_cases[0]));
    for (int i = 0; i < n; i++) {
        const zero_import_case_t *tc = &zero_cases[i];
        CBMFileResult *r = do_extract(tc->src, tc->lang, tc->path);
        if (!r) {
            printf("  FAIL [%s]: NULL result\n", tc->label);
            failures++;
            continue;
        }
        if (r->imports.count != 0) {
            printf("  FAIL [%s]: expected 0 imports, got %d\n",
                   tc->label, r->imports.count);
            failures++;
        }
        cbm_free_result(r);
    }
    if (failures > 0) {
        printf("  %d zero-import guard(s) failed\n", failures);
        return 1;
    }
    PASS();
}

TEST(import_count_rust_exact) {
    /* 3 use declarations at module root */
    CBMFileResult *r = do_extract(
        "use std::fs;\nuse std::io::Read;\nuse std::path::PathBuf;\nfn main() {}\n",
        CBM_LANG_RUST, "a.rs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_EQ(r->imports.count, 3);
    cbm_free_result(r);
    PASS();
}

TEST(import_count_csharp_exact) {
    /* 2 using_directives */
    CBMFileResult *r = do_extract(
        "using System;\nusing System.IO;\npublic class A {}\n",
        CBM_LANG_CSHARP, "A.cs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_EQ(r->imports.count, 2);
    cbm_free_result(r);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Rust: local_name field spot-checks (last segment of path)
 * ═══════════════════════════════════════════════════════════════════════════ */

TEST(rust_local_name_last_segment) {
    CBMFileResult *r = do_extract(
        "use std::collections::HashMap;\nfn main() {}\n",
        CBM_LANG_RUST, "a.rs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GT(r->imports.count, 0);
    /* local_name should be "HashMap" (last segment after "::") */
    ASSERT(imp_local(r, "HashMap"));
    cbm_free_result(r);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════════
 * C#: local_name field spot-check
 * ═══════════════════════════════════════════════════════════════════════════ */

TEST(csharp_local_name_last_segment) {
    CBMFileResult *r = do_extract(
        "using System.Collections.Generic;\npublic class A {}\n",
        CBM_LANG_CSHARP, "A.cs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GT(r->imports.count, 0);
    /* local_name should be "Generic" (last dot-segment) */
    ASSERT(imp_local(r, "Generic"));
    cbm_free_result(r);
    PASS();
}

SUITE(extraction_imports) {
    cbm_init();
    RUN_TEST(rust_import_table);
    RUN_TEST(csharp_import_table);
    RUN_TEST(zero_imports_guard);
    RUN_TEST(import_count_rust_exact);
    RUN_TEST(import_count_csharp_exact);
    RUN_TEST(rust_local_name_last_segment);
    RUN_TEST(csharp_local_name_last_segment);
}
