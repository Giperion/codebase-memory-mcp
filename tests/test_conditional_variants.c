/*
 * test_conditional_variants.c — one definition with mutually exclusive
 * variants is ONE identity in the graph.
 *
 * A variant is a second definition of the same name that only one build ever
 * sees: C-family #if/#else, C# #if, Rust #[cfg], a function that pick.h and
 * pick.cpp both define. C platform files (foo_win.c / foo_posix.c) are the
 * exception: each keeps its own node and path QN, so it is found by its file
 * (cv_platform_check below).
 *
 * Every fixture defines `pick` twice — variant A calls `alpha`, variant B
 * calls `beta` — plus a `caller` that calls `pick`. The graph must hold:
 *   - exactly one node for `pick` (no per-variant twins, no condition text
 *     in its qualified name);
 *   - CALLS from that node to alpha AND beta (every variant's body counts);
 *   - a CALLS edge from caller to it;
 *   - its `variants` property listing every variant's span, so a change in
 *     any variant maps to the definition.
 */
#include "../src/foundation/compat.h"
#include "test_framework.h"
#include "test_helpers.h"
#include <foundation/compat_fs.h>
#include <mcp/mcp.h>
#include <pipeline/pipeline.h>
#include <pipeline/pipeline_internal.h>
#include <store/store.h>
#include <sqlite3.h>
#include "helpers.h" /* cbm_fqn_compute: the path-derived QN of a definition */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *name;
    const char *content;
} cv_file_t;

typedef struct {
    char tmpdir[256];
    char dbpath[1024];
    char *project;
    cbm_mcp_server_t *srv;
    cbm_store_t *store;
} cv_proj_t;

static bool cv_write(const char *root, const cv_file_t *file) {
    char path[700];
    snprintf(path, sizeof(path), "%s/%s", root, file->name);
    char *slash = strrchr(path, '/');
    if (slash && slash > path + strlen(root)) {
        *slash = '\0';
        cbm_mkdir_p(path, 0755);
        *slash = '/';
    }
    FILE *f = cbm_fopen(path, "wb");
    if (!f) {
        return false;
    }
    bool ok = fputs(file->content, f) >= 0;
    return fclose(f) == 0 && ok;
}

static bool cv_index(cv_proj_t *p, const cv_file_t *files, int count) {
    memset(p, 0, sizeof(*p));
    snprintf(p->tmpdir, sizeof(p->tmpdir), "%s", th_mktempdir("cbm-cv"));
    if (!p->tmpdir[0]) {
        return false;
    }
    for (int i = 0; i < count; i++) {
        if (!cv_write(p->tmpdir, &files[i])) {
            return false;
        }
    }
    p->project = cbm_project_name_from_path(p->tmpdir);
    if (!p->project) {
        return false;
    }
    /* Where the MCP server writes the project DB: CBM_CACHE_DIR, else the
     * per-user cache (same resolution as test_lang_contract.c). */
    char cache[700];
    const char *configured = getenv("CBM_CACHE_DIR");
    const char *home = getenv("HOME");
    if (configured && configured[0]) {
        snprintf(cache, sizeof(cache), "%s", configured);
    } else {
        snprintf(cache, sizeof(cache), "%s/.cache/codebase-memory-mcp", home ? home : "/tmp");
    }
    cbm_mkdir_p(cache, 0755);
    snprintf(p->dbpath, sizeof(p->dbpath), "%s/%s.db", cache, p->project);
    cbm_unlink(p->dbpath);
    p->srv = cbm_mcp_server_new(NULL);
    if (!p->srv) {
        return false;
    }
    char args[800];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\"}", p->tmpdir);
    free(cbm_mcp_handle_tool(p->srv, "index_repository", args));
    p->store = cbm_store_open_path(p->dbpath);
    return p->store != NULL;
}

static void cv_cleanup(cv_proj_t *p) {
    if (p->store) {
        cbm_store_close(p->store);
    }
    if (p->srv) {
        cbm_mcp_server_free(p->srv);
    }
    if (p->dbpath[0]) {
        char side[1100];
        cbm_unlink(p->dbpath);
        snprintf(side, sizeof(side), "%s-wal", p->dbpath);
        cbm_unlink(side);
        snprintf(side, sizeof(side), "%s-shm", p->dbpath);
        cbm_unlink(side);
    }
    free(p->project);
    if (p->tmpdir[0]) {
        th_rmtree(p->tmpdir);
    }
    memset(p, 0, sizeof(*p));
}

