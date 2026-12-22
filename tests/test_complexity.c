/*
 * test_complexity.c — Complexity guard: superlinearity detection at tiny input
 *                     sizes, gated on DETERMINISTIC work counters — never time.
 *
 * Why this suite exists: an indexing regression was a files×corpus_defs
 * coupling in cross-file LSP (#1669), and nothing in CI could see an O(n^2)
 * forming. This suite makes that class of bug fail a unit test.
 *
 * Method — replicated independent modules:
 *   Build a synthetic corpus of k INDEPENDENT module copies per language
 *   (module i never references module j). Then every extensive quantity —
 *   nodes, edges, and Σ per-file work — MUST grow linearly in k. Run the full
 *   in-process pipeline at k and 2k and assert counter RATIOS:
 *
 *       linear pipeline    ratio ≈ 2      (gate: within [lo, hi])
 *       files×corpus bug   ratio ≈ 4      (per-file work itself grows with k)
 *
 * Determinism doctrine (O9): a verdict must be a pure function of
 * (code, input). Work counters are sums over per-file work and do not depend
 * on scheduling; wall time does. Therefore ONLY counters gate.
 */
#include "test_framework.h"
#include "test_helpers.h"

#include "cbm.h"
#include "discover/discover.h"
#include "lang_specs.h"
#include "lsp/lsp_name_rows.h"
#include "lsp/lsp_work.h"
#include "lsp/type_registry.h"
#include "pipeline/pass_lsp_cross.h"
#include "pipeline/pipeline.h"
#include "pipeline/pipeline_internal.h"
#include "resolve_stats.h"
#include "store/store.h"
#include "tree_sitter/api.h"

#include <sqlite3.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── Corpus scale ──────────────────────────────────────────────────────
 * Small on purpose: the gate reads exponents from ratios, not magnitudes.
 * K_BASE modules vs 2*K_BASE modules, CX_FILES_PER_MOD files each, per
 * language. */
enum {
    CX_K_BASE = 3,
    CX_FILES_PER_MOD = 5,
    /* The pipeline resolves sequentially below MIN_FILES_FOR_PARALLEL (50
     * files, pipeline.c) and that path builds no shared registries — so both
     * legs of every corpus pair must exceed it or the gates measure the wrong
     * code path. */
    CX_BIGPKG_FILES_PER_K = 20,
    CX_PATH = 1200,
};

/* Linear growth bounds for a 2x input doubling. Fixed structural overhead
 * (Project/root nodes) pulls node ratios slightly under 2; template boundary
 * effects push edge ratios slightly around 2. A files×corpus coupling lands
 * at ~4 — far outside. */
#define CX_RATIO_LO 1.45
#define CX_RATIO_HI 2.75

/* ── Language templates ────────────────────────────────────────────────
 * Each emitter writes file j of module m. chain<j> calls val<j> of its own file
 * and val<j-1> of the previous file of the SAME module (cross-file resolution
 * work); modules never reference each other (independence — the property the
 * linearity gate rests on). */

static void cx_emit_c(FILE *f, int m, int j) {
    if (j > 0) {
        fprintf(f, "int m%d_val%d(int x);\n\n", m, j - 1);
    }
    fprintf(f, "int m%d_val%d(int x) {\n    return x + %d;\n}\n\n", m, j, j);
    fprintf(f, "int m%d_chain%d(void) {\n    return m%d_val%d(1) + m%d_val%d(2);\n}\n", m, j, m,
            j > 0 ? j - 1 : 0, m, j);
}

/* The class name carries the module number: a method call on a class of the same
 * name in another namespace goes to whichever was indexed first. */
static void cx_emit_cpp(FILE *f, int m, int j) {
    fprintf(f, "#pragma once\n");
    if (j > 0) {
        fprintf(f, "#include \"f%d.h\"\n", j - 1);
    }
    fprintf(f, "\nnamespace mod%d {\n\nstruct M%dC%d {\n", m, m, j);
    fprintf(f, "    int val%d(int x) {\n        return x + %d;\n    }\n", j, j);
    fprintf(f, "    int chain%d() {\n", j);
    if (j > 0) {
        fprintf(f, "        M%dC%d prev;\n        return prev.val%d(1) + val%d(2);\n", m, j - 1,
                j - 1, j);
    } else {
        fprintf(f, "        return val0(2);\n");
    }
    fprintf(f, "    }\n};\n\n}\n");
}

static void cx_emit_csharp(FILE *f, int m, int j) {
    fprintf(f, "namespace Mod%d {\n\npublic class C%d {\n", m, j);
    fprintf(f, "    public int val%d(int x) {\n        return x + %d;\n    }\n", j, j);
    fprintf(f, "    public int chain%d() {\n", j);
    if (j > 0) {
        fprintf(f, "        C%d prev = new C%d();\n", j - 1, j - 1);
        fprintf(f, "        return prev.val%d(1) + val%d(2);\n", j - 1, j);
    } else {
        fprintf(f, "        return val0(2);\n");
    }
    fprintf(f, "    }\n}\n\n}\n");
}

static void cx_emit_rust(FILE *f, int m, int j) {
    if (j == 0) { /* f0 is the crate root */
        for (int i = 1; i < CX_FILES_PER_MOD; i++) {
            fprintf(f, "pub mod f%d;\n", i);
        }
        fprintf(f, "\n");
    } else {
        fprintf(f, "use crate::%s%.0d%sval%d;\n\n", j > 1 ? "f" : "", j > 1 ? j - 1 : 0,
                j > 1 ? "::" : "", j - 1);
    }
    (void)m;
    fprintf(f, "pub fn val%d(x: i32) -> i32 {\n    x + %d\n}\n\n", j, j);
    fprintf(f, "pub fn chain%d() -> i32 {\n    val%d(1) + val%d(2)\n}\n", j, j > 0 ? j - 1 : 0,
            j);
}

