/* The first stage of an index and the tools on top of it: what is scanned and reused, files that
 * break a scanner or the graph stage, find_symbol, projects that have names but no graph. */
#include "test_framework.h"
#include "test_helpers.h"

#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/compat_thread.h"
#include "foundation/constants.h"
#include "foundation/platform.h"
#include "foundation/subprocess.h"
#include "mcp/index_supervisor.h"
#include "mcp/mcp.h"
#include "names/name_index.h"
#include "names/name_internal.h"
#include "names/name_project.h"
#include "names/name_source.h"
#include "names/name_stage.h"
#include "names/pool.h"

#include <direct.h>
#include <psapi.h>
#include <tlhelp32.h>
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

/* ---- the threads ---- */

typedef struct {
    atomic_int calls[200];
    atomic_int inner, started;
    HANDLE never;
} pool_test_t;

static void pool_inner(int index, void *context) {
    atomic_fetch_add(&((pool_test_t *)context)->inner, 1);
}

static void pool_outer(int index, void *context) {
    pool_test_t *test = context;
    atomic_fetch_add(&test->calls[index], 1);
    cbm_pool_for(3, 0, pool_inner, test);
}

static void pool_hangs(void *context) {
    pool_test_t *test = context;
    atomic_fetch_add(&test->started, 1);
    WaitForSingleObject(test->never, INFINITE);
    atomic_fetch_sub(&test->started, 1);
}