/* One integer from SQL with text parameters; -1 on any query failure. */
static int cv_count(cv_proj_t *p, const char *sql, const char *a, const char *b) {
    sqlite3 *db = cbm_store_get_db(p->store);
    sqlite3_stmt *stmt = NULL;
    if (!db || sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        sqlite3_finalize(stmt);
        return -1;
    }
    int n = sqlite3_bind_parameter_count(stmt);
    const char *values[] = {p->project, a, b};
    for (int i = 0; i < n && i < 3; i++) {
        sqlite3_bind_text(stmt, i + 1, values[i], -1, SQLITE_TRANSIENT);
    }
    int count = sqlite3_step(stmt) == SQLITE_ROW ? sqlite3_column_int(stmt, 0) : -1;
    sqlite3_finalize(stmt);
    return count;
}

#define CV_DEF_LABELS "('Function','Method','Module','Class')"

typedef struct {
    int nodes;         /* distinct `pick` definitions */
    int clean_names;   /* of those, qualified names without condition text */
    int to_alpha;      /* CALLS pick -> alpha */
    int to_beta;       /* CALLS pick -> beta */
    int from_caller;   /* CALLS caller -> pick */
    int variant_spans; /* entries of pick's `variants` property */
} cv_result_t;

static cv_result_t cv_measure(cv_proj_t *p, const char *pick, const char *alpha, const char *beta,
                              const char *caller) {
    cv_result_t r;
    r.nodes = cv_count(p,
                       "SELECT COUNT(DISTINCT qualified_name) FROM nodes WHERE project=?1 "
                       "AND name=?2 AND label IN " CV_DEF_LABELS,
                       pick, NULL);
    r.clean_names = cv_count(
        p,
        "SELECT COUNT(*) FROM nodes WHERE project=?1 AND name=?2 AND label IN " CV_DEF_LABELS
        " AND qualified_name NOT GLOB '*[#[]()]*'",
        pick, NULL);
    const char *calls = "SELECT COUNT(*) FROM edges e JOIN nodes s ON s.id=e.source_id "
                        "JOIN nodes t ON t.id=e.target_id WHERE e.project=?1 AND e.type='CALLS' "
                        "AND s.name=?2 AND t.name=?3";
    r.to_alpha = cv_count(p, calls, pick, alpha);
    r.to_beta = cv_count(p, calls, pick, beta);
    r.from_caller = cv_count(p, calls, caller, pick);
    r.variant_spans =
        cv_count(p,
                 "SELECT COALESCE(MAX(json_array_length(properties,'$.variants')),0) "
                 "FROM nodes WHERE project=?1 AND name=?2 AND label IN " CV_DEF_LABELS,
                 pick, NULL);
    return r;
}

static int cv_expect(const char *lang, cv_result_t r) {
    bool ok = r.nodes == 1 && r.clean_names == 1 && r.to_alpha >= 1 && r.to_beta >= 1 &&
              r.from_caller >= 1 && r.variant_spans >= 2;
    if (!ok) {
        fprintf(
            stderr, "  [%s] nodes=%d clean=%d ->alpha=%d ->beta=%d caller->=%d variant_spans=%d\n",
            lang, r.nodes, r.clean_names, r.to_alpha, r.to_beta, r.from_caller, r.variant_spans);
    }
    return ok;
}

static int cv_run(const char *lang, const cv_file_t *files, int count, const char *pick,
                  const char *alpha, const char *beta, const char *caller) {
    cv_proj_t p;
    bool indexed = cv_index(&p, files, count);
    int ok = indexed && cv_expect(lang, cv_measure(&p, pick, alpha, beta, caller));
    if (!indexed) {
        fprintf(stderr, "  [%s] fixture could not be indexed\n", lang);
    }
    cv_cleanup(&p);
    return ok;
}

#define CV_ONE(lang, path, src)                                                  \
    do {                                                                         \
        static const cv_file_t files_[] = {{path, src}};                         \
        ASSERT_TRUE(cv_run(lang, files_, 1, "pick", "alpha", "beta", "caller")); \
    } while (0)

TEST(cv_c_preprocessor) {
    CV_ONE("c", "pick.c",
           "void alpha(void) {}\nvoid beta(void) {}\n#ifdef _WIN32\nvoid pick(void) { alpha(); }\n"
           "#else\nvoid pick(void) { beta(); }\n#endif\nvoid caller(void) { pick(); }\n");
    PASS();
}

TEST(cv_cpp_elif) {
    CV_ONE(
        "cpp", "pick.cpp",
        "void alpha() {}\nvoid beta() {}\n#if defined(_WIN32)\nvoid pick() { alpha(); }\n"
        "#elif defined(__linux__)\nvoid pick() { beta(); }\n#endif\nvoid caller() { pick(); }\n");
    PASS();
}