typedef struct {
    const char *dirname; /* corpus subdir, doubles as the per-language scope */
    const char *name;    /* file name: %d is j */
    void (*emit)(FILE *f, int m, int j);
} CxTemplate;

static const CxTemplate CX_TEMPLATES[] = {
    {"csrc", "f%d.c", cx_emit_c},
    {"cppsrc", "f%d.h", cx_emit_cpp},
    {"cssrc", "C%d.cs", cx_emit_csharp},
    {"rssrc", "src/f%d.rs", cx_emit_rust},
};
enum { CX_TEMPLATE_COUNT = sizeof(CX_TEMPLATES) / sizeof(CX_TEMPLATES[0]) };

/* ── Corpus builders ─────────────────────────────────────────────────── */

static int cx_build_corpus(const char *root, int k_modules) {
    char dir[CX_PATH / 2];
    char path[CX_PATH];
    char name[64];
    for (int t = 0; t < CX_TEMPLATE_COUNT; t++) {
        const CxTemplate *tp = &CX_TEMPLATES[t];
        for (int m = 0; m < k_modules; m++) {
            snprintf(dir, sizeof(dir), "%s/%s/mod%d", root, tp->dirname, m);
            if (tp->emit == cx_emit_rust) {
                char manifest[128];
                snprintf(path, sizeof(path), "%s/Cargo.toml", dir);
                snprintf(manifest, sizeof(manifest),
                         "[package]\nname = \"mod%d\"\nversion = \"0.1.0\"\n\n"
                         "[lib]\npath = \"src/f0.rs\"\n",
                         m);
                if (th_write_file(path, manifest) != 0) {
                    return -1;
                }
            }
            for (int j = 0; j < CX_FILES_PER_MOD; j++) {
                snprintf(name, sizeof(name), tp->name, j);
                snprintf(path, sizeof(path), "%s/%s", dir, name);
                if (th_write_file(path, "") != 0) { /* creates the directory */
                    return -1;
                }
                FILE *f = cbm_fopen(path, "wb");
                if (!f) {
                    return -1;
                }
                tp->emit(f, m, j);
                fclose(f);
            }
        }
    }
    return 0;
}

/* Corpus shape #2 — the growing shared namespace. Real repositories concentrate
 * files in a few large namespaces. A per-file registry build scoped to the
 * file's namespace pays namespace-size per file, which fully independent modules
 * cannot show (#1669). C, C++ and C# only: they resolve against one shared
 * registry. Rust builds its shared registry on first use, and there the counter
 * charges the whole def list to every file although nothing is built. */
static int cx_build_bigpkg(const char *root, int k) {
    char path[CX_PATH];
    char text[512];
    int files = k * CX_BIGPKG_FILES_PER_K;
    for (int j = 0; j < files; j++) {
        int p = j > 0 ? j - 1 : files; /* file 0 calls a class nothing declares */
        snprintf(text, sizeof(text),
                 "namespace BigPkg {\n\npublic class B%d {\n    public int val%d(int x) {\n"
                 "        return x + %d;\n    }\n    public int chain%d() {\n"
                 "        B%d prev = new B%d();\n        return prev.val%d(1);\n    }\n}\n\n}\n",
                 j, j, j, j, p, p, p);
        snprintf(path, sizeof(path), "%s/cssrc/B%d.cs", root, j);
        if (th_write_file(path, text) != 0) {
            return -1;
        }
        snprintf(text, sizeof(text),
                 "#include \"b%d.h\"\n\nnamespace bigpkg {\n\nstruct B%d {\n"
                 "    int val%d(int x) {\n        return x + %d;\n    }\n    int chain%d() {\n"
                 "        B%d prev;\n        return prev.val%d(1);\n    }\n};\n\n}\n",
                 p, j, j, j, j, p, p);
        snprintf(path, sizeof(path), "%s/cppsrc/b%d.h", root, j);
        if (th_write_file(path, text) != 0) {
            return -1;
        }
        snprintf(text, sizeof(text),
                 "int b_val%d(int x);\n\nint b_val%d(int x) {\n    return x + %d;\n}\n\n"
                 "int b_chain%d(void) {\n    return b_val%d(1);\n}\n",
                 p, j, j, j, p);
        snprintf(path, sizeof(path), "%s/csrc/b%d.c", root, j);
        if (th_write_file(path, text) != 0) {
            return -1;
        }
    }
    return 0;
}

/* ── Metrics ─────────────────────────────────────────────────────────── */

typedef struct {
    int nodes;
    int edges;
    int lang_nodes[CX_TEMPLATE_COUNT];
    int cross_calls[CX_TEMPLATE_COUNT]; /* CALLS chain<j> -> val<j-1>, another file */
    int foreign_calls[CX_TEMPLATE_COUNT]; /* CALLS into another module copy */
    uint64_t perfile_defs;              /* Σ defs registered by per-file registry builds */
    int errors;
} CxMetrics;

/* One integer from SQL; ?1 is `scope` with a trailing '%'. -1 on failure. */
static int cx_count(cbm_store_t *store, const char *sql, const char *scope) {
    char like[128];
    snprintf(like, sizeof(like), "%s/%%", scope);
    sqlite3_stmt *stmt = NULL;
    int count = -1;
    if (sqlite3_prepare_v2(cbm_store_get_db(store), sql, -1, &stmt, NULL) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 1, like, -1, SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_step(stmt) == SQLITE_ROW) {
        count = sqlite3_column_int(stmt, 0);
    }
    sqlite3_finalize(stmt);
    return count;
}

