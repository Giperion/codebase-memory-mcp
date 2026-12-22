/* The first stage of an index and the tools on top of it: what is scanned and reused, files that break a scanner or the
 * graph stage, find_symbol, projects that have names but no graph. */
#include "test_framework.h"
#include "test_helpers.h"

#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/constants.h"
#include "foundation/platform.h"
#include "foundation/subprocess.h"
#include "mcp/index_supervisor.h"
#include "mcp/mcp.h"
#include "names/name_index.h"
#include "names/name_project.h"
#include "names/name_stage.h"

#include <yyjson/yyjson.h>

/* ---- a small tree and its own cache ---- */

typedef struct {
    char *base;
    char root[CBM_SZ_1K];
    char index[CBM_SZ_1K];
    char *saved_cache;
} fixture_t;

static void put(const fixture_t *fx, const char *path, const char *text) {
    char full[CBM_SZ_2K];
    snprintf(full, sizeof(full), "%s/%s", fx->root, path);
    th_write_file(full, text);
}

static bool open_fixture(fixture_t *fx) {
    memset(fx, 0, sizeof(*fx));
    fx->base = _strdup(th_mktempdir("cbm-names"));
    char real[CBM_SZ_1K];
    if (!fx->base || !cbm_canonical_path(fx->base, real, sizeof(real))) {
        return false;
    }
    cbm_normalize_path_sep(real);
    snprintf(fx->root, sizeof(fx->root), "%s/tree", real);
    snprintf(fx->index, sizeof(fx->index), "%s/one.names", real);
    char cache[CBM_SZ_1K];
    snprintf(cache, sizeof(cache), "%s/cache", real);
    fx->saved_cache = cbm_env_dup("CBM_CACHE_DIR");
    cbm_setenv("CBM_CACHE_DIR", cache, 1);
    put(fx, "Source/World.h", "class UWorld {\npublic:\n    void Tick(float Delta);\n    int Count;\n};\n");
    put(fx, "Source/World.cpp",
        "#include \"World.h\"\nint Helper() { return 1; }\n"
        "void UWorld::Tick(float Delta) { Count = Helper(); }\n");
    put(fx, "Source/ThirdParty/zip/zip.h", "struct zip_archive { int size; };\nint zip_open(const char *name);\n");
    return true;
}