TEST(names_pool_runs_everything_once_even_beside_hanging_threads) {
    enum { ROUNDS = 300, HANGING = 40 };
    static pool_test_t test;
    memset(&test, 0, sizeof(test));
    test.never = CreateEventW(NULL, TRUE, FALSE, NULL);
    for (int i = 0; i < HANGING; i++) {
        ASSERT_TRUE(cbm_pool_start(pool_hangs, &test));
    }
    for (int round = 0; round < ROUNDS; round++) {
        cbm_pool_for(200, round % 40, pool_outer, &test);
    }
    cbm_pool_for(0, 0, pool_outer, &test);
    for (int i = 0; i < 200; i++) {
        ASSERT_EQ(atomic_load(&test.calls[i]), ROUNDS);
    }
    ASSERT_EQ(atomic_load(&test.inner), 3 * 200 * ROUNDS);
    for (int wait = 0; atomic_load(&test.started) < HANGING && wait < 5000; wait++) {
        Sleep(1);
    }
    ASSERT_EQ(atomic_load(&test.started), HANGING);
    SetEvent(test.never);
    for (int wait = 0; atomic_load(&test.started) && wait < 5000; wait++) {
        Sleep(1);
    }
    ASSERT_EQ(atomic_load(&test.started), 0);
    CloseHandle(test.never);
    PASS();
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

/* All bytes of the index file; free() them. */
static char *index_bytes(const fixture_t *fx, size_t *size) {
    cbm_name_index_settle();
    int64_t bytes = cbm_file_size(fx->index);
    char *data = calloc(1, bytes > 0 ? (size_t)bytes : 1);
    FILE *file = cbm_fopen(fx->index, "rb");
    *size = data && file ? fread(data, 1, bytes > 0 ? (size_t)bytes : 0, file) : 0;
    if (file) {
        fclose(file);
    }
    return data;
}

/* Is the index as it was, and as a run that scans everything would write it? */
static bool is_like_a_fresh_one(const fixture_t *fx) {
    cbm_name_report_t r;
    size_t size = 0, fresh_size = 0;
    char *now = index_bytes(fx, &size);
    bool done = run_stage(fx, false, &r);
    cbm_name_report_free(&r);
    char *fresh = index_bytes(fx, &fresh_size);
    bool same = done && now && fresh && size && size == fresh_size && memcmp(now, fresh, size) == 0;
    free(now);
    free(fresh);
    return same;
}

/* A program that restores the time of a file it changed cannot hide the change. */
TEST(names_stage_sees_a_change_behind_a_restored_time) {
    fixture_t fx;
    cbm_name_report_t r;
    ASSERT_TRUE(open_fixture(&fx));
    ASSERT_TRUE(run_stage(&fx, true, &r));
    cbm_name_report_free(&r);
    wchar_t path[CBM_SZ_1K];
    swprintf_s(path, CBM_SZ_1K, L"%hs/Source/World.h", fx.root);
    FILETIME time;
    HANDLE file = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    ASSERT_NEQ(file, INVALID_HANDLE_VALUE);
    ASSERT_TRUE(GetFileTime(file, NULL, NULL, &time));
    DWORD done = 0;
    ASSERT_TRUE(WriteFile(file, "class UEarth", 12, &done, NULL)); /* was "class UWorld" */
    ASSERT_TRUE(SetFileTime(file, NULL, NULL, &time));
    CloseHandle(file);
    ASSERT_TRUE(run_stage(&fx, true, &r));
    ASSERT_EQ(r.scanned, 1);
    cbm_name_report_free(&r);
    ASSERT_STR_EQ(find(&fx, "UEarth"), "Source/World.h:1");
    close_fixture(&fx);
    PASS();
}

/* A folder becomes a plugin, a project appears: nothing is scanned, and yet the index is the one of
 * a fresh run. */
TEST(names_stage_takes_the_marks_of_unchanged_files_from_the_listing) {
    fixture_t fx;
    cbm_name_report_t r;
    ASSERT_TRUE(open_fixture(&fx));
    put(&fx, "Extra/World.h", "struct FOther { void Tick() {} };\n");
    put(&fx, "Game/Source/Game.h", "struct FGame { void Tick() {} };\n");
    ASSERT_TRUE(run_stage(&fx, true, &r));
    cbm_name_report_free(&r);
    put(&fx, "Extra/Extra.uplugin", "{}");
    ASSERT_TRUE(run_stage(&fx, true, &r));
    ASSERT_EQ(r.scanned, 0);
    ASSERT_EQ(r.reused, 5);
    cbm_name_report_free(&r);
    ASSERT_TRUE(is_like_a_fresh_one(&fx));

    put(&fx, "Game/Game.uproject", "{\"Plugins\": [{\"Name\": \"Extra\", \"Enabled\": true}]}");
    cbm_name_stage_opts_t opts = {
        .root = fx.root, .index_path = fx.index, .reuse = true, .uproject = "Game/Game.uproject", .threads = 4};
    ASSERT_TRUE(cbm_name_stage_run(&opts, &r));
    ASSERT_EQ(r.scanned, 0);
    cbm_name_report_free(&r);
    ASSERT_STR_EQ(find(&fx, "FGame::Tick"), "Game/Source/Game.h:1");
    ASSERT_STR_EQ(find(&fx, "tick"), "Game/Source/Game.h:1"); /* the own project first */
    size_t size = 0, fresh_size = 0;
    char *now = index_bytes(&fx, &size);
    opts.reuse = false;
    ASSERT_TRUE(cbm_name_stage_run(&opts, &r));
    cbm_name_report_free(&r);
    char *fresh = index_bytes(&fx, &fresh_size);
    ASSERT_EQ(size, fresh_size);
    ASSERT_EQ(memcmp(now, fresh, size), 0);
    free(now);
    free(fresh);
    close_fixture(&fx);
    PASS();
}

/* Damage inside of the file is seen before anything is copied from it. */
TEST(names_stage_does_not_copy_from_a_damaged_index) {
    fixture_t fx;
    cbm_name_report_t r;
    ASSERT_TRUE(open_fixture(&fx));
    ASSERT_TRUE(run_stage(&fx, false, &r));
    cbm_name_report_free(&r);
    size_t size = 0;
    char *data = index_bytes(&fx, &size);
    char *name = NULL; /* the class, somewhere in the section with all names */
    for (size_t i = 0; i + 6 < size && !name; i++) {
        name = memcmp(data + i, "UWorld", 6) == 0 ? data + i : NULL;
    }
    ASSERT_NOT_NULL(name);
    memset(name, 0xFF, 6);
    FILE *file = cbm_fopen(fx.index, "wb");
    ASSERT_NOT_NULL(file);
    fwrite(data, 1, size, file);
    fclose(file);
    free(data);
    ASSERT_STR_EQ(find(&fx, "UWorld"), ""); /* a search does not notice */
    ASSERT_TRUE(run_stage(&fx, true, &r));
    ASSERT_EQ(r.scanned, 3);
    ASSERT_EQ(r.reused, 0);
    cbm_name_report_free(&r);
    ASSERT_STR_EQ(find(&fx, "UWorld"), "Source/World.h:1");
    close_fixture(&fx);
    PASS();
}

static bool put_bytes(const fixture_t *fx, const char *path, const void *data, size_t size) {
    char full[CBM_SZ_2K];
    snprintf(full, sizeof(full), "%s/%s", fx->root, path);
    FILE *file = cbm_fopen(full, "wb");
    bool done = file && fwrite(data, 1, size, file) == size;
    return file && fclose(file) == 0 && done;
}

TEST(names_stage_reads_utf16_without_a_mark) {
    fixture_t fx;
    cbm_name_report_t r;
    ASSERT_TRUE(open_fixture(&fx));
    static const wchar_t little[] = L"/* \x041A\x043E\x0434 */\nclass LittleEndian {};\n";
    static const wchar_t text[] = L"// text\nclass BigEndian {};\n";
    wchar_t big[64];
    size_t count = wcslen(text);
    for (size_t i = 0; i < count; i++) {
        big[i] = _byteswap_ushort(text[i]);
    }
    char binary[600] = "class Binary {};\n";
    for (size_t i = 100; i < sizeof(binary); i++) {
        binary[i] = (char)(i % 3 ? i : 0);
    }
    ASSERT_TRUE(put_bytes(&fx, "little.h", little, wcslen(little) * sizeof(wchar_t)));
    ASSERT_TRUE(put_bytes(&fx, "big.h", big, count * sizeof(wchar_t)));
    ASSERT_TRUE(put_bytes(&fx, "binary.h", binary, sizeof(binary)));
    ASSERT_TRUE(put_bytes(&fx, "accident.h", "class Accident\0 {};\nclass Behind {};\nint a, b, c, d;\n", 54));
    ASSERT_TRUE(run_stage(&fx, false, &r));
    ASSERT_EQ(r.failure_count, 1);
    ASSERT_STR_EQ(r.failures[0].path, "binary.h");
    ASSERT_NOT_NULL(strstr(r.failures[0].reason, "zero bytes"));
    cbm_name_report_free(&r);
    ASSERT_STR_EQ(find(&fx, "LittleEndian"), "little.h:2");
    ASSERT_STR_EQ(find(&fx, "BigEndian"), "big.h:2");
    ASSERT_STR_EQ(find(&fx, "Behind"), "accident.h:2");

    /* A file that is no text any more loses its symbols. */
    ASSERT_TRUE(put_bytes(&fx, "big.h", binary, sizeof(binary)));
    ASSERT_TRUE(run_stage(&fx, true, &r));
    ASSERT_EQ(r.failure_count, 2);
    cbm_name_report_free(&r);
    ASSERT_STR_EQ(find(&fx, "BigEndian"), "");
    ASSERT_TRUE(is_like_a_fresh_one(&fx));
    close_fixture(&fx);
    PASS();
}

TEST(names_stage_tells_inc_files_in_cpp_from_others) {
    static const struct {
        const char *file, *text, *name;
        bool found;
    } cases[] = {
        {"port_def.inc", "// Copyright\n\n/* About\n * this */\n#ifndef FROM_PORT\n#define FROM_PORT 1\n#endif\n",
         "FROM_PORT", true},
        {"int128.inc", "constexpr uint64_t Int128Low64(int128 v) { return v.lo_; }\n", "Int128Low64", true},
        {"table.inc", "static\nF32 DecibelTable[ 2 ] =\n{ 1.0F, 2.0F };\n", "DecibelTable", true},
        {"pascal.inc", "{$IFNDEF X}\n{$DEFINE FromPascal}\n{$ENDIF}\nconst FromPascal = 1;\n", "FromPascal", false},
        {"os400.inc", "      /if not defined(ZLIB_H_)\n      /define FromOs400\n", "FromOs400", false},
        {"recipe2.inc", "# define FromRecipe\nSUMMARY = \"x\"\nstatic FromRecipe() {}\n", "FromRecipe", false},
        {"page.inc", "<?php\nclass FromPhp {}\n", "FromPhp", false},
        {"comment.inc", "/* never closed", "closed", false},
        {"empty.inc", "", "empty", false},
        {"app.m", "// Copyright\n#import <UIKit/UIKit.h>\n@interface FromObjC\n@end\n", "FromObjC", true},
        {"grid.m", "(* ::Package:: *)\nBeginPackage[\"x\"]\nFromWolfram::usage = \"y\";\n", "FromWolfram", false},
        {"matrix.m", "% help\nfunction y = FromMatlab(x)\nstruct FromMatlab {};\n", "FromMatlab", false},
    };
    enum { CASES = sizeof(cases) / sizeof(cases[0]) };
    fixture_t fx;
    cbm_name_report_t r;
    ASSERT_TRUE(open_fixture(&fx));
    for (size_t i = 0; i < CASES; i++) {
        put(&fx, cases[i].file, cases[i].text);
    }
    ASSERT_TRUE(run_stage(&fx, false, &r));
    ASSERT_EQ(r.failure_count, 0);
    cbm_name_report_free(&r);
    for (size_t i = 0; i < CASES; i++) {
        const char *at = find(&fx, cases[i].name);
        if (cases[i].found ? strncmp(at, cases[i].file, strlen(cases[i].file)) != 0 : at[0]) {
            printf("%s: %s ", cases[i].file, at);
            FAIL("scanned with the wrong language");
        }
    }
    close_fixture(&fx);
    PASS();
}

/* The scanners read more extensions than the graph stage knows. */
TEST(names_stage_lists_every_extension_of_the_scanners) {
    static const char *const files[] = {"a.mm", "b.m", "c.tcc", "d.hpp11", "e.ispc", "f.isph", "g.cpp", NULL};
    fixture_t fx;
    cbm_name_report_t r;
    ASSERT_TRUE(open_fixture(&fx));
    for (int i = 0; files[i]; i++) {
        char text[64];
        snprintf(text, sizeof(text), "struct Only%c { int Value; };\n", files[i][0]);
        put(&fx, files[i], text);
    }
    ASSERT_TRUE(run_stage(&fx, false, &r));
    ASSERT_EQ(r.files, 3 + 7);
    cbm_name_report_free(&r);
    for (int i = 0; files[i]; i++) {
        char name[16];
        snprintf(name, sizeof(name), "Only%c", files[i][0]);
        ASSERT_EQ(strncmp(find(&fx, name), files[i], strlen(files[i])), 0);
    }
    const char **extensions = cbm_source_extensions();
    for (int i = 0; extensions[i]; i++) {
        for (int k = 0; k < i; k++) {
            ASSERT_STR_NEQ(extensions[i], extensions[k]);
        }
    }
    free((void *)extensions);

    /* ISPC kernels of a library only if everything is wanted. */
    put(&fx, "Source/ThirdParty/zip/kernel.ispc", "export void ZipKernel() {}\n");
    ASSERT_TRUE(run_stage(&fx, false, &r));
    cbm_name_report_free(&r);
    ASSERT_STR_EQ(find(&fx, "ZipKernel"), "");
    cbm_name_stage_opts_t all = {.root = fx.root, .index_path = fx.index, .third_party = CBM_THIRD_PARTY_ALL};
    ASSERT_TRUE(cbm_name_stage_run(&all, &r));
    cbm_name_report_free(&r);
    ASSERT_STR_EQ(find(&fx, "ZipKernel"), "Source/ThirdParty/zip/kernel.ispc:1");
    close_fixture(&fx);
    PASS();
}

/* As in UnrealString.h: three classes share one body, and a macro names the class in it. */
TEST(find_symbol_finds_members_of_a_class_named_by_a_macro) {
    fixture_t fx;
    cbm_name_report_t r;
    ASSERT_TRUE(open_fixture(&fx));
    put(&fx, "Shared.h.inl",
        "class UE_STRING_CLASS {\npublic:\n    int Len() const { return 0; }\n    int "
        "Printf();\n};\n");
    put(&fx, "Wide.h",
        "#pragma once\n#define UE_STRING_CLASS FString\n#include \"Shared.h.inl\"\n#undef "
        "UE_STRING_CLASS\n");
    put(&fx, "Narrow.h",
        "#pragma once\n#define UE_STRING_CLASS FAnsi\n#include \"Shared.h.inl\"\n#undef "
        "UE_STRING_CLASS\n");
    put(&fx, "Other.h", "struct FOther { int Printf(); };\nstruct FText {};\n");
    ASSERT_TRUE(run_stage(&fx, false, &r));
    cbm_name_report_free(&r);
    ASSERT_STR_EQ(find(&fx, "FString::Printf"), "Shared.h.inl:4");
    ASSERT_STR_EQ(find(&fx, "fansi::len"), "Shared.h.inl:3");
    ASSERT_STR_EQ(find(&fx, "FText::Printf"), "");
    ASSERT_STR_EQ(find(&fx, "FOther::Printf"), "Other.h:1");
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

/* A file that breaks the scanner costs only itself, and not even that if an earlier index has it.
 */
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

static int count_threads(void) {
    THREADENTRY32 entry = {.dwSize = sizeof(entry)};
    HANDLE all = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    int count = 0;
    for (BOOL more = Thread32First(all, &entry); more; more = Thread32Next(all, &entry)) {
        count += entry.th32OwnerProcessID == GetCurrentProcessId();
    }
    CloseHandle(all);
    return count;
}

static size_t own_memory(void) {
    PROCESS_MEMORY_COUNTERS memory = {0};
    GetProcessMemoryInfo(GetCurrentProcess(), &memory, sizeof(memory));
    return memory.PagefileUsage;
}

/* A server lives for days: threads that have nothing to do must neither stay nor take their whole stack. */
TEST(names_pool_threads_take_little_and_end) {
    enum { THREADS = 60, MOST_EACH = 1024 * 1024, WAIT_MS = 9000 };
    static pool_test_t test;
    memset(&test, 0, sizeof(test));
    test.never = CreateEventW(NULL, TRUE, FALSE, NULL);
    size_t before = own_memory();
    for (int i = 0; i < THREADS; i++) {
        ASSERT_TRUE(cbm_pool_start(pool_hangs, &test));
    }
    for (int wait = 0; atomic_load(&test.started) < THREADS && wait < 5000; wait++) {
        Sleep(1);
    }
    int most = count_threads();
    ASSERT_GTE(most, THREADS);
    ASSERT_LT(own_memory(), before + (size_t)THREADS * MOST_EACH);
    SetEvent(test.never);
    for (int wait = 0; count_threads() > most - THREADS && wait < WAIT_MS / 10; wait++) {
        Sleep(10);
    }
    ASSERT_LTE(count_threads(), most - THREADS);
    CloseHandle(test.never);
    PASS();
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

/* The thread of a file that is given up may be at the end of it, or at the next one already.
 * Whatever happens: a file is either reported or in the index. */
TEST(names_stage_never_gives_up_the_wrong_file) {
    enum { FILES = 150, FUNCTIONS = 8000 };
    fixture_t fx;
    cbm_name_report_t r;
    ASSERT_TRUE(open_fixture(&fx));
    char *text = malloc(FUNCTIONS * 40);
    ASSERT_NOT_NULL(text);
    for (int i = 0; i < FILES; i++) {
        size_t len = (size_t)sprintf(text, "int Number%d() { return 1; }\n", i);
        for (int k = 0; k < (i % 3 ? 50 : FUNCTIONS); k++) {
            len += (size_t)sprintf(text + len, "int Filler%d(int a) { return a; }\n", k);
        }
        char name[32];
        snprintf(name, sizeof(name), "Many/F%d.cpp", i);
        put(&fx, name, text);
    }
    free(text);
    size_t given_up = 0;
    for (int round = 0; round < 20; round++) {
        cbm_name_stage_opts_t opts = {.root = fx.root, .index_path = fx.index, .file_limit_ms = -1, .threads = 4};
        ASSERT_TRUE(cbm_name_stage_run(&opts, &r));
        bool reported[FILES] = {false};
        for (size_t i = 0; i < r.failure_count; i++) {
            int file = -1;
            if (sscanf(r.failures[i].path, "Many/F%d.cpp", &file) == 1) {
                ASSERT_FALSE(reported[file]);
                reported[file] = true;
                given_up++;
            }
        }
        cbm_name_report_free(&r);
        for (int i = 0; i < FILES; i++) {
            char name[32], place[32];
            snprintf(name, sizeof(name), "Number%d", i);
            snprintf(place, sizeof(place), "Many/F%d.cpp:1", i);
            ASSERT_EQ(strcmp(find(&fx, name), place) == 0, !reported[i]);
        }
    }
    printf("(%zu given up) ", given_up);
    close_fixture(&fx);
    PASS();
}

static void *save_again_and_again(void *context) {
    cbm_name_project_t project = {.name = "busy", .root = "K:/x", .mode = "symbols"};
    for (int i = 0; i < 200; i++) {
        project.files = i;
        if (!cbm_name_project_save(&project)) {
            atomic_store((atomic_int *)context, -1);
            return NULL;
        }
    }
    atomic_store((atomic_int *)context, 1);
    return NULL;
}

/* A search that comes while an index is published must find the description of the project. */
TEST(names_project_is_readable_while_it_is_replaced) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx));
    ASSERT_EQ(cbm_mkdir_p(TH_PATH(fx.base, "cache"), 0755), true);
    cbm_name_project_t project = {.name = "busy", .root = "K:/x"};
    ASSERT_TRUE(cbm_name_project_save(&project));
    atomic_int state = 0;
    cbm_thread_t writer;
    ASSERT_EQ(cbm_thread_create(&writer, 0, save_again_and_again, &state), 0);
    int failed = 0, loaded = 0;
    while (!atomic_load(&state)) {
        cbm_name_project_t now;
        bool done = cbm_name_project_load("busy", &now);
        failed += !done;
        loaded += done;
        cbm_name_project_free(&now);
    }
    cbm_thread_join(&writer);
    ASSERT_EQ(atomic_load(&state), 1);
    ASSERT_EQ(failed, 0);
    ASSERT_GT(loaded, 0);
    close_fixture(&fx);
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

/* ---- a version that stays in memory ---- */

static bool run_in_memory(const fixture_t *fx, cbm_name_report_t *report) {
    cbm_name_stage_opts_t opts = {
        .root = fx->root, .index_path = fx->index, .reuse = true, .threads = 4, .in_memory = true};
    return cbm_name_stage_run(&opts, report);
}

/* Big enough that a few small files are few. */
static void put_ballast(const fixture_t *fx) {
    enum { FILES = 40, LINES = 800 };
    char *text = malloc(LINES * 80), path[64];
    for (int f = 0; f < FILES; f++) {
        size_t used = 0;
        for (int i = 0; i < LINES; i++) {
            used += (size_t)snprintf(text + used, 80, "int Ballast_%d_%d(int a) { return a + %d; }\n", f, i, i);
        }
        snprintf(path, sizeof(path), "Source/Big/Ballast%d.cpp", f);
        put(fx, path, text);
    }
    free(text);
}

/* Do both say the same, byte for byte? Only tokens and lines may stand somewhere else. */
static bool same_index(const cbm_name_index_t *a, const cbm_name_index_t *b) {
    const char *x = (const char *)a->head, *y = (const char *)b->head;
    for (int i = 0; i < NI_SECTION_COUNT; i++) {
        const ni_span_t *in_x = &a->head->span[i], *in_y = &b->head->span[i];
        bool apart = i == NI_TOKENS || i == NI_LINES || i == NI_FILES;
        if (!apart && (in_x->size != in_y->size || memcmp(x + in_x->offset, y + in_y->offset, in_x->size) != 0)) {
            return false;
        }
    }
    for (uint32_t i = 0; i < a->head->files; i++) {
        ni_file_t f = a->files[i], g = b->files[i];
        const uint16_t *f_tokens = a->tokens + f.tokens, *g_tokens = b->tokens + g.tokens;
        const uint8_t *f_lines = a->lines + f.lines, *g_lines = b->lines + g.lines;
        f.tokens = f.lines = g.tokens = g.lines = 0;
        if (memcmp(&f, &g, sizeof(f)) != 0 ||
            memcmp(f_tokens, g_tokens, (f.token_count + (size_t)1) * sizeof(uint16_t)) != 0 ||
            memcmp(f_lines, g_lines, f.line_count) != 0) {
            return false;
        }
    }
    return a->head->files == b->head->files;
}

TEST(names_version_in_memory_equals_a_fresh_index) {
    enum { ROUNDS = 12 };
    fixture_t fx, other;
    cbm_name_report_t r;
    ASSERT_TRUE(open_fixture(&fx));
    put_ballast(&fx);
    ASSERT_TRUE(run_stage(&fx, false, &r));
    cbm_name_report_free(&r);
    uint64_t file = cbm_name_index_file_version(fx.index), before = 0, memory = cbm_name_index_memory();
    ASSERT_EQ(cbm_name_index_version(fx.index), file);
    other = fx;
    snprintf(other.index, sizeof(other.index), "%s.fresh", fx.index);
    for (int i = 0; i < ROUNDS; i++) {
        char name[64], text[256], gone[CBM_SZ_2K];
        snprintf(name, sizeof(name), "Source/Edit%d.cpp", i % 5);
        snprintf(text, sizeof(text),
                 "#include \"World.h\"\nstruct FEdit%d { int Round; };\nint Run%d() { return Helper(); }\n", i % 3, i);
        put(&fx, name, text);
        if (i % 4 == 3) {
            snprintf(gone, sizeof(gone), "%s/Source/Edit%d.cpp", fx.root, (i + 2) % 5);
            (void)cbm_unlink(gone);
        }
        ASSERT_TRUE(run_in_memory(&fx, &r));
        ASSERT_TRUE(r.replaced);
        ASSERT_EQ(r.scanned, 1);
        cbm_name_report_free(&r);
        ASSERT_EQ(cbm_name_index_file_version(fx.index), file); /* nothing was written */
        ASSERT_NEQ(cbm_name_index_version(fx.index), before);
        before = cbm_name_index_version(fx.index);
        ASSERT_NEQ(before, file);
        ASSERT_TRUE(run_stage(&other, false, &r));
        cbm_name_report_free(&r);
        cbm_name_index_t *mine = cbm_name_index_open(fx.index), *fresh = cbm_name_index_open(other.index);
        ASSERT_NOT_NULL(mine);
        ASSERT_NOT_NULL(fresh);
        ASSERT_TRUE(cbm_name_index_verify(mine));
        ASSERT_GT(cbm_name_index_changed(mine), 0);
        ASSERT_TRUE(same_index(mine, fresh));
        /* The tokens of the ballast are still in the file, and take no memory. */
        ASSERT_NOT_NULL(mine->shared.section);
        ASSERT_LT(cbm_name_index_memory() - memory, mine->head->file_size - mine->shared.size + 1);
        ASSERT_GT(mine->shared.token_count, 40 * 800 * 10);
        cbm_name_index_close(mine);
        cbm_name_index_close(fresh);
        snprintf(name, sizeof(name), "Run%d", i);
        char at[CBM_SZ_1K];
        snprintf(at, sizeof(at), "%s", find(&other, name));
        ASSERT_STR_EQ(find(&fx, name), at);
    }
    ASSERT_TRUE(run_in_memory(&fx, &r)); /* nothing to do */
    ASSERT_FALSE(r.replaced);
    cbm_name_report_free(&r);
    ASSERT_EQ(cbm_name_index_version(fx.index), before);
    ASSERT_GT(cbm_name_index_memory(), memory);
    cbm_name_index_forget(fx.index);
    cbm_name_index_settle();
    ASSERT_EQ(cbm_name_index_memory(), memory);
    ASSERT_EQ(cbm_name_index_version(fx.index), file);
    ASSERT_STR_EQ(find(&fx, "FEdit0"), "");
    close_fixture(&fx);
    PASS();
}

/* The file that a version in memory shares may be replaced or deleted: what is open goes on. */
TEST(names_version_in_memory_keeps_the_pages_of_a_file_that_is_gone) {
    fixture_t fx;
    cbm_name_report_t r;
    ASSERT_TRUE(open_fixture(&fx));
    put_ballast(&fx);
    ASSERT_TRUE(run_stage(&fx, false, &r));
    cbm_name_report_free(&r);
    put(&fx, "Source/New.cpp", "int Second() { return 1; }\n");
    ASSERT_TRUE(run_in_memory(&fx, &r));
    cbm_name_report_free(&r);
    cbm_name_index_t *open = cbm_name_index_open(fx.index), *copy = NULL;
    ASSERT_NOT_NULL(open->shared.section);
    ASSERT_TRUE(cbm_name_index_delete(fx.index));
    ASSERT_EQ(cbm_name_index_file_version(fx.index), 0);
    snprintf(fx.index, sizeof(fx.index), "%s/other.names", fx.base);
    ASSERT_TRUE(run_stage(&fx, false, &r));
    cbm_name_report_free(&r);
    copy = cbm_name_index_open(fx.index);
    ASSERT_NOT_NULL(copy);
    ASSERT_TRUE(same_index(open, copy));
    cbm_name_index_close(open);
    cbm_name_index_close(copy);
    close_fixture(&fx);
    PASS();
}

static void count_new(void *context) {
    (*(int *)context)++;
}

/* Who has the old version open hears of a new one, but not when there will be none. */
TEST(names_stage_tells_when_there_will_be_a_new_version) {
    fixture_t fx;
    cbm_name_report_t r;
    int told = 0;
    ASSERT_TRUE(open_fixture(&fx));
    put_ballast(&fx);
    ASSERT_TRUE(run_stage(&fx, false, &r));
    cbm_name_report_free(&r);
    cbm_name_stage_opts_t opts = {.root = fx.root,
                                  .index_path = fx.index,
                                  .reuse = true,
                                  .in_memory = true,
                                  .on_new = count_new,
                                  .on_new_context = &told};
    ASSERT_TRUE(cbm_name_stage_run(&opts, &r));
    ASSERT_FALSE(r.replaced);
    cbm_name_report_free(&r);
    ASSERT_EQ(told, 0);
    put(&fx, "Source/New.cpp", "int Second() { return 1; }\n");
    ASSERT_TRUE(cbm_name_stage_run(&opts, &r));
    ASSERT_TRUE(r.replaced);
    cbm_name_report_free(&r);
    ASSERT_EQ(told, 1);
    close_fixture(&fx);
    PASS();
}

TEST(names_version_in_memory_and_other_writers) {
    fixture_t fx;
    cbm_name_report_t r;
    ASSERT_TRUE(open_fixture(&fx));
    put(&fx, "Source/New.cpp", "int Brand() { return 1; }\n");
    ASSERT_FALSE(run_in_memory(&fx, &r)); /* there is no file yet */
    ASSERT_TRUE(r.too_much);
    cbm_name_report_free(&r);
    put_ballast(&fx);
    ASSERT_TRUE(run_stage(&fx, false, &r));
    cbm_name_report_free(&r);
    /* A file that was settled is still the same version: other processes must not take it for a new one. */
    uint64_t file = cbm_name_index_file_version(fx.index);
    cbm_name_index_settle();
    ASSERT_EQ(cbm_name_index_file_version(fx.index), file);

    put(&fx, "Source/New.cpp", "int Second() { return 1; }\n");
    ASSERT_TRUE(run_in_memory(&fx, &r));
    cbm_name_report_free(&r);
    ASSERT_STR_EQ(find(&fx, "Second"), "Source/New.cpp:1");
    /* Somebody replaces the file, here with what it was: that says nothing about which one is newer, so the version in
     * memory stays until the sources have been asked. */
    size_t size = 0;
    char *bytes = ni_read_file(fx.index, &size);
    ASSERT_NOT_NULL(bytes);
    ASSERT_TRUE(ni_publish(fx.index, bytes, size)); /* as another process does it */
    free(bytes);
    ASSERT_STR_EQ(find(&fx, "Second"), "Source/New.cpp:1");
    /* An open index keeps what it sees, and can be opened again. */
    cbm_name_index_t *open = cbm_name_index_open(fx.index);
    ASSERT_TRUE(run_in_memory(&fx, &r));
    ASSERT_TRUE(r.replaced);
    ASSERT_EQ(r.scanned, 1); /* the file had not seen it */
    cbm_name_report_free(&r);
    cbm_name_index_pin(open);
    cbm_name_index_t *again = cbm_name_index_open(fx.index);
    cbm_name_index_pin(NULL);
    cbm_name_index_close(open);
    ASSERT_GT(cbm_name_index_file_count(again), 40);
    ASSERT_GT(cbm_name_index_changed(again), 0);
    cbm_name_index_close(again);
    /* This time the file is as new as the sources: nothing is left in memory. */
    cbm_name_stage_opts_t apart = {.root = fx.root, .index_path = TH_PATH(fx.base, "apart.names")};
    ASSERT_TRUE(cbm_name_stage_run(&apart, &r));
    cbm_name_report_free(&r);
    bytes = ni_read_file(TH_PATH(fx.base, "apart.names"), &size);
    ASSERT_NOT_NULL(bytes);
    ASSERT_TRUE(ni_publish(fx.index, bytes, size));
    free(bytes);
    ASSERT_TRUE(run_in_memory(&fx, &r));
    ASSERT_FALSE(r.replaced);
    cbm_name_report_free(&r);
    ASSERT_EQ(cbm_name_index_version(fx.index), cbm_name_index_file_version(fx.index));
    ASSERT_STR_EQ(find(&fx, "Second"), "Source/New.cpp:1");

    /* Many edits, or a large part of the tree gone: then the file has to be written. */
    int edits = 0;
    char text[4096];
    memset(text, ' ', sizeof(text));
    for (bool few = true; few && edits < 100; edits++) {
        snprintf(text, sizeof(text), "int Edit%d();", edits);
        text[strlen(text)] = '\n';
        text[sizeof(text) - 1] = '\0';
        put(&fx, "Source/New.cpp", text);
        few = run_in_memory(&fx, &r);
        ASSERT_EQ(few, !r.too_much);
        cbm_name_report_free(&r);
    }
    ASSERT_GT(edits, 2);
    ASSERT_LT(edits, 20);
    ASSERT_TRUE(run_stage(&fx, true, &r)); /* this one takes over what is in memory */
    ASSERT_EQ(r.scanned, 1);
    cbm_name_report_free(&r);
    ASSERT_EQ(cbm_name_index_version(fx.index), cbm_name_index_file_version(fx.index));
    ASSERT_TRUE(is_like_a_fresh_one(&fx));
    char folder[CBM_SZ_2K];
    snprintf(folder, sizeof(folder), "%s/Source/Big", fx.root);
    ASSERT_EQ(th_rmtree(folder), 0);
    ASSERT_FALSE(run_in_memory(&fx, &r));
    ASSERT_TRUE(r.too_much);
    cbm_name_report_free(&r);
    close_fixture(&fx);
    PASS();
}

/* ---- what cannot be read at the moment ---- */

/* Nobody else can read it until the handle is closed. */
static HANDLE keep_for_itself(const fixture_t *fx, const char *path) {
    char full[CBM_SZ_2K];
    snprintf(full, sizeof(full), "%s/%s", fx->root, path);
    wchar_t *wide = cbm_path_to_wide(full);
    HANDLE file = CreateFileW(wide, GENERIC_READ, 0, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    free(wide);
    return file;
}

TEST(names_stage_keeps_what_cannot_be_read_and_says_so) {
    fixture_t fx;
    cbm_name_report_t r;
    ASSERT_TRUE(open_fixture(&fx));
    ASSERT_TRUE(run_stage(&fx, false, &r));
    cbm_name_report_free(&r);
    put(&fx, "Source/World.h", "class UEarth {};\n");
    HANDLE file = keep_for_itself(&fx, "Source/World.h");
    ASSERT_NEQ(file, INVALID_HANDLE_VALUE);
    ASSERT_TRUE(run_stage(&fx, true, &r));
    ASSERT_EQ(r.failure_count, 1);
    ASSERT_STR_EQ(r.failures[0].path, "Source/World.h");
    ASSERT_TRUE(r.failures[0].unread);
    cbm_name_report_free(&r);
    ASSERT_STR_EQ(find(&fx, "uworld"), "Source/World.h:1");
    CloseHandle(file);
    ASSERT_TRUE(run_stage(&fx, true, &r));
    ASSERT_EQ(r.failure_count, 0);
    cbm_name_report_free(&r);
    ASSERT_STR_EQ(find(&fx, "uearth"), "Source/World.h:1");

    /* A folder that cannot be read keeps its files; what changed beside it is seen. */
    HANDLE folder = keep_for_itself(&fx, "Source/ThirdParty");
    ASSERT_NEQ(folder, INVALID_HANDLE_VALUE);
    put(&fx, "Source/World.cpp", "int Beside() { return 1; }\n");
    ASSERT_TRUE(run_stage(&fx, true, &r));
    ASSERT_EQ(r.files, 3);
    ASSERT_EQ(r.failure_count, 1);
    ASSERT_STR_EQ(r.failures[0].path, "Source/ThirdParty/");
    ASSERT_TRUE(r.failures[0].unread);
    cbm_name_report_free(&r);
    ASSERT_STR_EQ(find(&fx, "zip_open"), "Source/ThirdParty/zip/zip.h:2");
    ASSERT_STR_EQ(find(&fx, "Beside"), "Source/World.cpp:1");
    CloseHandle(folder);
    close_fixture(&fx);
    PASS();
}

/* ---- *.Build.cs: the headers that the build puts in front of the sources ---- */

/* The header of the file, with '?' behind it if it is only likely; "" if there is none. */
static const char *forced_header(const fixture_t *fx, const char *path) {
    static char text[CBM_SZ_1K];
    text[0] = '\0';
    cbm_name_index_t *ix = cbm_name_index_open(fx->index);
    int32_t file = ix ? ni_find_file(ix, path) : NI_NONE;
    const ni_forced_t *h = file >= 0 ? &ix->forced[ix->files[file].forced] : NULL;
    for (; h && h->file != NI_NO_ID; h++) {
        size_t len = strlen(text);
        snprintf(text + len, sizeof(text) - len, "%s%s%s", len ? " " : "", ni_file_path(ix, h->file),
                 h->likely ? "?" : "");
    }
    cbm_name_index_close(ix);
    return text;
}

/* Does the index that is brought up to date say the same as one made from nothing, on the disk and in memory? */
static bool stays_equal(const fixture_t *fx, bool in_memory, bool expect_new) {
    fixture_t other = *fx;
    cbm_name_report_t r;
    snprintf(other.index, sizeof(other.index), "%s.fresh", fx->index);
    bool done = in_memory ? run_in_memory(fx, &r) : run_stage(fx, true, &r);
    done = done && r.scanned == 0 && r.replaced == expect_new;
    cbm_name_report_free(&r);
    done = run_stage(&other, false, &r) && done;
    cbm_name_report_free(&r);
    cbm_name_index_t *mine = cbm_name_index_open(fx->index), *fresh = cbm_name_index_open(other.index);
    done = done && mine && fresh && same_index(mine, fresh);
    cbm_name_index_close(mine);
    cbm_name_index_close(fresh);
    return done;
}

#define RULES(BODY) "public class MyGame : ModuleRules { public MyGame() { " BODY " } }\n"

TEST(names_stage_follows_the_rules_of_a_module) {
    fixture_t fx;
    cbm_name_report_t r;
    char path[CBM_SZ_2K];
    ASSERT_TRUE(open_fixture(&fx));
    put_ballast(&fx);
    put(&fx, "Source/Pch.h", "#include \"World.h\"\nvoid FromPch();\n");
    put(&fx, "Source/Sub/Sub.cpp", "int Sub;\n");
    put(&fx, "Source/Sub/Sub.c", "int Plain;\n");
    ASSERT_TRUE(run_stage(&fx, false, &r));
    cbm_name_report_free(&r);
    ASSERT_STR_EQ(forced_header(&fx, "Source/World.cpp"), "");
    for (int in_memory = 0; in_memory < 2; in_memory++) {
        put(&fx, "Source/MyGame.Build.cs", RULES("PrivatePCHHeaderFile = \"Pch.h\";"));
        ASSERT_TRUE(stays_equal(&fx, in_memory, true));
        ASSERT_STR_EQ(forced_header(&fx, "Source/World.cpp"), "Source/Pch.h");
        ASSERT_STR_EQ(forced_header(&fx, "Source/Sub/Sub.cpp"), "Source/Pch.h");
        ASSERT_STR_EQ(forced_header(&fx, "Source/Sub/Sub.c"), ""); /* no header for C++ */
        ASSERT_STR_EQ(forced_header(&fx, "Source/World.h"), "");   /* it is a part of the header */
        ASSERT_STR_EQ(forced_header(&fx, "Source/Pch.h"), "");     /* itself */
        ASSERT_TRUE(stays_equal(&fx, in_memory, false));
        put(&fx, "Source/MyGame.Build.cs", RULES("if (Target.bBuildEditor) { PrivatePCHHeaderFile = \"Pch.h\"; }"));
        ASSERT_TRUE(stays_equal(&fx, in_memory, true));
        ASSERT_STR_EQ(forced_header(&fx, "Source/World.cpp"), "Source/Pch.h?");
        put(&fx, "Source/Sub/Sub.Build.cs", RULES("PCHUsage = PCHUsageMode.NoPCHs;"));
        ASSERT_TRUE(stays_equal(&fx, in_memory, true));
        ASSERT_STR_EQ(forced_header(&fx, "Source/World.cpp"), "Source/Pch.h?");
        ASSERT_STR_EQ(forced_header(&fx, "Source/Sub/Sub.cpp"), "");
        put(&fx, "Source/Sub/Sub.Build.cs", RULES("PrivatePCHHeaderFile = \"../ThirdParty/zip/zip.h\";"));
        ASSERT_TRUE(stays_equal(&fx, in_memory, true));
        ASSERT_STR_EQ(forced_header(&fx, "Source/Sub/Sub.cpp"), "Source/ThirdParty/zip/zip.h");
        snprintf(path, sizeof(path), "%s/Source/Sub/Sub.Build.cs", fx.root);
        ASSERT_EQ(cbm_unlink(path), 0);
        ASSERT_TRUE(stays_equal(&fx, in_memory, true));
        ASSERT_STR_EQ(forced_header(&fx, "Source/Sub/Sub.cpp"), "Source/Pch.h?");
        snprintf(path, sizeof(path), "%s/Source/MyGame.Build.cs", fx.root);
        ASSERT_EQ(cbm_unlink(path), 0);
        ASSERT_TRUE(stays_equal(&fx, in_memory, true));
        ASSERT_STR_EQ(forced_header(&fx, "Source/World.cpp"), "");
    }
    cbm_name_index_forget(fx.index);
    close_fixture(&fx);
    PASS();
}

TEST(names_stage_keeps_the_rules_that_cannot_be_read) {
    fixture_t fx;
    cbm_name_report_t r;
    ASSERT_TRUE(open_fixture(&fx));
    put(&fx, "Source/Pch.h", "void FromPch();\n");
    put(&fx, "Source/MyGame.Build.cs", RULES("PrivatePCHHeaderFile = \"Pch.h\";"));
    ASSERT_TRUE(run_stage(&fx, false, &r));
    cbm_name_report_free(&r);
    static const char *const kept[] = {"Source/MyGame.Build.cs", "Source"};
    for (int i = 0; i < 2; i++) { /* the file, then the whole folder */
        HANDLE held = keep_for_itself(&fx, kept[i]);
        ASSERT_NEQ(held, INVALID_HANDLE_VALUE);
        ASSERT_TRUE(run_stage(&fx, true, &r));
        ASSERT_EQ(r.failure_count, 1);
        ASSERT_TRUE(r.failures[0].unread);
        cbm_name_report_free(&r);
        ASSERT_STR_EQ(forced_header(&fx, "Source/World.cpp"), "Source/Pch.h");
        CloseHandle(held);
    }
    ASSERT_TRUE(stays_equal(&fx, false, false));
    close_fixture(&fx);
    PASS();
}

TEST(names_stage_counts_links_it_does_not_follow) {
    fixture_t fx;
    cbm_name_report_t r;
    ASSERT_TRUE(open_fixture(&fx));
    ASSERT_TRUE(run_stage(&fx, false, &r));
    ASSERT_NULL(r.warnings);
    cbm_name_report_free(&r);
    ASSERT_EQ(th_make_junction(TH_PATH(fx.root, "Source/ThirdParty"), TH_PATH(fx.root, "Source/Linked")), 0);
    ASSERT_EQ(th_make_junction(TH_PATH(fx.root, "Source/ThirdParty"), TH_PATH(fx.root, ".vs")), 0); /* of no interest */
    ASSERT_TRUE(run_stage(&fx, true, &r));
    ASSERT_EQ(r.files, 3);
    ASSERT_NOT_NULL(r.warnings);
    ASSERT_NOT_NULL(strstr(r.warnings, "what is behind them is not indexed: 1\n  Source/Linked"));
    cbm_name_report_free(&r);
    ASSERT_EQ(th_unlink_force(TH_PATH(fx.root, "Source/Linked")), 0);
    ASSERT_EQ(th_unlink_force(TH_PATH(fx.root, ".vs")), 0);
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
    ASSERT_TRUE(answers(srv, "find_symbol", "{\"name\":\"FOther::Tick\"}", "Nothing in that scope"));
    ASSERT_TRUE(answers(srv, "find_symbol", "{\"project\":\"small\"}", "name is required"));
    ASSERT_TRUE(answers(srv, "find_symbol", "{\"name\":\"zip\",\"path\":\"Source/ThirdParty/\"}", "zip.h:1"));
    ASSERT_TRUE(answers(srv, "find_symbol", "{\"name\":\"worl\",\"format\":\"json\"}", "\"at\":\"Source/World.h:1\""));

    ASSERT_TRUE(answers(srv, "list_projects", "{}", "small"));
    ASSERT_TRUE(answers(srv, "index_status", "{\"project\":\"small\"}", "names_only"));
    ASSERT_TRUE(answers(srv, "search_graph", "{\"project\":\"small\",\"query\":\"x\"}", "no graph of C# and Rust"));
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

TEST(index_repository_rescans_on_demand) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx));
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    static const char *const calls[][2] = {{"", "\"scanned\":3"},
                                           {"", "\"scanned\":0,\"reused\":3"},
                                           {",\"rescan\":true", "\"scanned\":3,\"reused\":0"},
                                           {",\"rescan\":false", "\"scanned\":0,\"reused\":3"}};
    for (int i = 0; i < 4; i++) {
        char more[64];
        snprintf(more, sizeof(more), ",\"mode\":\"symbols\"%s", calls[i][0]);
        char *text = index_as(srv, &fx, more);
        ASSERT_NOT_NULL(strstr(text, calls[i][1]));
        free(text);
    }
    cbm_mcp_server_free(srv);
    close_fixture(&fx);
    PASS();
}