static int cx_run(const char *root, const char *db_path, CxMetrics *out) {
    memset(out, 0, sizeof(*out));
    uint64_t before = 0;
    uint64_t after = 0;
    cbm_pxc_filter_stats(&before, NULL, NULL, NULL);
    cbm_pipeline_t *p = cbm_pipeline_new(root, db_path, CBM_MODE_FULL);
    if (!p) {
        return -1;
    }
    int rc = cbm_pipeline_run(p);
    cbm_pipeline_get_file_errors(p, NULL, &out->errors);
    char project[512];
    snprintf(project, sizeof(project), "%s", cbm_pipeline_project_name(p));
    cbm_pipeline_free(p);
    if (rc != 0) {
        return rc;
    }
    cbm_pxc_filter_stats(&after, NULL, NULL, NULL);
    out->perfile_defs = after - before;

    cbm_store_t *s = cbm_store_open_path(db_path);
    if (!s) {
        return -1;
    }
    out->nodes = cbm_store_count_nodes(s, project);
    out->edges = cbm_store_count_edges(s, project);
    for (int t = 0; t < CX_TEMPLATE_COUNT; t++) {
        const char *dir = CX_TEMPLATES[t].dirname;
        out->lang_nodes[t] =
            cx_count(s, "SELECT COUNT(*) FROM nodes WHERE file_path LIKE ?1", dir);
        out->cross_calls[t] = cx_count(
            s,
            "SELECT COUNT(*) FROM edges e JOIN nodes s ON s.id = e.source_id "
            "JOIN nodes t ON t.id = e.target_id WHERE e.type = 'CALLS' AND s.file_path LIKE ?1 "
            "AND s.name GLOB '*chain*' AND t.name GLOB '*val*' AND s.file_path <> t.file_path",
            dir);
        out->foreign_calls[t] = cx_count(
            s,
            "SELECT COUNT(*) FROM edges e JOIN nodes s ON s.id = e.source_id "
            "JOIN nodes t ON t.id = e.target_id WHERE e.type = 'CALLS' AND s.file_path LIKE ?1 "
            "AND substr(s.file_path, 1, instr(s.file_path, '/mod') + 5) <> "
            "substr(t.file_path, 1, instr(t.file_path, '/mod') + 5)",
            dir);
    }
    cbm_store_close(s);
    return 0;
}

static double cx_ratio(double num, double den) {
    return den > 0.0 ? num / den : 0.0;
}

typedef int (*CxCorpusBuilder)(const char *root, int k);

/* Build one corpus shape at k and 2k in two fresh temp dirs, run the pipeline
 * on both, and remove both dirs before returning. */
static int cx_measure(CxCorpusBuilder build, CxMetrics *out_a, CxMetrics *out_b) {
    CxMetrics *out[2] = {out_a, out_b};
    int rc = 0;
    for (int i = 0; i < 2 && rc == 0; i++) {
        const char *made = th_mktempdir("cbm_cx");
        if (!made) {
            return -1;
        }
        char root[256];
        char db[300];
        snprintf(root, sizeof(root), "%s", made);
        snprintf(db, sizeof(db), "%s/cx.db", root);
        rc = build(root, CX_K_BASE * (i + 1));
        if (rc == 0) {
            rc = cx_run(root, db, out[i]);
        }
        th_cleanup(root);
    }
    return rc;
}

/* Shared by the tests of the replicated corpus. */
static CxMetrics g_cx_base;
static CxMetrics g_cx_doubled;

static int cx_measure_pair(void) {
    static bool measured = false;
    if (!measured && cx_measure(cx_build_corpus, &g_cx_base, &g_cx_doubled) != 0) {
        return -1;
    }
    measured = true;
    return 0;
}

/* ── Tests ───────────────────────────────────────────────────────────── */

/* The flagship gate. Independent module copies ⇒ every extensive quantity must
 * scale linearly in the copy count. */
TEST(complexity_replicated_modules_scale_linearly) {
    if (cx_measure_pair() != 0) {
        FAIL("failed to build/run the complexity corpus pair");
    }
    const CxMetrics *a = &g_cx_base;
    const CxMetrics *b = &g_cx_doubled;

    /* Sanity: the corpus is real. */
    ASSERT_EQ(a->errors, 0);
    ASSERT_EQ(b->errors, 0);
    ASSERT_GT(a->nodes, 50);
    ASSERT_GT(a->edges, 20);

    double node_r = cx_ratio(b->nodes, a->nodes);
    double edge_r = cx_ratio(b->edges, a->edges);
    printf("    nodes %d -> %d (ratio %.2f)  edges %d -> %d (ratio %.2f)\n", a->nodes, b->nodes,
           node_r, a->edges, b->edges, edge_r);
    ASSERT_TRUE(node_r >= CX_RATIO_LO && node_r <= CX_RATIO_HI);
    ASSERT_TRUE(edge_r >= CX_RATIO_LO && edge_r <= CX_RATIO_HI);

    for (int t = 0; t < CX_TEMPLATE_COUNT; t++) {
        ASSERT_GT(a->lang_nodes[t], 0);
        double lr = cx_ratio(b->lang_nodes[t], a->lang_nodes[t]);
        printf("    %-8s nodes %d -> %d (ratio %.2f)  cross-file calls %d -> %d"
               "  foreign %d -> %d\n",
               CX_TEMPLATES[t].dirname, a->lang_nodes[t], b->lang_nodes[t], lr, a->cross_calls[t],
               b->cross_calls[t], a->foreign_calls[t], b->foreign_calls[t]);
        ASSERT_TRUE(lr >= CX_RATIO_LO && lr <= CX_RATIO_HI);
        /* Positive control: the guard must not pass by dropping calls. */
        ASSERT_EQ(a->cross_calls[t], CX_K_BASE * (CX_FILES_PER_MOD - 1));
        ASSERT_EQ(b->cross_calls[t], 2 * CX_K_BASE * (CX_FILES_PER_MOD - 1));
        ASSERT_EQ(a->foreign_calls[t], 0);
        ASSERT_EQ(b->foreign_calls[t], 0);
    }
    PASS();
}

