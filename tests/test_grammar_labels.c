/*
 * test_grammar_labels.c — Per-grammar node-type LABEL golden snapshot.
 *
 * For every supported grammar, snapshot the deterministic node-type-label
 * histogram that cbm_extract_file() produces for the shared fixture (e.g.
 * "Class:1,Function:2,Module:1"). Asserting the histogram stays fixed catches
 * ANY future change to how a grammar's constructs are labeled — e.g. a class
 * silently downgraded to a Function, a lost Method, or a new spurious node.
 *
 * Node counts are deterministic (unlike edge counts), so an exact histogram
 * golden is stable. Labels come from CBMDefinition.label assigned during
 * extraction (the same labels that become graph-node labels downstream).
 *
 * Capture workflow: a grammar with no golden row prints a `[LABEL-CAPTURE]`
 * line and fails; copy those lines into LABEL_GOLDENS, then the test asserts.
 */
#include "test_framework.h"
#include "cbm.h"
#include "grammar_cases.h"

#include <stdlib.h>
#include <string.h>

/* Build a sorted "Label:count,Label:count" histogram of a result's def labels
 * (includes the always-emitted Module node). Deterministic + stable. */
static void label_histogram(CBMFileResult *r, char *out, size_t out_sz) {
    /* Collect distinct labels + counts (small N — linear scan is fine). */
    enum { MAXL = 32 };
    const char *labels[MAXL];
    int counts[MAXL];
    int nl = 0;
    for (int i = 0; i < r->defs.count; i++) {
        const char *l = r->defs.items[i].label ? r->defs.items[i].label : "(null)";
        int j = 0;
        for (; j < nl; j++) {
            if (strcmp(labels[j], l) == 0) {
                counts[j]++;
                break;
            }
        }
        if (j == nl && nl < MAXL) {
            labels[nl] = l;
            counts[nl] = 1;
            nl++;
        }
    }
    /* Insertion sort labels alphabetically for a canonical string. */
    for (int i = 1; i < nl; i++) {
        const char *lk = labels[i];
        int ck = counts[i];
        int j = i - 1;
        while (j >= 0 && strcmp(labels[j], lk) > 0) {
            labels[j + 1] = labels[j];
            counts[j + 1] = counts[j];
            j--;
        }
        labels[j + 1] = lk;
        counts[j + 1] = ck;
    }
    out[0] = '\0';
    size_t used = 0;
    for (int i = 0; i < nl; i++) {
        int w = snprintf(out + used, out_sz - used, "%s%s:%d", i ? "," : "", labels[i], counts[i]);
        if (w < 0 || (size_t)w >= out_sz - used) {
            break;
        }
        used += (size_t)w;
    }
}

typedef struct {
    const char *name;
    const char *hist;
} LabelGolden;

/* Golden node-type-label histograms — captured from the current (correct)
 * extractor output. A mismatch = a labeling regression for that grammar.
 * (Populated from [LABEL-CAPTURE] output; see header.) */
static const LabelGolden LABEL_GOLDENS[] = {
    {"c", "Function:2,Module:1"},
    {"cpp", "Class:1,Function:1,Module:1"},
    {"rust", "Function:1,Module:1,Struct:1"},
    {"c_sharp", "Class:1,Method:1,Module:1"},
    {"csharp_extension_declaration", "Class:1,Method:1,Module:1"},
    {NULL, NULL},
};

static const char *golden_for(const char *name) {
    for (int i = 0; LABEL_GOLDENS[i].name; i++) {
        if (strcmp(LABEL_GOLDENS[i].name, name) == 0) {
            return LABEL_GOLDENS[i].hist;
        }
    }
    return NULL;
}

TEST(grammar_label_goldens) {
    int n = (int)CBM_GRAMMAR_CASES_COUNT;
    int failures = 0;
    int missing = 0;
    for (int i = 0; i < n; i++) {
        const GrammarCase *c = &CBM_GRAMMAR_CASES[i];
        CBMFileResult *r =
            cbm_extract_file(c->src, (int)strlen(c->src), c->lang, "lbl", c->path, 0, NULL, NULL);
        if (!r) {
            fprintf(stderr, "  [LABEL] %-14s extract returned NULL\n", c->name);
            failures++;
            continue;
        }
        char hist[256];
        label_histogram(r, hist, sizeof(hist));
        cbm_free_result(r);

        const char *golden = golden_for(c->name);
        if (!golden) {
            fprintf(stderr, "  [LABEL-CAPTURE] {\"%s\", \"%s\"},\n", c->name, hist);
            missing++;
        } else if (strcmp(golden, hist) != 0) {
            fprintf(stderr, "  [LABEL] %-14s MISMATCH golden=[%s] actual=[%s]\n", c->name, golden,
                    hist);
            failures++;
        }
    }
    if (missing > 0) {
        fprintf(stderr,
                "  [LABEL] %d grammar(s) missing a golden — copy the [LABEL-CAPTURE] lines "
                "into LABEL_GOLDENS\n",
                missing);
    }
    ASSERT_EQ(failures, 0);
    ASSERT_EQ(missing, 0);
    PASS();
}

SUITE(grammar_labels) {
    RUN_TEST(grammar_label_goldens);
}