TEST(cv_cpp_class_members) {
    CV_ONE("cpp_member", "pick.cpp",
           "struct P {\n  void alpha() {}\n  void beta() {}\n#ifdef _WIN32\n  void pick() { "
           "alpha(); }\n"
           "#else\n  void pick() { beta(); }\n#endif\n  void caller() { pick(); }\n};\n");
    PASS();
}

static bool cv_check_deep_elif_class_member(int extra_files) {
    enum { ELIF_ARMS = 19, TOTAL_VARIANTS = 20, MAX_FILES = 64 };
    if (extra_files < 0 || extra_files + 1 > MAX_FILES) {
        return false;
    }
    char src[4096];
    size_t pos = 0;
    int w =
        snprintf(src + pos, sizeof(src) - pos, "struct P {\n  void alpha() {}\n  void beta() {}\n");
    bool ok = (w > 0 && pos + (size_t)w < sizeof(src));
    if (ok) {
        pos += (size_t)w;
    }
    for (int i = 0; i < ELIF_ARMS && ok; i++) {
        const char *kw = (i == 0) ? "#if" : "#elif";
        w = snprintf(src + pos, sizeof(src) - pos, "%s A_%d\n  void pick() { alpha(); }\n", kw, i);
        ok = (w > 0 && pos + (size_t)w < sizeof(src));
        if (ok) {
            pos += (size_t)w;
        }
    }
    if (ok) {
        w = snprintf(src + pos, sizeof(src) - pos,
                     "#else\n  void pick() { beta(); }\n"
                     "  void fallback_only() { beta(); }\n#endif\n"
                     "  void caller() { pick(); fallback_only(); }\n};\n"
                     "struct Decoy {\n  void gamma() {}\n  void pick() { gamma(); }\n"
                     "  void fallback_only() { gamma(); }\n};\n");
        ok = (w > 0 && pos + (size_t)w < sizeof(src));
    }
    if (!ok) {
        return false;
    }
    cv_file_t files[MAX_FILES];
    char names[MAX_FILES][32];
    files[0].name = "pick.cpp";
    files[0].content = src;
    for (int i = 0; i < extra_files; i++) {
        snprintf(names[i], sizeof(names[i]), "pad_%02d.cpp", i);
        files[i + 1].name = names[i];
        files[i + 1].content = "int pad_anchor(void) { return 0; }\n";
    }
    cv_proj_t p;
    if (!cv_index(&p, files, extra_files + 1)) {
        cv_cleanup(&p);
        return false;
    }
    char qn_pick[512];
    char qn_fallback[512];
    char qn_alpha[512];
    char qn_beta[512];
    char qn_caller[512];
    char qn_decoy_pick[512];
    char qn_decoy_fallback[512];
    char qn_decoy_gamma[512];
    snprintf(qn_pick, sizeof(qn_pick), "%s.pick.P.pick", p.project);
    snprintf(qn_fallback, sizeof(qn_fallback), "%s.pick.P.fallback_only", p.project);
    snprintf(qn_alpha, sizeof(qn_alpha), "%s.pick.P.alpha", p.project);
    snprintf(qn_beta, sizeof(qn_beta), "%s.pick.P.beta", p.project);
    snprintf(qn_caller, sizeof(qn_caller), "%s.pick.P.caller", p.project);
    snprintf(qn_decoy_pick, sizeof(qn_decoy_pick), "%s.pick.Decoy.pick", p.project);
    snprintf(qn_decoy_fallback, sizeof(qn_decoy_fallback), "%s.pick.Decoy.fallback_only",
             p.project);
    snprintf(qn_decoy_gamma, sizeof(qn_decoy_gamma), "%s.pick.Decoy.gamma", p.project);

    const char *node_sql =
        "SELECT COUNT(*) FROM nodes WHERE project=?1 AND qualified_name=?2 AND label='Method'";
    const char *variants_sql =
        "SELECT COALESCE(MAX(json_array_length(properties,'$.variants')),0) "
        "FROM nodes WHERE project=?1 AND qualified_name=?2 AND label='Method'";
    const char *edge_sql = "SELECT COUNT(*) FROM edges e JOIN nodes s ON s.id=e.source_id "
                           "JOIN nodes t ON t.id=e.target_id WHERE e.project=?1 AND e.type='CALLS' "
                           "AND s.qualified_name=?2 AND t.qualified_name=?3";

    int p_nodes = cv_count(&p, node_sql, qn_pick, NULL);
    int p_variants = cv_count(&p, variants_sql, qn_pick, NULL);
    int fb_nodes = cv_count(&p, node_sql, qn_fallback, NULL);
    int to_alpha = cv_count(&p, edge_sql, qn_pick, qn_alpha);
    int to_beta = cv_count(&p, edge_sql, qn_pick, qn_beta);
    int fb_to_beta = cv_count(&p, edge_sql, qn_fallback, qn_beta);
    int caller_to_p = cv_count(&p, edge_sql, qn_caller, qn_pick);
    int caller_to_fb = cv_count(&p, edge_sql, qn_caller, qn_fallback);
    int caller_to_decoy = cv_count(&p, edge_sql, qn_caller, qn_decoy_pick);
    int caller_to_decoy_fb = cv_count(&p, edge_sql, qn_caller, qn_decoy_fallback);
    int decoy_nodes = cv_count(&p, node_sql, qn_decoy_pick, NULL);
    int decoy_variants = cv_count(&p, variants_sql, qn_decoy_pick, NULL);
    int decoy_to_gamma = cv_count(&p, edge_sql, qn_decoy_pick, qn_decoy_gamma);

    ok = (p_nodes == 1 && p_variants == TOTAL_VARIANTS && fb_nodes == 1 && to_alpha == 1 &&
          to_beta == 1 && fb_to_beta == 1 && caller_to_p == 1 && caller_to_fb == 1 &&
          caller_to_decoy == 0 && caller_to_decoy_fb == 0 && decoy_nodes == 1 &&
          decoy_variants == 0 && decoy_to_gamma == 1);
    if (!ok) {
        fprintf(stderr,
                "  [cpp_deep_elif extra=%d] nodes=%d variants=%d (want %d) fb=%d ->alpha=%d "
                "->beta=%d fb->beta=%d caller->P=%d caller->fb=%d caller->Decoy=%d "
                "caller->DecoyFb=%d decoy_nodes=%d decoy_variants=%d decoy->gamma=%d\n",
                extra_files, p_nodes, p_variants, TOTAL_VARIANTS, fb_nodes, to_alpha, to_beta,
                fb_to_beta, caller_to_p, caller_to_fb, caller_to_decoy, caller_to_decoy_fb,
                decoy_nodes, decoy_variants, decoy_to_gamma);
    }
    cv_cleanup(&p);
    return ok;
}