/* One growing namespace instead of independent modules. Nodes and edges must
 * still be linear in file count, and no file may build a registry of its own:
 * that work tracked the corpus share of a file, files×corpus in total (#1669). */
TEST(complexity_shared_package_growth_stays_linear) {
    CxMetrics a;
    CxMetrics b;
    if (cx_measure(cx_build_bigpkg, &a, &b) != 0) {
        FAIL("failed to build/run the big-package corpus pair");
    }
    double node_r = cx_ratio(b.nodes, a.nodes);
    double edge_r = cx_ratio(b.edges, a.edges);
    printf("    nodes %d -> %d (ratio %.2f)  edges %d -> %d (ratio %.2f)\n", a.nodes, b.nodes,
           node_r, a.edges, b.edges, edge_r);
    ASSERT_GT(a.nodes, 30);
    ASSERT_TRUE(node_r >= CX_RATIO_LO && node_r <= CX_RATIO_HI);
    ASSERT_TRUE(edge_r >= CX_RATIO_LO && edge_r <= CX_RATIO_HI);
    for (int t = 0; t < CX_TEMPLATE_COUNT; t++) {
        if (CX_TEMPLATES[t].emit == cx_emit_rust) {
            continue;
        }
        /* Every file but the first reaches the class of the previous one. */
        ASSERT_EQ(a.cross_calls[t], CX_K_BASE * CX_BIGPKG_FILES_PER_K - 1);
        ASSERT_EQ(b.cross_calls[t], 2 * CX_K_BASE * CX_BIGPKG_FILES_PER_K - 1);
    }
    ASSERT_EQ(a.perfile_defs, 0);
    ASSERT_EQ(b.perfile_defs, 0);
    PASS();
}

/* ── Lexer work in error recovery (#2176) ──────────────────────────────
 * tree-sitter lexes an unparseable stretch by retrying at every byte with
 * every external token marked valid. An external scanner that then searches to
 * the end of the file for a closing token costs O(stretch) per byte, O(n^2) per
 * file, all inside lexing where the parse budget's progress callback never
 * runs. Work is counted as the bytes the lexer pulls through a chunked TSInput:
 * a pure function of (grammar, input), independent of speed. */
enum { CX_LEX_CHUNK = 64, CX_LEX_BASE_BYTES = 4096 };

typedef struct {
    const char *src;
    uint32_t len;
    uint64_t bytes_pulled;
} CxLexInput;

static const char *cx_lex_read(void *payload, uint32_t byte_index, TSPoint position,
                               uint32_t *bytes_read) {
    (void)position;
    CxLexInput *in = (CxLexInput *)payload;
    if (byte_index >= in->len) {
        *bytes_read = 0;
        return "";
    }
    uint32_t n = in->len - byte_index;
    if (n > CX_LEX_CHUNK) {
        n = CX_LEX_CHUNK;
    }
    in->bytes_pulled += n;
    *bytes_read = n;
    return in->src + byte_index;
}

/* Bytes pulled while parsing `len` bytes of repeated `fill`; 0 on failure. */
static uint64_t cx_lex_work(CBMLanguage language, const char *fill, uint32_t len) {
    char *src = malloc(len);
    TSParser *parser = ts_parser_new();
    uint64_t work = 0;
    if (src && parser && ts_parser_set_language(parser, cbm_ts_language(language))) {
        size_t unit = strlen(fill);
        for (uint32_t i = 0; i < len; i++) {
            src[i] = fill[i % unit];
        }
        CxLexInput in = {src, len, 0};
        TSInput input = {&in, cx_lex_read, TSInputEncodingUTF8, NULL};
        TSTree *tree = ts_parser_parse(parser, NULL, input);
        if (tree) {
            work = in.bytes_pulled;
            ts_tree_delete(tree);
        }
    }
    if (parser) {
        ts_parser_delete(parser);
    }
    free(src);
    return work;
}

TEST(complexity_error_recovery_lexing_is_linear) {
    /* Bytes of a binary file, plain text no language parses, and the characters
     * the external scanners of C++, C# and Rust start on. */
    static const char *const fills[] = {"\xff", "~", "\"", "`", "R", "$", "r#", "{", "/*", "'"};
    static const CBMLanguage langs[] = {CBM_LANG_C, CBM_LANG_CPP, CBM_LANG_CSHARP, CBM_LANG_RUST};
    for (size_t l = 0; l < sizeof(langs) / sizeof(langs[0]); l++) {
        for (size_t i = 0; i < sizeof(fills) / sizeof(fills[0]); i++) {
            uint64_t base = cx_lex_work(langs[l], fills[i], CX_LEX_BASE_BYTES);
            uint64_t doubled = cx_lex_work(langs[l], fills[i], 2 * CX_LEX_BASE_BYTES);
            double r = cx_ratio((double)doubled, (double)base);
            if (!(r <= CX_RATIO_HI)) {
                printf("    %s, fill \"%s\": lexer bytes %llu -> %llu, ratio %.2f\n",
                       cbm_language_name(langs[l]), fills[i], (unsigned long long)base,
                       (unsigned long long)doubled, r);
            }
            /* Non-vacuous: the lexer must at least have read the input once. */
            ASSERT_GTE(base, (uint64_t)CX_LEX_BASE_BYTES);
            ASSERT_TRUE(r >= CX_RATIO_LO && r <= CX_RATIO_HI);
        }
    }
    PASS();
}

/* ── One file's extraction, counted ────────────────────────────────────
 * A shape is a head, CX_BINDING_LINES generated rows and a tail. It is
 * extracted in-process with a work sink bound (resolve_stats.h), then again
 * with twice the rows, so a counter speaks for that one file and nothing else:
 * linear work grows about 2x, a scan per row about 4x. */
enum { CX_BINDING_LINES = 1500, CX_BINDING_LINE_ROOM = 128 };