/* "small" is a name, also where a folder of that name is in the current directory. */
TEST(index_repository_takes_a_name_as_a_name) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx));
    char folder[CBM_SZ_1K], *here = _getcwd(NULL, 0);
    snprintf(folder, sizeof(folder), "%s/small", fx.base);
    ASSERT_EQ(th_mkdir_p(folder), 0);
    ASSERT_EQ(_chdir(fx.base), 0);
    cbm_mcp_server_t *srv = cbm_mcp_server_new(NULL);
    char *names = index_as(srv, &fx, ",\"mode\":\"symbols\"");
    char *graph = index_as(srv, &fx, "");
    bool status = answers(srv, "index_status", "{\"project\":\"small\"}", "small");
    bool found = answers(srv, "search_graph", "{\"project\":\"small\",\"name_pattern\":\"Helper\"}", "World.cpp");
    int back = _chdir(here);
    free(here);
    ASSERT_EQ(back, 0);
    ASSERT_NOT_NULL(strstr(names, "\"project\":\"small\""));
    ASSERT_NOT_NULL(strstr(graph, "\"project\":\"small\""));
    ASSERT_TRUE(status && found);
    free(names);
    free(graph);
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

/* The program itself as far as this matters: it indexes in a worker process and prints the answer.
 */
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

    /* Remembered: with the same fault the next run does not even try. It does once the file has
     * changed. */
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
    RUN_TEST(names_pool_threads_take_little_and_end);
    RUN_TEST(names_pool_runs_everything_once_even_beside_hanging_threads);
    RUN_TEST(names_stage_sees_a_change_behind_a_restored_time);
    RUN_TEST(names_stage_takes_the_marks_of_unchanged_files_from_the_listing);
    RUN_TEST(names_stage_does_not_copy_from_a_damaged_index);
    RUN_TEST(names_stage_reads_utf16_without_a_mark);
    RUN_TEST(names_stage_tells_inc_files_in_cpp_from_others);
    RUN_TEST(names_stage_lists_every_extension_of_the_scanners);
    RUN_TEST(find_symbol_finds_members_of_a_class_named_by_a_macro);
    RUN_TEST(names_stage_reads_other_encodings_and_inc_files);
    RUN_TEST(names_stage_survives_a_crash_in_the_scanner);
    RUN_TEST(names_stage_goes_on_when_the_scanner_hangs);
    RUN_TEST(names_stage_never_gives_up_the_wrong_file);
    RUN_TEST(names_project_is_readable_while_it_is_replaced);
    RUN_TEST(names_stage_keeps_the_old_index_when_cancelled);
    RUN_TEST(names_version_in_memory_equals_a_fresh_index);
    RUN_TEST(names_version_in_memory_keeps_the_pages_of_a_file_that_is_gone);
    RUN_TEST(names_stage_tells_when_there_will_be_a_new_version);
    RUN_TEST(names_version_in_memory_and_other_writers);
    RUN_TEST(names_stage_keeps_what_cannot_be_read_and_says_so);
    RUN_TEST(names_stage_follows_the_rules_of_a_module);
    RUN_TEST(names_stage_keeps_the_rules_that_cannot_be_read);
    RUN_TEST(names_stage_counts_links_it_does_not_follow);
    RUN_TEST(find_symbol_works_without_a_graph);
    RUN_TEST(find_symbol_sees_a_new_index_at_once);
    RUN_TEST(index_repository_rescans_on_demand);
    RUN_TEST(index_repository_takes_a_name_as_a_name);
    RUN_TEST(index_options_are_remembered_and_hold_for_the_graph);
    RUN_TEST(graph_stage_goes_on_without_a_file_that_crashes_it);
    RUN_TEST(graph_stage_finds_the_crashing_file_among_parallel_ones);
    RUN_TEST(graph_stage_goes_on_without_a_file_that_hangs_it);
}
