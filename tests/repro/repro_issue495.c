/*
 * repro_issue495.c — Regression case for issue #495: "cfg-gated twin functions
 * collapse into one node; get_code_snippet returns the inactive branch's body".
 *
 * Two same-named Rust functions under mutually exclusive #[cfg(...)] attributes
 * are variants of ONE definition: they share a qualified name, and the graph
 * keeps one node that lists both spans (test_conditional_variants.c). Extraction
 * must therefore keep both definitions, each with its own signature, decorator
 * and lines — or one branch is lost without a trace.
 */

#include "test_framework.h"
#include "cbm.h"

/* ── Helpers ──────────────────────────────────────────────────────── */

/* Extract a Rust source string and return the raw CBMFileResult.
 * Caller must cbm_free_result() the returned pointer. */
static CBMFileResult *rx(const char *src, const char *proj, const char *path) {
    return cbm_extract_file(src, (int)strlen(src), CBM_LANG_RUST, proj, path, 0, NULL, NULL);
}

/* Count how many defs in r have exactly this label AND name. */
static int count_defs_named(CBMFileResult *r, const char *label, const char *name) {
    int n = 0;
    for (int i = 0; i < r->defs.count; i++) {
        CBMDefinition *d = &r->defs.items[i];
        if (label && (!d->label || strcmp(d->label, label) != 0))
            continue;
        if (name && (!d->name || strcmp(d->name, name) != 0))
            continue;
        n++;
    }
    return n;
}

/* Return the Nth (0-based) def matching label + name, or NULL. */
static CBMDefinition *nth_def_named(CBMFileResult *r, const char *label, const char *name, int nth) {
    int seen = 0;
    for (int i = 0; i < r->defs.count; i++) {
        CBMDefinition *d = &r->defs.items[i];
        if (label && (!d->label || strcmp(d->label, label) != 0))
            continue;
        if (name && (!d->name || strcmp(d->name, name) != 0))
            continue;
        if (seen == nth)
            return d;
        seen++;
    }
    return NULL;
}

/* ── Test ─────────────────────────────────────────────────────────── */

TEST(repro_issue495_cfg_gated_twins_are_variants) {
    static const char *src =
        "#[cfg(feature = \"rag-pdf\")]\n"
        "fn try_extract_pdf_text(bytes: &[u8]) -> Option<String> {\n"
        "    if bytes.is_empty() { return None; }\n"
        "    Some(String::new())\n"
        "}\n"
        "\n"
        "#[cfg(not(feature = \"rag-pdf\"))]\n"
        "fn try_extract_pdf_text(_bytes: &[u8]) -> Option<String> { None }\n";

    CBMFileResult *r = rx(src, "t", "src.rs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);

    /* Tree-sitter sees both function_item nodes; both must be emitted. */
    ASSERT_EQ(count_defs_named(r, "Function", "try_extract_pdf_text"), 2);
    CBMDefinition *real_def = nth_def_named(r, "Function", "try_extract_pdf_text", 0);
    CBMDefinition *stub_def = nth_def_named(r, "Function", "try_extract_pdf_text", 1);
    ASSERT_NOT_NULL(real_def);
    ASSERT_NOT_NULL(stub_def);

    /* One identity ... */
    ASSERT_STR_EQ(real_def->qualified_name, stub_def->qualified_name);

    /* ... with each branch's own signature, decorator and lines. */
    ASSERT_STR_EQ(real_def->signature, "(bytes: &[u8])");
    ASSERT_STR_EQ(stub_def->signature, "(_bytes: &[u8])");
    ASSERT_NOT_NULL(real_def->decorators);
    ASSERT_NOT_NULL(stub_def->decorators);
    ASSERT_STR_EQ(real_def->decorators[0], "#[cfg(feature = \"rag-pdf\")]");
    ASSERT_STR_EQ(stub_def->decorators[0], "#[cfg(not(feature = \"rag-pdf\"))]");
    ASSERT_EQ(real_def->start_line, 2);
    ASSERT_EQ(real_def->end_line, 5);
    ASSERT_EQ(stub_def->start_line, 8);
    ASSERT_EQ(stub_def->end_line, 8);

    cbm_free_result(r);
    PASS();
}

/* ── Suite ────────────────────────────────────────────────────────── */
SUITE(repro_issue495) {
    RUN_TEST(repro_issue495_cfg_gated_twins_are_variants);
}