typedef const char *(*CxLineFn)(char *out, size_t cap, int i);

static char *cx_lines_text(const char *head, CxLineFn line, const char *tail, int lines) {
    size_t room = strlen(head) + strlen(tail) + (size_t)lines * CX_BINDING_LINE_ROOM + 1;
    char *source = malloc(room);
    if (!source)
        return NULL;
    size_t length = (size_t)snprintf(source, room, "%s", head);
    for (int i = 0; i < lines; i++) {
        char row[CX_BINDING_LINE_ROOM];
        length += (size_t)snprintf(source + length, room - length, "%s", line(row, sizeof(row), i));
    }
    (void)snprintf(source + length, room - length, "%s", tail);
    return source;
}

/* The `stat` work of extracting the shape with `lines` rows; 0 on failure. */
static uint64_t cx_extract_work(CBMLanguage language, const char *path, const char *head,
                                CxLineFn line, const char *tail, int lines,
                                cbm_resolve_stat_t stat) {
    char *source = cx_lines_text(head, line, tail, lines);
    if (!source)
        return 0;
    cbm_resolve_stats_t stats;
    cbm_resolve_stats_reset(&stats);
    cbm_resolve_stats_t *previous = cbm_resolve_stats_bind(&stats);
    CBMFileResult *result =
        cbm_extract_file(source, (int)strlen(source), language, "test", path, 0, NULL, NULL);
    cbm_resolve_stats_bind(previous);
    uint64_t work = result ? cbm_resolve_stats_snapshot(&stats).values[stat] : 0;
    if (result)
        cbm_free_result(result);
    free(source);
    return work;
}

/* Work at twice the rows over work at CX_BINDING_LINES rows; *base gets the latter. */
static double cx_extract_ratio(CBMLanguage language, const char *path, const char *head,
                               CxLineFn line, const char *tail, cbm_resolve_stat_t stat,
                               uint64_t *base) {
    uint64_t first = cx_extract_work(language, path, head, line, tail, CX_BINDING_LINES, stat);
    uint64_t second = cx_extract_work(language, path, head, line, tail, CX_BINDING_LINES * 2, stat);
    double ratio = cx_ratio((double)second, (double)first);
    printf("    %s %s %llu -> %llu (ratio %.2f)\n", path, cbm_resolve_stat_name(stat),
           (unsigned long long)first, (unsigned long long)second, ratio);
    *base = first;
    return ratio;
}

/* Each C# class looked through the file's top level for a file-scoped namespace. */
static const char *cx_line_csharp_class(char *out, size_t cap, int i) {
    snprintf(out, cap, "class C%d { public int X; int F(int a) { return a; } }\n", i);
    return out;
}
TEST(complexity_csharp_namespace_lookup_is_linear) {
    uint64_t base = 0;
    double ratio = cx_extract_ratio(CBM_LANG_CSHARP, "classes.cs", "", cx_line_csharp_class, "",
                                    CBM_RESOLVE_STAT_SYNTAX_CHILD_STEPS, &base);
    ASSERT_GTE(base, (uint64_t)CX_BINDING_LINES);
    ASSERT_TRUE(ratio >= CX_RATIO_LO && ratio <= CX_RATIO_HI);
    PASS();
}

/* A definition's parent comes through a short list of cached children; the wide root has to
 * stay on that list while its narrow children come and go. */
static const char *cx_line_c_documented(char *out, size_t cap, int i) {
    snprintf(out, cap, "/* doc %d */\nstruct S%d {\n    /* field */\n    int a;\n};\n", i, i);
    return out;
}
TEST(complexity_doc_lookup_keeps_a_wide_root_cached) {
    uint64_t base = 0;
    double ratio = cx_extract_ratio(CBM_LANG_C, "structs.c", "", cx_line_c_documented, "",
                                    CBM_RESOLVE_STAT_SYNTAX_CHILD_STEPS, &base);
    ASSERT_GTE(base, (uint64_t)CX_BINDING_LINES);
    ASSERT_TRUE(ratio >= CX_RATIO_LO && ratio <= CX_RATIO_HI);
    PASS();
}

/* Each struct's fields fold into one text, and each struct used to scan the file's defs. */
static const char *cx_line_cpp_struct(char *out, size_t cap, int i) {
    snprintf(out, cap, "struct T%d {\n    int a;\n    long b;\n};\n", i);
    return out;
}
static uint64_t cx_field_fold_probes(int lines, int *folded) {
    *folded = 0;
    char *source = cx_lines_text("", cx_line_cpp_struct, "", lines);
    if (!source)
        return 0;
    CBMFileResult *result =
        cbm_extract_file(source, (int)strlen(source), CBM_LANG_CPP, "p", "a.cpp", 0, NULL, NULL);
    uint64_t work = 0;
    if (result) {
        CBMFileResult *cache[] = {result};
        cbm_file_info_t files[] = {{.rel_path = "a.cpp", .language = CBM_LANG_CPP}};
        char *modules[1] = {NULL};
        int starts[2] = {0};
        int count = 0;
        CBMArena arena;
        cbm_arena_init(&arena);
        cbm_resolve_stats_t stats;
        cbm_resolve_stats_reset(&stats);
        cbm_resolve_stats_t *previous = cbm_resolve_stats_bind(&stats);
        CBMLSPDef *defs =
            cbm_pxc_collect_all_defs(NULL, &arena, cache, files, 1, "p", modules, &count, starts);
        cbm_resolve_stats_bind(previous);
        work = cbm_resolve_stats_snapshot(&stats).values[CBM_RESOLVE_STAT_LOOKUP_PROBES];
        for (int i = 0; defs && i < count; i++) {
            if (defs[i].label && !strcmp(defs[i].label, "Class") && defs[i].field_defs &&
                !strcmp(defs[i].field_defs, "a:int|b:long")) {
                (*folded)++;
            }
        }
        free(defs);
        free(modules[0]);
        cbm_arena_destroy(&arena);
        cbm_free_result(result);
    }
    free(source);
    return work;
}
TEST(complexity_struct_field_fold_is_linear) {
    int folded_first = 0;
    int folded_second = 0;
    uint64_t first = cx_field_fold_probes(CX_BINDING_LINES, &folded_first);
    uint64_t second = cx_field_fold_probes(CX_BINDING_LINES * 2, &folded_second);
    double ratio = cx_ratio((double)second, (double)first);
    printf("    struct field fold probes %llu -> %llu (ratio %.2f)\n", (unsigned long long)first,
           (unsigned long long)second, ratio);
    /* Every struct still folds both its fields, in declaration order. */
    ASSERT_EQ(folded_first, CX_BINDING_LINES);
    ASSERT_EQ(folded_second, CX_BINDING_LINES * 2);
    ASSERT_GTE(first, (uint64_t)CX_BINDING_LINES);
    ASSERT_TRUE(ratio >= CX_RATIO_LO && ratio <= CX_RATIO_HI);
    PASS();
}