static void close_fixture(fixture_t *fx) {
    if (fx->saved_cache) {
        cbm_setenv("CBM_CACHE_DIR", fx->saved_cache, 1);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    free(fx->saved_cache);
    th_rmtree(fx->base);
    free(fx->base);
}

static bool run_stage(const fixture_t *fx, bool reuse, cbm_name_report_t *report) {
    cbm_name_stage_opts_t opts = {
        .root = fx->root, .index_path = fx->index, .reuse = reuse, .file_limit_ms = 300, .threads = 4};
    return cbm_name_stage_run(&opts, report);
}

/* "path:line" of the best answer, or "". */
static const char *find(const fixture_t *fx, const char *text) {
    static char at[CBM_SZ_1K];
    at[0] = '\0';
    cbm_name_index_t *ix = cbm_name_index_open(fx->index);
    cbm_name_query_t query = {.text = text, .limit = 1};
    cbm_name_result_t result;
    if (ix && cbm_name_index_search(ix, &query, &result)) {
        if (result.count) {
            snprintf(at, sizeof(at), "%s:%u", result.hits[0].path, result.hits[0].line);
        }
        cbm_name_result_free(&result);
    }
    cbm_name_index_close(ix);
    return at;
}

/* ---- the stage ---- */

TEST(names_stage_scans_once_and_reuses_what_did_not_change) {
    fixture_t fx;
    cbm_name_report_t r;
    ASSERT_TRUE(open_fixture(&fx));
    ASSERT_TRUE(run_stage(&fx, true, &r));
    ASSERT_EQ(r.files, 3);
    ASSERT_EQ(r.scanned, 3);
    ASSERT_EQ(r.reused, 0);
    ASSERT_GT(r.symbols, 5);
    cbm_name_report_free(&r);
    ASSERT_STR_EQ(find(&fx, "uworld"), "Source/World.h:1");

    put(&fx, "Source/World.cpp", "\nint HelperTwo() { return 2; }\n");
    char gone[CBM_SZ_2K];
    snprintf(gone, sizeof(gone), "%s/Source/ThirdParty/zip/zip.h", fx.root);
    ASSERT_EQ(cbm_unlink(gone), 0);
    ASSERT_TRUE(run_stage(&fx, true, &r));
    ASSERT_EQ(r.files, 2);
    ASSERT_EQ(r.scanned, 1);
    ASSERT_EQ(r.reused, 1);
    cbm_name_report_free(&r);
    ASSERT_STR_EQ(find(&fx, "HelperTwo"), "Source/World.cpp:2");
    ASSERT_STR_EQ(find(&fx, "zip_open"), "");
    ASSERT_STR_EQ(find(&fx, "uworld"), "Source/World.h:1");
    close_fixture(&fx);
    PASS();
}

TEST(names_stage_reads_other_encodings_and_inc_files) {
    fixture_t fx;
    cbm_name_report_t r;
    ASSERT_TRUE(open_fixture(&fx));
    put(&fx, "bom.h",
        "\xEF\xBB\xBF"
        "class FirstLine {};\n");
    put(&fx, "code.inc", "static int FromInc() { return 0; }\n");
    put(&fx, "recipe.inc", "do_install() {\n}\n");
    char path[CBM_SZ_2K];
    snprintf(path, sizeof(path), "%s/wide.h", fx.root);
    static const wchar_t wide[] = L"\xFEFF\nclass WideName {};\n";
    FILE *file = cbm_fopen(path, "wb");
    ASSERT_NOT_NULL(file);
    fwrite(wide, sizeof(wchar_t), wcslen(wide), file);
    fclose(file);
    ASSERT_TRUE(run_stage(&fx, false, &r));
    ASSERT_EQ(r.failure_count, 0);
    cbm_name_report_free(&r);
    ASSERT_STR_EQ(find(&fx, "FirstLine"), "bom.h:1");
    ASSERT_STR_EQ(find(&fx, "WideName"), "wide.h:2");
    ASSERT_STR_EQ(find(&fx, "FromInc"), "code.inc:1");
    ASSERT_STR_EQ(find(&fx, "do_install"), "");
    close_fixture(&fx);
    PASS();
}

/* A file that breaks the scanner costs only itself, and not even that if an earlier index has it. */
static int check_broken_file(const char *kind) {
    fixture_t fx;
    cbm_name_report_t r;
    char fault[64];
    ASSERT_TRUE(open_fixture(&fx));
    for (int i = 0; i < 40; i++) {
        char name[32], text[64];
        snprintf(name, sizeof(name), "Many/F%d.cpp", i);
        snprintf(text, sizeof(text), "int Number%d() { return %d; }\n", i, i);
        put(&fx, name, text);
    }
    snprintf(fault, sizeof(fault), "names:%s:F7.cpp", kind);
    cbm_setenv("CBM_TEST_FAULT", fault, 1);
    bool first = run_stage(&fx, true, &r);
    size_t failures = r.failure_count;
    bool named = failures == 1 && strcmp(r.failures[0].path, "Many/F7.cpp") == 0;
    size_t files = r.files;
    cbm_name_report_free(&r);
    cbm_unsetenv("CBM_TEST_FAULT");
    ASSERT_TRUE(first);
    ASSERT_TRUE(named);
    ASSERT_EQ(files, 43);
    ASSERT_STR_EQ(find(&fx, "Number39"), "Many/F39.cpp:1");
    ASSERT_STR_EQ(find(&fx, "Number7"), "");

    ASSERT_TRUE(run_stage(&fx, true, &r)); /* tried again although the file is the same */
    ASSERT_EQ(r.scanned, 1);
    ASSERT_EQ(r.failure_count, 0);
    cbm_name_report_free(&r);
    ASSERT_STR_EQ(find(&fx, "Number7"), "Many/F7.cpp:1");

    put(&fx, "Many/F7.cpp", "\n\nint Number7() { return 77; }\n");
    cbm_setenv("CBM_TEST_FAULT", fault, 1);
    bool again = run_stage(&fx, true, &r);
    cbm_name_report_free(&r);
    cbm_unsetenv("CBM_TEST_FAULT");
    ASSERT_TRUE(again);
    ASSERT_STR_EQ(find(&fx, "Number7"), "Many/F7.cpp:1");
    close_fixture(&fx);
    return 0;
}

TEST(names_stage_survives_a_crash_in_the_scanner) {
    ASSERT_EQ(check_broken_file("crash"), 0);
    ASSERT_EQ(check_broken_file("overflow"), 0);
    PASS();
}

TEST(names_stage_goes_on_when_the_scanner_hangs) {
    ASSERT_EQ(check_broken_file("hang"), 0);
    PASS();
}

TEST(names_stage_keeps_the_old_index_when_cancelled) {
    fixture_t fx;
    cbm_name_report_t r;
    ASSERT_TRUE(open_fixture(&fx));
    ASSERT_TRUE(run_stage(&fx, false, &r));
    cbm_name_report_free(&r);
    atomic_int cancelled = 1;
    put(&fx, "Source/World.h", "class Other {};\n");
    cbm_name_stage_opts_t opts = {.root = fx.root, .index_path = fx.index, .cancelled = &cancelled};
    ASSERT_FALSE(cbm_name_stage_run(&opts, &r));
    ASSERT_TRUE(r.cancelled);
    cbm_name_report_free(&r);
    ASSERT_STR_EQ(find(&fx, "uworld"), "Source/World.h:1");
    close_fixture(&fx);
    PASS();
}

/* ---- the tools ---- */

/* The text of a tool's answer; free() it. */
static char *call(cbm_mcp_server_t *srv, const char *tool, const char *args) {
    char *result = cbm_mcp_handle_tool(srv, tool, args);
    yyjson_doc *doc = result ? yyjson_read(result, strlen(result), 0) : NULL;
    yyjson_val *content = yyjson_obj_get(yyjson_doc_get_root(doc), "content");
    const char *text = yyjson_get_str(yyjson_obj_get(yyjson_arr_get_first(content), "text"));
    char *copy = _strdup(text ? text : "");
    yyjson_doc_free(doc);
    free(result);
    return copy;
}

static bool answers(cbm_mcp_server_t *srv, const char *tool, const char *args, const char *expected) {
    char *text = call(srv, tool, args);
    bool found = strstr(text, expected) != NULL;
    if (!found) {
        printf("\n  %s %s\n  does not say '%s' but:\n%s\n", tool, args, expected, text);
    }
    free(text);
    return found;
}

static char *index_as(cbm_mcp_server_t *srv, const fixture_t *fx, const char *more) {
    char args[CBM_SZ_2K];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\",\"name\":\"small\"%s}", fx->root, more);
    return call(srv, "index_repository", args);
}