TEST(cv_cpp_class_member_deep_elif_chain) {
    /* Sequential (<=50 files) and parallel (>50 files) must both keep all 20
     * variant spans across the #if/#elif/#else chain and wire calls cleanly. */
    ASSERT_TRUE(cv_check_deep_elif_class_member(0));
    ASSERT_TRUE(cv_check_deep_elif_class_member(51));
    PASS();
}

TEST(cv_csharp_class_members) {
    static const cv_file_t files[] = {
        {"Picker.cs", "class Picker {\n  static void Alpha() {}\n  static void Beta() {}\n"
                      "#if WINDOWS\n  static void Pick() { Alpha(); }\n#else\n"
                      "  static void Pick() { Beta(); }\n#endif\n"
                      "  static void Caller() { Pick(); }\n}\n"}};
    ASSERT_TRUE(cv_run("csharp", files, 1, "Pick", "Alpha", "Beta", "Caller"));
    PASS();
}

TEST(cv_rust_cfg_free_functions) {
    static const cv_file_t files[] = {
        {"Cargo.toml", "[package]\nname = \"cv\"\nversion = \"0.1.0\"\n"},
        {"src/lib.rs", "fn alpha() {}\nfn beta() {}\n#[cfg(windows)]\nfn pick() { alpha(); }\n"
                       "#[cfg(not(windows))]\nfn pick() { beta(); }\nfn caller() { pick(); }\n"}};
    ASSERT_TRUE(cv_run("rust", files, 2, "pick", "alpha", "beta", "caller"));
    PASS();
}

TEST(cv_rust_cfg_methods) {
    static const cv_file_t files[] = {
        {"Cargo.toml", "[package]\nname = \"cv\"\nversion = \"0.1.0\"\n"},
        {"src/lib.rs",
         "struct P;\nfn alpha() {}\nfn beta() {}\nimpl P {\n    #[cfg(target_os = \"linux\")]\n"
         "    fn pick(&self) { alpha(); }\n    #[cfg(not(target_os = \"linux\"))]\n"
         "    fn pick(&self) { beta(); }\n    fn caller(&self) { self.pick(); }\n}\n"}};
    ASSERT_TRUE(cv_run("rust_impl", files, 2, "pick", "alpha", "beta", "caller"));
    PASS();
}

/* pick.h (header-only build) and pick.cpp write the same function: both files
 * have one module QN, so both bodies belong to one node. */