/* ── Language passes: imports and registrations found by name ───────────
 * Extraction runs the file's own language pass in-process. Its searches of the
 * import table and the registry charge lsp_work.h, one step per row compared or
 * copied, so a pass that searches per definition or per use shows about 4x when
 * the rows double, and one that asks by name about 2x. */
static uint64_t cx_fnv(uint64_t hash, const char *text) {
    for (const char *at = text ? text : "\x01"; *at; at++)
        hash = (hash ^ (unsigned char)*at) * UINT64_C(0x100000001B3);
    return (hash ^ 0xff) * UINT64_C(0x100000001B3);
}

/* What the pass resolved, in order: a change of answer changes this digest. */
static uint64_t cx_resolved_digest(const CBMResolvedCallArray *calls) {
    uint64_t hash = UINT64_C(0xcbf29ce484222325);
    for (int i = 0; i < calls->count; i++) {
        const CBMResolvedCall *call = &calls->items[i];
        char numbers[64];
        snprintf(numbers, sizeof(numbers), "%d:%u:%u:%.3f", (int)call->kind, call->site_start_byte,
                 call->site_end_byte, (double)call->confidence);
        hash = cx_fnv(hash, call->caller_qn);
        hash = cx_fnv(hash, call->callee_qn);
        hash = cx_fnv(hash, call->strategy);
        hash = cx_fnv(hash, call->reason);
        hash = cx_fnv(hash, numbers);
    }
    return hash;
}

static uint64_t cx_lsp_steps_of(CBMLanguage language, const char *path, const char *source,
                                int *resolved, uint64_t *digest) {
    (void)cbm_lsp_work_take();
    CBMFileResult *result =
        cbm_extract_file(source, (int)strlen(source), language, "test", path, 0, NULL, NULL);
    uint64_t work = cbm_lsp_work_take();
    *resolved = result ? result->resolved_calls.count : -1;
    *digest = result ? cx_resolved_digest(&result->resolved_calls) : 0;
    if (!result || result->lsp_skipped)
        work = 0;
    if (result)
        cbm_free_result(result);
    return work;
}

static uint64_t cx_extract_lsp_steps(CBMLanguage language, const char *path, const char *head,
                                     CxLineFn line, const char *tail, int lines, int *resolved,
                                     uint64_t *digest) {
    char *source = cx_lines_text(head, line, tail, lines);
    if (!source)
        return 0;
    uint64_t work = cx_lsp_steps_of(language, path, source, resolved, digest);
    free(source);
    return work;
}

/* Steps at twice the rows over steps at CX_BINDING_LINES rows; *base gets the latter.
 * The resolved rows and their digest are printed so two builds can be compared. */
static double cx_pass_ratio(CBMLanguage language, const char *path, const char *head, CxLineFn line,
                            const char *tail, uint64_t *base) {
    int resolved[2];
    uint64_t digest[2];
    uint64_t first = cx_extract_lsp_steps(language, path, head, line, tail, CX_BINDING_LINES,
                                          &resolved[0], &digest[0]);
    uint64_t second = cx_extract_lsp_steps(language, path, head, line, tail, CX_BINDING_LINES * 2,
                                           &resolved[1], &digest[1]);
    double ratio = cx_ratio((double)second, (double)first);
    printf("    %s lsp steps %llu -> %llu (ratio %.2f); resolved %d/%016llx, %d/%016llx\n", path,
           (unsigned long long)first, (unsigned long long)second, ratio, resolved[0],
           (unsigned long long)digest[0], resolved[1], (unsigned long long)digest[1]);
    *base = first;
    return ratio;
}

/* The table says the same whichever way a name is found. */
TEST(complexity_name_rows_answer_as_a_scan_does) {
    enum { COUNT = 64 };
    const char *names[COUNT];
    char storage[COUNT][8];
    for (int i = 0; i < COUNT; i++) {
        snprintf(storage[i], sizeof(storage[i]), "n%d", i % 7);
        names[i] = i % 11 == 5 ? NULL : storage[i];
    }
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMNameRows rows = {0};
    bool same = true;
    /* Both short of the threshold and past it; the table may grow between questions. */
    for (int count = 1; count <= COUNT; count++) {
        for (int v = 0; v < 8; v++) {
            char name[8];
            snprintf(name, sizeof(name), "n%d", v);
            int expected = -1;
            for (int i = 0; i < count && expected < 0; i++)
                if (names[i] && !strcmp(names[i], name))
                    expected = i;
            same = same && cbm_name_rows_first(&rows, &arena, names, count, name) == expected;
        }
    }
    cbm_arena_destroy(&arena);
    ASSERT_TRUE(same);
    PASS();
}