TEST(find_symbol_works_without_a_graph) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx));
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    char *text = index_as(srv, &fx, ",\"mode\":\"symbols\"");
    ASSERT_NOT_NULL(strstr(text, "\"status\":\"indexed\""));
    ASSERT_NOT_NULL(strstr(text, "\"files\":3"));
    free(text);
    char path[CBM_SZ_1K];
    snprintf(path, sizeof(path), "%s/cache/small.db", fx.base);
    ASSERT_FALSE(cbm_file_exists(path));

    ASSERT_TRUE(answers(srv, "find_symbol", "{\"project\":\"small\",\"name\":\"worl\"}", "Source/World.h:1"));
    ASSERT_TRUE(answers(srv, "find_symbol", "{\"name\":\"UWorld::Tick\",\"kind\":\"method\"}", "Source/World.cpp:3"));
    ASSERT_TRUE(answers(srv, "find_symbol", "{\"name\":\"tick\",\"kind\":\"type\"}", "total: 0"));
    ASSERT_TRUE(answers(srv, "find_symbol", "{\"name\":\"tick\",\"kind\":\"klass\"}", "unknown kind"));
    ASSERT_TRUE(answers(srv, "find_symbol", "{\"project\":\"small\"}", "name is required"));
    ASSERT_TRUE(answers(srv, "find_symbol", "{\"name\":\"zip\",\"path\":\"Source/ThirdParty/\"}", "zip.h:1"));
    ASSERT_TRUE(answers(srv, "find_symbol", "{\"name\":\"worl\",\"format\":\"json\"}", "\"at\":\"Source/World.h:1\""));

    ASSERT_TRUE(answers(srv, "list_projects", "{}", "small"));
    ASSERT_TRUE(answers(srv, "index_status", "{\"project\":\"small\"}", "names_only"));
    ASSERT_TRUE(answers(srv, "search_graph", "{\"project\":\"small\",\"query\":\"x\"}", "no call graph"));
    ASSERT_TRUE(
        answers(srv, "get_file_outline", "{\"project\":\"small\",\"file_path\":\"Source/World.h\"}", "UWorld::Tick"));
    cbm_mcp_server_t *other = cbm_mcp_server_new(NULL); /* has the index open while it is deleted */
    ASSERT_TRUE(answers(other, "find_symbol", "{\"name\":\"worl\"}", "Source/World.h:1"));
    ASSERT_TRUE(answers(srv, "delete_project", "{\"project\":\"small\"}", "\"deleted\""));
    ASSERT_TRUE(answers(other, "find_symbol", "{\"project\":\"small\",\"name\":\"worl\"}", "not indexed"));
    cbm_mcp_server_free(other);
    ASSERT_FALSE(cbm_name_project_exists("small"));
    ASSERT_TRUE(answers(srv, "find_symbol", "{\"project\":\"small\",\"name\":\"worl\"}", "not indexed"));
    cbm_mcp_server_free(srv);
    close_fixture(&fx);
    PASS();
}