TEST(cv_cpp_header_and_source_files) {
    static const cv_file_t files[] = {
        {"util.h", "void alpha();\nvoid beta();\n"},
        {"util.cpp", "#include \"util.h\"\nvoid alpha() {}\nvoid beta() {}\n"},
        {"pick.h", "#include \"util.h\"\n#ifdef HEADER_ONLY\ninline void pick() { alpha(); }\n"
                   "#else\nvoid pick();\n#endif\n"},
        {"pick.cpp", "#include \"pick.h\"\nvoid pick() { beta(); }\n"},
        {"caller.cpp", "#include \"pick.h\"\nvoid caller() { pick(); }\n"}};
    ASSERT_TRUE(cv_run("cpp_files", files, 5, "pick", "alpha", "beta", "caller"));
    PASS();
}

/* One text value from SQL with text parameters (as cv_count); false when the
 * query fails or returns no row or NULL. */
static bool cv_text(cv_proj_t *p, const char *sql, const char *a, const char *b, char *out,
                    size_t n) {
    sqlite3 *db = cbm_store_get_db(p->store);
    sqlite3_stmt *stmt = NULL;
    out[0] = '\0';
    if (!db || sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        sqlite3_finalize(stmt);
        return false;
    }
    int params = sqlite3_bind_parameter_count(stmt);
    const char *values[] = {p->project, a, b};
    for (int i = 0; i < params && i < 3; i++) {
        sqlite3_bind_text(stmt, i + 1, values[i], -1, SQLITE_TRANSIENT);
    }
    const char *text =
        sqlite3_step(stmt) == SQLITE_ROW ? (const char *)sqlite3_column_text(stmt, 0) : NULL;
    if (text) {
        snprintf(out, n, "%s", text);
    }
    sqlite3_finalize(stmt);
    return text != NULL;
}

/* One platform variant of `pick`: its file, the function its body calls, and
 * the other variant's callee, which must not be reached from it. */
typedef struct {
    const char *file;
    const char *callee;
    const char *other_callee;
} cv_platform_t;

/* C platform variants (foo_win.c / foo_posix.c, src/unix/ vs src/win/): every
 * definition keeps its own node under its path-derived QN, the QN its file
 * and name compute (findability: a lookup by that QN finds it); it calls what
 * its own body calls and carries no `variants` list; a caller in a shared file
 * binds to one of them. */
static int cv_platform_check(const char *lang, const cv_file_t *files, int count,
                             const cv_platform_t *variants, int variant_count) {
    cv_proj_t p;
    if (!cv_index(&p, files, count)) {
        fprintf(stderr, "  [%s] fixture could not be indexed\n", lang);
        cv_cleanup(&p);
        return 0;
    }
    CBMArena arena;
    cbm_arena_init(&arena);
    int ok = 1;
    int nodes = cv_count(&p,
                         "SELECT COUNT(DISTINCT qualified_name) FROM nodes WHERE project=?1 "
                         "AND name='pick' AND label='Function'",
                         NULL, NULL);
    if (nodes != variant_count) {
        fprintf(stderr, "  [%s] pick nodes=%d, want %d\n", lang, nodes, variant_count);
        ok = 0;
    }
    const char *calls = "SELECT COUNT(*) FROM edges e JOIN nodes s ON s.id=e.source_id "
                        "JOIN nodes t ON t.id=e.target_id WHERE e.project=?1 AND "
                        "e.type='CALLS' AND s.qualified_name=?2 AND t.name=?3";
    for (int i = 0; i < variant_count; i++) {
        const cv_platform_t *v = &variants[i];
        const char *want_qn = cbm_fqn_compute(&arena, p.project, v->file, "pick");
        char qn[512];
        bool found = cv_text(&p,
                             "SELECT qualified_name FROM nodes WHERE project=?1 AND name='pick' "
                             "AND label='Function' AND file_path=?2",
                             v->file, NULL, qn, sizeof(qn));
        int own = found ? cv_count(&p, calls, qn, v->callee) : -1;
        int other = found ? cv_count(&p, calls, qn, v->other_callee) : -1;
        if (!found || !want_qn || strcmp(qn, want_qn) != 0 || own != 1 || other != 0) {
            fprintf(stderr, "  [%s] %s: qn=%s (want %s) ->%s=%d ->%s=%d\n", lang, v->file,
                    found ? qn : "-", want_qn ? want_qn : "?", v->callee, own, v->other_callee,
                    other);
            ok = 0;
        }
    }
    int listed = cv_count(&p,
                          "SELECT COUNT(*) FROM nodes WHERE project=?1 AND name='pick' "
                          "AND json_extract(properties,'$.variants') IS NOT NULL",
                          NULL, NULL);
    int from_caller = cv_count(&p,
                               "SELECT COUNT(*) FROM edges e JOIN nodes s ON s.id=e.source_id "
                               "JOIN nodes t ON t.id=e.target_id WHERE e.project=?1 AND "
                               "e.type='CALLS' AND s.name='caller' AND t.name='pick'",
                               NULL, NULL);
    if (listed != 0 || from_caller < 1) {
        fprintf(stderr, "  [%s] pick nodes with variants=%d caller->pick=%d\n", lang, listed,
                from_caller);
        ok = 0;
    }
    cbm_arena_destroy(&arena);
    cv_cleanup(&p);
    return ok;
}