/* Imports, then a use of each: every use scanned the imports. */
typedef struct {
    CBMLanguage language;
    const char *path, *head, *imported, *middle, *used, *tail;
} CxImportShape;

static uint64_t cx_import_shape_steps(const CxImportShape *shape, int lines, int *resolved,
                                      uint64_t *digest) {
    size_t room = strlen(shape->head) + strlen(shape->middle) + strlen(shape->tail) +
                  (size_t)lines * CX_BINDING_LINE_ROOM * 2 + 1;
    char *source = malloc(room);
    if (!source)
        return 0;
    size_t length = (size_t)snprintf(source, room, "%s", shape->head);
    for (int i = 0; i < lines; i++)
        length += (size_t)snprintf(source + length, room - length, shape->imported, i, i);
    length += (size_t)snprintf(source + length, room - length, "%s", shape->middle);
    for (int i = 0; i < lines; i++)
        length += (size_t)snprintf(source + length, room - length, shape->used, i, i);
    (void)snprintf(source + length, room - length, "%s", shape->tail);
    uint64_t work = cx_lsp_steps_of(shape->language, shape->path, source, resolved, digest);
    free(source);
    return work;
}

static double cx_import_shape_ratio(const CxImportShape *shape, int lines, uint64_t *base) {
    int resolved[2];
    uint64_t digest[2];
    uint64_t first = cx_import_shape_steps(shape, lines, &resolved[0], &digest[0]);
    uint64_t second = cx_import_shape_steps(shape, lines * 2, &resolved[1], &digest[1]);
    double ratio = cx_ratio((double)second, (double)first);
    printf("    %s lsp steps %llu -> %llu (ratio %.2f); resolved %d/%016llx, %d/%016llx\n",
           shape->path, (unsigned long long)first, (unsigned long long)second, ratio, resolved[0],
           (unsigned long long)digest[0], resolved[1], (unsigned long long)digest[1]);
    *base = first;
    return ratio;
}

TEST(complexity_cpp_using_declaration_uses_are_linear) {
    static const CxImportShape shape = {
        CBM_LANG_CPP,     "uses.cpp",   "",   "using m%d::f%d;\n",
        "void run() {\n", "  f%d();\n", "}\n"};
    uint64_t base = 0;
    double ratio = cx_import_shape_ratio(&shape, CX_BINDING_LINES, &base);
    ASSERT_GTE(base, (uint64_t)CX_BINDING_LINES);
    ASSERT_TRUE(ratio >= CX_RATIO_LO && ratio <= CX_RATIO_HI);
    PASS();
}

/* C++: each class, method and free function patched its registration. */
static const char *cx_line_cpp_classes(char *out, size_t cap, int i) {
    snprintf(out, cap,
             "struct C%d : B { int x; int m(int a) { return a; } };\n"
             "int f%d() { return 1; }\n",
             i, i);
    return out;
}
TEST(complexity_cpp_pass_registration_is_linear) {
    uint64_t base = 0;
    double ratio = cx_pass_ratio(CBM_LANG_CPP, "classes.cpp", "struct B { int y; };\n",
                                 cx_line_cpp_classes, "", &base);
    ASSERT_GTE(base, (uint64_t)CX_BINDING_LINES);
    ASSERT_TRUE(ratio >= CX_RATIO_LO && ratio <= CX_RATIO_HI);
    PASS();
}

/* C: a file of functions that each call the one before. */
static const char *cx_line_c_functions(char *out, size_t cap, int i) {
    snprintf(out, cap, "int f%d(int a) { return a; }\nint g%d(void) { return f%d(1); }\n", i, i, i);
    return out;
}
TEST(complexity_c_pass_registration_is_linear) {
    uint64_t base = 0;
    double ratio = cx_pass_ratio(CBM_LANG_C, "functions.c", "", cx_line_c_functions, "", &base);
    ASSERT_GTE(base, (uint64_t)CX_BINDING_LINES);
    ASSERT_TRUE(ratio >= CX_RATIO_LO && ratio <= CX_RATIO_HI);
    PASS();
}

/* The tail index must answer what the scan answers, duplicates and later indexes included. */
static int cx_type_row(const CBMTypeRegistry *reg, const char *name) {
    const CBMRegisteredType *found = cbm_registry_lookup_type(reg, name);
    return found ? (int)(found - reg->types) : -1;
}
static int cx_func_row(const CBMTypeRegistry *reg, const char *name) {
    const CBMRegisteredFunc *found = cbm_registry_lookup_func(reg, name);
    return found ? (int)(found - reg->funcs) : -1;
}
TEST(complexity_registry_tail_answers_as_a_scan_does) {
    enum { ROWS = 600, NAMES = 250, INDEX_AT = 200, PROBE_STEP = 37 };
    CBMArena arena, tail_arena, idx_arena;
    cbm_arena_init(&arena);
    cbm_arena_init(&tail_arena);
    cbm_arena_init(&idx_arena);
    CBMTypeRegistry with, without;
    cbm_registry_init(&with, &arena);
    cbm_registry_init(&without, &arena);
    with.tail_arena = &tail_arena;
    bool memo_used = false;
    bool func_memo_used = false;
    for (int i = 0; i < ROWS; i++) {
        char name[CX_BINDING_LINE_ROOM];
        snprintf(name, sizeof(name), "t%d", i % NAMES);
        const char *qn = cbm_arena_strdup(&arena, name);
        CBMRegisteredType type = {.qualified_name = qn, .short_name = qn};
        CBMRegisteredFunc func = {.qualified_name = qn, .short_name = qn};
        cbm_registry_add_type(&with, type);
        cbm_registry_add_type(&without, type);
        cbm_registry_add_func(&with, func);
        cbm_registry_add_func(&without, func);
        if (i == INDEX_AT) {
            cbm_registry_finalize_into(&with, &idx_arena);
            cbm_registry_finalize_into(&without, &idx_arena);
        }
        memo_used = memo_used || with.type_tail.synced > with.type_tail.start;
        func_memo_used = func_memo_used || with.func_tail.synced > with.func_tail.start;
        for (int probe = 0; probe < NAMES + PROBE_STEP; probe += PROBE_STEP) {
            char ask[CX_BINDING_LINE_ROOM];
            snprintf(ask, sizeof(ask), "t%d", probe);
            ASSERT_EQ(cx_type_row(&with, ask), cx_type_row(&without, ask));
            ASSERT_EQ(cx_func_row(&with, ask), cx_func_row(&without, ask));
        }
    }
    ASSERT_TRUE(memo_used);
    ASSERT_TRUE(func_memo_used);
    cbm_arena_destroy(&idx_arena);
    cbm_arena_destroy(&tail_arena);
    cbm_arena_destroy(&arena);
    PASS();
}