TEST(find_symbol_sees_a_new_index_at_once) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx));
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    free(index_as(srv, &fx, ",\"mode\":\"symbols\""));
    ASSERT_TRUE(answers(srv, "find_symbol", "{\"name\":\"worl\"}", "Source/World.h:1"));
    put(&fx, "Source/World.h", "\n\nclass UWorldTwo {};\n");
    free(index_as(srv, &fx, ",\"mode\":\"symbols\""));
    ASSERT_TRUE(answers(srv, "find_symbol", "{\"name\":\"worldtwo\"}", "Source/World.h:3"));
    cbm_mcp_server_free(srv);
    close_fixture(&fx);
    PASS();
}

/* Both stages index the same files, and the options of the first call hold for the next ones. */
TEST(index_options_are_remembered_and_hold_for_the_graph) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx));
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    char *text = index_as(srv, &fx, "");
    ASSERT_NOT_NULL(strstr(text, "\"files_indexed\":6")); /* with three entries that are no files */
    ASSERT_NOT_NULL(strstr(text, "\"names\":{\"status\":\"ready\""));
    free(text);
    ASSERT_TRUE(answers(srv, "search_graph", "{\"project\":\"small\",\"name_pattern\":\"zip_archive\"}", "zip.h"));

    text = index_as(srv, &fx, ",\"third_party\":\"none\"");
    ASSERT_NOT_NULL(strstr(text, "\"left_out_unused_third_party_files\":1"));
    ASSERT_NOT_NULL(strstr(text, "\"files_indexed\":5"));
    free(text);
    ASSERT_TRUE(answers(srv, "search_graph", "{\"project\":\"small\",\"name_pattern\":\"zip_archive\"}", "total: 0"));

    text = index_as(srv, &fx, "");
    ASSERT_NOT_NULL(strstr(text, "\"third_party\":\"none\""));
    ASSERT_NOT_NULL(strstr(text, "\"files_indexed\":5"));
    free(text);
    text = index_as(srv, &fx, ",\"third_party\":\"some\"");
    ASSERT_NOT_NULL(strstr(text, "used, all or none"));
    free(text);
    text = index_as(srv, &fx, ",\"uproject\":\"No/Such.uproject\"");
    ASSERT_NOT_NULL(strstr(text, "cannot be read"));
    free(text);
    ASSERT_TRUE(answers(srv, "index_status", "{\"project\":\"small\"}", "third_party: none"));
    ASSERT_TRUE(answers(srv, "find_symbol", "{\"name\":\"zip_open\"}", "total: 0"));
    cbm_mcp_server_free(srv);
    close_fixture(&fx);
    PASS();
}

/* ---- files that break the graph stage ---- */

/* The program itself as far as this matters: it indexes in a worker process and prints the answer. */
TEST_ROLE(names_indexing_host) {
    if (argc != 3) {
        return 2;
    }
    cbm_index_supervisor_mark_host();
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    char *text = call(srv, "index_repository", argv[2]);
    printf("%s\n", text);
    free(text);
    cbm_mcp_server_free(srv);
    return 0;
}