/* C platform files: the same function in foo_win.c and foo_posix.c. */
TEST(cv_c_platform_files) {
    static const cv_file_t files[] = {
        {"src/plat_win.c", "void alpha(void);\nvoid pick(void) { alpha(); }\n"},
        {"src/plat_posix.c", "void beta(void);\nvoid pick(void) { beta(); }\n"},
        {"src/plat.c", "void alpha(void) {}\nvoid beta(void) {}\nvoid pick(void);\n"
                       "void caller(void) { pick(); }\n"}};
    static const cv_platform_t variants[] = {{"src/plat_win.c", "alpha", "beta"},
                                             {"src/plat_posix.c", "beta", "alpha"}};
    ASSERT_TRUE(cv_platform_check("c_platform_files", files, 3, variants, 2));
    PASS();
}

/* Platform directories (libuv's src/unix/ and src/win/) are platform variants
 * the same way platform suffixes are. */
TEST(cv_c_platform_directories) {
    static const cv_file_t files[] = {
        {"src/unix/fs.c", "void alpha(void);\nvoid pick(void) { alpha(); }\n"},
        {"src/win/fs.c", "void beta(void);\nvoid pick(void) { beta(); }\n"},
        {"src/core.c", "void alpha(void) {}\nvoid beta(void) {}\nvoid pick(void);\n"
                       "void caller(void) { pick(); }\n"}};
    static const cv_platform_t variants[] = {{"src/unix/fs.c", "alpha", "beta"},
                                             {"src/win/fs.c", "beta", "alpha"}};
    ASSERT_TRUE(cv_platform_check("c_platform_dirs", files, 3, variants, 2));
    PASS();
}

/* Not variants: static functions are file-local even in platform files, and
 * same-named external functions in files without a platform token may belong
 * to different programs. Each keeps its own node. */
TEST(cv_c_non_variants_keep_their_nodes) {
    static const cv_file_t files[] = {{"src/plat_win.c", "static void pick(void) {}\n"},
                                      {"src/plat_posix.c", "static void pick(void) {}\n"},
                                      {"tools/one.c", "void helper(void) {}\n"},
                                      {"tools/two.c", "void helper(void) {}\n"}};
    cv_proj_t p;
    ASSERT_TRUE(cv_index(&p, files, 4));
    int picks = cv_count(&p,
                         "SELECT COUNT(DISTINCT qualified_name) FROM nodes WHERE project=?1 "
                         "AND name='pick' AND label='Function'",
                         NULL, NULL);
    int helpers = cv_count(&p,
                           "SELECT COUNT(DISTINCT qualified_name) FROM nodes WHERE project=?1 "
                           "AND name='helper' AND label='Function'",
                           NULL, NULL);
    cv_cleanup(&p);
    ASSERT_EQ(picks, 2);
    ASSERT_EQ(helpers, 2);
    PASS();
}

/* A call that names a function no definition of its own language provides
 * must not bind to a same-named definition in another language. */
TEST(cv_no_cross_language_name_binding) {
    static const cv_file_t files[] = {
        {"rs/Cargo.toml", "[package]\nname = \"cv\"\nversion = \"0.1.0\"\n"},
        {"rs/src/lib.rs", "pub fn Pick() {}\n"},
        {"cs/Caller.cs", "class C {\n  static void Caller() { Pick(); }\n}\n"}};
    cv_proj_t p;
    ASSERT_TRUE(cv_index(&p, files, 3));
    /* Positive controls: both definitions are in the graph, so a missing
     * edge below is the rule at work, not an empty index. */
    int rust_pick = cv_count(&p,
                           "SELECT COUNT(*) FROM nodes WHERE project=?1 AND name='Pick' "
                           "AND file_path LIKE '%.rs'",
                           NULL, NULL);
    int cs_caller = cv_count(&p,
                             "SELECT COUNT(*) FROM nodes WHERE project=?1 AND name='Caller' "
                             "AND file_path LIKE '%.cs'",
                             NULL, NULL);
    int crossing =
        cv_count(&p,
                 "SELECT COUNT(*) FROM edges e JOIN nodes s ON s.id=e.source_id "
                 "JOIN nodes t ON t.id=e.target_id WHERE e.project=?1 AND e.type='CALLS' "
                 "AND s.name='Caller' AND t.file_path LIKE '%.rs'",
                 NULL, NULL);
    cv_cleanup(&p);
    ASSERT_EQ(rust_pick, 1);
    ASSERT_EQ(cs_caller, 1);
    ASSERT_EQ(crossing, 0);
    PASS();
}