TEST(complexity_rust_import_uses_are_linear) {
    static const CxImportShape shape = {
        CBM_LANG_RUST,  "uses.rs",      "",   "use crate::m%d::f%d;\n",
        "fn run() {\n", "    f%d();\n", "}\n"};
    uint64_t base = 0;
    double ratio = cx_import_shape_ratio(&shape, CX_BINDING_LINES, &base);
    ASSERT_GTE(base, (uint64_t)CX_BINDING_LINES);
    ASSERT_TRUE(ratio >= CX_RATIO_LO && ratio <= CX_RATIO_HI);
    PASS();
}

/* Rust's registry build patched each trait, impl method and free function after a
 * scan of every registered type or function. */
static const char *cx_line_rust_items(char *out, size_t cap, int i) {
    snprintf(out, cap,
             "pub trait T%d { fn m(&self); }\nimpl S%d { pub fn n(&self) -> i32 { 1 } }\n"
             "fn f%d() -> i32 { 1 }\n",
             i, i, i);
    return out;
}
TEST(complexity_rust_pass_registration_is_linear) {
    uint64_t base = 0;
    double ratio = cx_pass_ratio(CBM_LANG_RUST, "items.rs", "", cx_line_rust_items, "", &base);
    ASSERT_GTE(base, (uint64_t)CX_BINDING_LINES);
    ASSERT_TRUE(ratio >= CX_RATIO_LO && ratio <= CX_RATIO_HI);
    PASS();
}

/* Each derive and each struct's fields looked for their type among all registered. */
static const char *cx_line_rust_derive(char *out, size_t cap, int i) {
    snprintf(out, cap, "#[derive(Clone, Debug)]\npub struct S%d { pub a: i32 }\n", i);
    return out;
}
TEST(complexity_rust_derive_registration_is_linear) {
    uint64_t base = 0;
    double ratio = cx_pass_ratio(CBM_LANG_RUST, "derive.rs", "", cx_line_rust_derive, "", &base);
    ASSERT_GTE(base, (uint64_t)CX_BINDING_LINES);
    ASSERT_TRUE(ratio >= CX_RATIO_LO && ratio <= CX_RATIO_HI);
    PASS();
}

/* C#'s own pass patched each method's parameters and return type, and each class's
 * fields, after a scan of every registered function or type. Every definition also
 * does work of its own, so the scans show at this size. */
static const char *cx_line_csharp_methods(char *out, size_t cap, int i) {
    snprintf(out, cap,
             "class C%d { public int X; int F(int a) { return a; } int G() { return 1; } "
             "int H() { return 1; } }\n",
             i);
    return out;
}
TEST(complexity_csharp_pass_registration_is_linear) {
    enum { CSHARP_LINES = 3000 };
    int resolved[2];
    uint64_t digest[2];
    uint64_t first = cx_extract_lsp_steps(CBM_LANG_CSHARP, "methods.cs", "", cx_line_csharp_methods,
                                          "", CSHARP_LINES, &resolved[0], &digest[0]);
    uint64_t second =
        cx_extract_lsp_steps(CBM_LANG_CSHARP, "methods.cs", "", cx_line_csharp_methods, "",
                             CSHARP_LINES * 2, &resolved[1], &digest[1]);
    double ratio = cx_ratio((double)second, (double)first);
    printf("    methods.cs lsp steps %llu -> %llu (ratio %.2f); resolved %d/%016llx, %d/%016llx\n",
           (unsigned long long)first, (unsigned long long)second, ratio, resolved[0],
           (unsigned long long)digest[0], resolved[1], (unsigned long long)digest[1]);
    ASSERT_GTE(first, (uint64_t)CSHARP_LINES);
    ASSERT_TRUE(ratio >= CX_RATIO_LO && ratio <= CX_RATIO_HI);
    PASS();
}

SUITE(complexity) {
    RUN_TEST(complexity_replicated_modules_scale_linearly);
    RUN_TEST(complexity_shared_package_growth_stays_linear);
    RUN_TEST(complexity_error_recovery_lexing_is_linear);
    RUN_TEST(complexity_csharp_namespace_lookup_is_linear);
    RUN_TEST(complexity_doc_lookup_keeps_a_wide_root_cached);
    RUN_TEST(complexity_struct_field_fold_is_linear);
    RUN_TEST(complexity_name_rows_answer_as_a_scan_does);
    RUN_TEST(complexity_cpp_using_declaration_uses_are_linear);
    RUN_TEST(complexity_cpp_pass_registration_is_linear);
    RUN_TEST(complexity_c_pass_registration_is_linear);
    RUN_TEST(complexity_registry_tail_answers_as_a_scan_does);
    RUN_TEST(complexity_rust_import_uses_are_linear);
    RUN_TEST(complexity_rust_pass_registration_is_linear);
    RUN_TEST(complexity_rust_derive_registration_is_linear);
    RUN_TEST(complexity_csharp_pass_registration_is_linear);
}