static char *index_in_worker(const fixture_t *fx, const char *fault) {
    char args[CBM_SZ_2K], output[CBM_SZ_1K];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\",\"name\":\"small\"}", fx->root);
    snprintf(output, sizeof(output), "%s/answer.txt", fx->base);
    const char *argv[] = {cbm_test_program_path, "names_indexing_host", args, NULL};
    cbm_proc_opts_t opts = {.bin = cbm_test_program_path, .argv = argv, .stdout_file = output};
    cbm_proc_result_t result = {0};
    if (fault) {
        cbm_setenv("CBM_TEST_FAULT", fault, 1);
        cbm_setenv("CBM_INDEX_WORKER_TIMEOUT_S", "3", 1);
    }
    (void)cbm_subprocess_run(&opts, &result);
    cbm_unsetenv("CBM_TEST_FAULT");
    cbm_unsetenv("CBM_INDEX_WORKER_TIMEOUT_S");
    int64_t size = cbm_file_size(output);
    char *text = calloc(size > 0 ? (size_t)size + 1 : 1, 1);
    FILE *file = cbm_fopen(output, "rb");
    if (file) {
        (void)fread(text, 1, size > 0 ? (size_t)size : 0, file);
        fclose(file);
    }
    return text;
}

static int check_quarantine(const char *kind, const char *phase, int more_files) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx));
    put(&fx, "Source/Bad.cpp", "int FromBad() { return 1; }\n");
    for (int i = 0; i < more_files; i++) { /* more than 50 files are extracted in parallel */
        char name[32];
        snprintf(name, sizeof(name), "Many/F%d.cpp", i);
        put(&fx, name, "int f() { return 1; }\n");
    }
    char fault[64], skipped[128];
    snprintf(fault, sizeof(fault), "graph:%s:Bad.cpp", kind);
    snprintf(skipped, sizeof(skipped), "\"phase\":\"%s\"", phase);
    char *text = index_in_worker(&fx, fault);
    if (!strstr(text, "\"skipped_count\":1")) {
        printf("\n%s\n", text);
    }
    ASSERT_NOT_NULL(strstr(text, "\"status\":\"indexed\""));
    ASSERT_NOT_NULL(strstr(text, "\"skipped_count\":1"));
    ASSERT_NOT_NULL(strstr(text, "Source/Bad.cpp"));
    ASSERT_NOT_NULL(strstr(text, skipped));
    free(text);

    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    ASSERT_TRUE(answers(srv, "find_symbol", "{\"name\":\"FromBad\"}", "Source/Bad.cpp:1"));
    ASSERT_TRUE(answers(srv, "search_graph", "{\"project\":\"small\",\"name_pattern\":\"Helper\"}", "World.cpp"));

    /* Remembered: with the same fault the next run does not even try. It does once the file has changed. */
    text = index_in_worker(&fx, fault);
    ASSERT_NOT_NULL(strstr(text, "\"status\":\"indexed\""));
    free(text);
    put(&fx, "Source/Bad.cpp", "\nint FromBad() { return 22; }\n");
    text = index_in_worker(&fx, NULL);
    ASSERT_NOT_NULL(strstr(text, "\"skipped_count\":0"));
    free(text);
    ASSERT_TRUE(answers(srv, "search_graph", "{\"project\":\"small\",\"name_pattern\":\"FromBad\"}", "Bad.cpp"));
    cbm_mcp_server_free(srv);
    close_fixture(&fx);
    return 0;
}

TEST(graph_stage_goes_on_without_a_file_that_crashes_it) {
    ASSERT_EQ(check_quarantine("crash", "crash", 0), 0);
    PASS();
}

TEST(graph_stage_finds_the_crashing_file_among_parallel_ones) {
    ASSERT_EQ(check_quarantine("abort", "crash", 80), 0);
    ASSERT_EQ(check_quarantine("overflow", "crash", 80), 0);
    PASS();
}

TEST(graph_stage_goes_on_without_a_file_that_hangs_it) {
    ASSERT_EQ(check_quarantine("hang", "hang", 80), 0);
    PASS();
}

SUITE(names_stage) {
    RUN_TEST(names_stage_scans_once_and_reuses_what_did_not_change);
    RUN_TEST(names_stage_reads_other_encodings_and_inc_files);
    RUN_TEST(names_stage_survives_a_crash_in_the_scanner);
    RUN_TEST(names_stage_goes_on_when_the_scanner_hangs);
    RUN_TEST(names_stage_keeps_the_old_index_when_cancelled);
    RUN_TEST(find_symbol_works_without_a_graph);
    RUN_TEST(find_symbol_sees_a_new_index_at_once);
    RUN_TEST(index_options_are_remembered_and_hold_for_the_graph);
    RUN_TEST(graph_stage_goes_on_without_a_file_that_crashes_it);
    RUN_TEST(graph_stage_finds_the_crashing_file_among_parallel_ones);
    RUN_TEST(graph_stage_goes_on_without_a_file_that_hangs_it);
}