/* ── Incremental: a definition written in several files ───────────────
 * Closure repair re-parses only the changed files and their recorded
 * dependents. `pick` written in pick.h and pick.cpp is ONE node;
 * editing either file must re-parse the other too, or the repair drops the
 * other variant's span and calls (when the edited file holds the node) or
 * keeps the edited file's stale ones. C platform files are separate nodes, so
 * the changed file is all a repair re-parses. After each edit the repaired graph must be the
 * graph a full index of the same tree builds. */

static bool cv_pipeline(const char *repo, const char *db, cbm_incremental_route_t *route) {
    cbm_pipeline_t *p = cbm_pipeline_new(repo, db, CBM_MODE_FULL);
    if (!p) {
        return false;
    }
    bool ok = cbm_pipeline_set_project_name(p, "cvinc");
    ok = ok && cbm_pipeline_run(p) == 0;
    if (route) {
        *route = cbm_pipeline_incremental_test_last_route();
    }
    cbm_pipeline_free(p);
    return ok;
}

/* CALLS edges by qualified name and every node's variant spans, one line each. */
static bool cv_signature(const char *db_path, char *out, size_t n) {
    sqlite3 *db = NULL;
    if (sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        sqlite3_close(db);
        return false;
    }
    const char *sql =
        "SELECT line FROM (SELECT s.qualified_name || '>' || t.qualified_name AS line "
        "FROM edges e JOIN nodes s ON s.id=e.source_id JOIN nodes t ON t.id=e.target_id "
        "WHERE e.type='CALLS' "
        "UNION ALL SELECT 'variants ' || qualified_name || ' ' || "
        "json_extract(properties,'$.variants') FROM nodes "
        "WHERE json_extract(properties,'$.variants') IS NOT NULL) ORDER BY line";
    sqlite3_stmt *stmt = NULL;
    bool ok = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK;
    out[0] = '\0';
    while (ok && sqlite3_step(stmt) == SQLITE_ROW) {
        const char *line = (const char *)sqlite3_column_text(stmt, 0);
        size_t used = strlen(out);
        snprintf(out + used, n - used, "%s\n", line ? line : "?");
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return ok;
}

/* Rewrite `name` in `repo`, repair the incremental DB, index the same tree
 * from scratch, and compare. */
static bool cv_edit_matches_full(const char *repo, const char *dbdir, const char *name,
                                 const char *content, char *sig, size_t n) {
    char inc_db[600];
    char full_db[600];
    snprintf(inc_db, sizeof(inc_db), "%s/inc.db", dbdir);
    snprintf(full_db, sizeof(full_db), "%s/full.db", dbdir);
    static char full_sig[8192];
    const cv_file_t file = {name, content};
    cbm_incremental_route_t route = CBM_INCREMENTAL_ROUTE_NONE;
    bool ok = cv_write(repo, &file) && cv_pipeline(repo, inc_db, &route);
    if (route != CBM_INCREMENTAL_ROUTE_CLOSURE_REPAIR) {
        fprintf(stderr, "  [incremental %s] route %d, not closure repair\n", name, (int)route);
        ok = false;
    }
    cbm_unlink(full_db);
    ok = ok && cv_pipeline(repo, full_db, NULL) && cv_signature(inc_db, sig, n) &&
         cv_signature(full_db, full_sig, sizeof(full_sig));
    if (ok && strcmp(sig, full_sig) != 0) {
        fprintf(stderr, "  [incremental %s] repaired:\n%s  full:\n%s", name, sig, full_sig);
        ok = false;
    }
    return ok;
}

/* Write `files` into a fresh repository and index it once (the base the
 * edits repair). */
static bool cv_incremental_base(char *repo, size_t repo_n, char *dbdir, size_t dbdir_n,
                                const cv_file_t *files, int count) {
    snprintf(repo, repo_n, "%s", th_mktempdir("cbm-cvinc"));
    snprintf(dbdir, dbdir_n, "%s", th_mktempdir("cbm-cvdb"));
    bool ok = repo[0] && dbdir[0];
    for (int i = 0; ok && i < count; i++) {
        ok = cv_write(repo, &files[i]);
    }
    char inc_db[600];
    snprintf(inc_db, sizeof(inc_db), "%s/inc.db", dbdir);
    return ok && cv_pipeline(repo, inc_db, NULL);
}

TEST(cv_incremental_variant_partners) {
    char repo[300];
    char dbdir[300];
    static const cv_file_t files[] = {
        {"util.cpp", "void alpha() {}\nvoid beta() {}\nvoid gamma_fn() {}\n"},
        {"pick.h", "#ifdef HEADER_ONLY\ninline void pick() { alpha(); }\n#endif\n"},
        {"pick.cpp", "void pick() { beta(); }\n"},
        {"caller.cpp", "void caller() { pick(); }\n"},
    };
    ASSERT_TRUE(cv_incremental_base(repo, sizeof(repo), dbdir, sizeof(dbdir), files,
                                    (int)(sizeof(files) / sizeof(files[0]))));
    static char sig[8192];
    /* Edit each variant file in turn (one of them holds the node). */
    ASSERT_TRUE(cv_edit_matches_full(
        repo, dbdir, "pick.h",
        "#ifdef HEADER_ONLY\ninline void pick() { alpha(); gamma_fn(); }\n#endif\n", sig,
        sizeof(sig)));
    ASSERT_TRUE(strstr(sig, "cvinc.pick.pick>cvinc.util.beta\n") &&
                strstr(sig, "cvinc.pick.pick>cvinc.util.gamma_fn\n"));
    ASSERT_TRUE(cv_edit_matches_full(repo, dbdir, "pick.cpp", "void pick() {\n  beta();\n}\n", sig,
                                     sizeof(sig)));
    ASSERT_TRUE(strstr(sig, "cvinc.pick.pick>cvinc.util.alpha\n") &&
                strstr(sig, "cvinc.pick.pick>cvinc.util.beta\n"));
    th_rmtree(repo);
    th_rmtree(dbdir);
    PASS();
}

/* C platform files: each variant keeps its own node and calls through a repair
 * of either file. */
TEST(cv_incremental_platform_files) {
    char repo[300];
    char dbdir[300];
    static const cv_file_t files[] = {
        {"util.c", "void alpha(void) {}\nvoid beta(void) {}\nvoid gamma_fn(void) {}\n"},
        {"pick_linux.c", "void pick(void) { alpha(); }\n"},
        {"pick_win.c", "void pick(void) { beta(); }\n"},
        {"caller.c", "void caller(void) { pick(); }\n"},
    };
    ASSERT_TRUE(cv_incremental_base(repo, sizeof(repo), dbdir, sizeof(dbdir), files,
                                    (int)(sizeof(files) / sizeof(files[0]))));
    static char sig[8192];
    ASSERT_TRUE(cv_edit_matches_full(repo, dbdir, "pick_linux.c",
                                     "void pick(void) { alpha(); gamma_fn(); }\n", sig,
                                     sizeof(sig)));
    ASSERT_TRUE(strstr(sig, "cvinc.pick_linux.pick>cvinc.util.gamma_fn\n") &&
                strstr(sig, "cvinc.pick_win.pick>cvinc.util.beta\n"));
    ASSERT_TRUE(cv_edit_matches_full(repo, dbdir, "pick_win.c", "void pick(void) {\n  beta();\n}\n",
                                     sig, sizeof(sig)));
    ASSERT_TRUE(strstr(sig, "cvinc.pick_linux.pick>cvinc.util.alpha\n") &&
                strstr(sig, "cvinc.pick_win.pick>cvinc.util.beta\n"));
    th_rmtree(repo);
    th_rmtree(dbdir);
    PASS();
}

SUITE(conditional_variants) {
    RUN_TEST(cv_c_preprocessor);
    RUN_TEST(cv_cpp_elif);
    RUN_TEST(cv_cpp_class_members);
    RUN_TEST(cv_cpp_class_member_deep_elif_chain);
    RUN_TEST(cv_csharp_class_members);
    RUN_TEST(cv_rust_cfg_free_functions);
    RUN_TEST(cv_rust_cfg_methods);
    RUN_TEST(cv_cpp_header_and_source_files);
    RUN_TEST(cv_c_platform_files);
    RUN_TEST(cv_c_platform_directories);
    RUN_TEST(cv_c_non_variants_keep_their_nodes);
    RUN_TEST(cv_no_cross_language_name_binding);
    RUN_TEST(cv_incremental_variant_partners);
    RUN_TEST(cv_incremental_platform_files);
}
