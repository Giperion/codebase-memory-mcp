/* The fast listing of source files: what is left out, order, flags, ignore files, links, long paths. */
#include "../src/foundation/compat.h"
#include "test_framework.h"
#include "test_helpers.h"
#include "discover/file_list.h"

#include <string.h>

static const char *const EXTENSIONS[] = {".h", ".cpp", ".cs", NULL};

static char *make_tree(const char *const *files) {
    char *root = th_mktempdir("cbm_list");
    for (size_t i = 0; root && files[i]; i++) {
        th_write_file(TH_PATH(root, files[i]), "int x;\n");
    }
    return root;
}

static bool list_tree(const char *root, cbm_file_list_t *out) {
    cbm_file_list_opts_t opts = {.root = root, .extensions = EXTENSIONS};
    return cbm_file_list_build(&opts, out);
}

/* All paths, joined by blanks, and frees the list. */
static const char *paths_of(cbm_file_list_t *list) {
    static char text[8192];
    text[0] = '\0';
    for (size_t i = 0; i < list->count; i++) {
        snprintf(text + strlen(text), sizeof(text) - strlen(text), "%s%s", i ? " " : "", list->files[i].path);
    }
    cbm_file_list_free(list);
    return text;
}

static const cbm_listed_file_t *find_file(const cbm_file_list_t *list, const char *path) {
    for (size_t i = 0; i < list->count; i++) {
        if (strcmp(list->files[i].path, path) == 0) {
            return &list->files[i];
        }
    }
    return NULL;
}

TEST(file_list_sorted_by_path) {
    static const char *const files[] = {"b.cpp",       "a/z.h", "a.h",    "a/B/c.h", "a-b/x.H",
                                        "a/B-1/d.cpp", "x.txt", "README", "a/b.cs",  NULL};
    char *root = make_tree(files);
    cbm_file_list_t list;
    ASSERT_TRUE(list_tree(root, &list));
    const cbm_listed_file_t *file = find_file(&list, "a.h");
    ASSERT_NOT_NULL(file);
    ASSERT_EQ(file->size, 7);
    ASSERT_TRUE(file->mtime > 0);
    ASSERT_TRUE(file->changed >= file->mtime);
    ASSERT_TRUE(file->id != 0);
    ASSERT_FALSE(file->early);
    ASSERT_EQ(file->flags, 0);
    ASSERT_NULL(list.warnings);
    ASSERT_NULL(list.enabled_plugins);
    ASSERT_STR_EQ(paths_of(&list), "a-b/x.H a.h a/B-1/d.cpp a/B/c.h a/b.cs a/z.h b.cpp");
    th_cleanup(root);
    PASS();
}

TEST(file_list_leaves_out_generated) {
    static const char *const files[] = {"G/Intermediate/a.h",
                                        "G/binaries/a.h",
                                        "G/SAVED/a.h",
                                        "G/DerivedDataCache/a.h",
                                        "G/node_modules/a.h",
                                        ".git/a.h",
                                        ".vs/a.h",
                                        "G/Content/__ExternalActors__/a.h",
                                        "S/obj/a.cs",
                                        "S/bin/a.cs",
                                        "S/S.csproj",
                                        "Source/X.generated.h",
                                        "Source/X.gen.cpp",
                                        "Source/X.init.gen.cpp",
                                        "Source/X.g.cs",
                                        "Source/X.h",
                                        NULL};
    char *root = make_tree(files);
    cbm_file_list_t list;
    ASSERT_TRUE(list_tree(root, &list));
    ASSERT_EQ(list.skipped_dirs, 10);
    ASSERT_STR_EQ(paths_of(&list), "Source/X.h");
    th_cleanup(root);
    PASS();
}

/* All of these exist in the engine as folders with sources. */
TEST(file_list_keeps_legitimate_names) {
    static const char *const files[] = {"E/Source/Developer/DerivedDataCache/a.h",
                                        "E/Source/ThirdParty/X/Binaries/a.h",
                                        "E/Source/ThirdParty/Exr/src/bin/a.h",
                                        "E/Source/P/obj/a.h",
                                        "E/Source/P/Prog/Prog.uproject",
                                        "E/Source/P/Prog/Intermediate/a.h",
                                        "E/Build/a.cs",
                                        "E/Generated/a.h",
                                        "E/Media/a.h",
                                        "E/Tests/a.h",
                                        "E/target/a.h",
                                        "Samples/a.h",
                                        NULL};
    char *root = make_tree(files);
    cbm_file_list_t list;
    ASSERT_TRUE(list_tree(root, &list));
    ASSERT_STR_EQ(paths_of(&list),
                  "E/Build/a.cs E/Generated/a.h E/Media/a.h E/Source/Developer/DerivedDataCache/a.h E/Source/P/obj/a.h "
                  "E/Source/ThirdParty/Exr/src/bin/a.h E/Source/ThirdParty/X/Binaries/a.h E/Tests/a.h E/target/a.h "
                  "Samples/a.h");
    th_cleanup(root);
    PASS();
}

TEST(file_list_cbmignore) {
    static const char *const files[] = {"a/x.h", "b/x.h", "b/keep.h", "c/Intermediate/x.h", ".git/x.h", NULL};
    char *root = make_tree(files);
    th_write_file(TH_PATH(root, ".cbmignore"), "/a/\nb/x.h\n!c/Intermediate/\n!.git/\n");
    cbm_file_list_t list;
    ASSERT_TRUE(list_tree(root, &list));
    ASSERT_STR_EQ(paths_of(&list), "b/keep.h c/Intermediate/x.h");
    th_cleanup(root);
    PASS();
}

TEST(file_list_gitignore_only_for_folders) {
    static const char *const files[] = {
        "out/x.h", "sub/gen/x.h", "sub/deep/gen/x.h", "sub/a.h", "sub/own/.git/x", "sub/own/gen/x.h", "b.h", NULL};
    char *root = make_tree(files);
    th_write_file(TH_PATH(root, ".gitignore"), "/out/\n*.h\n");
    th_write_file(TH_PATH(root, "sub/.gitignore"), "gen/\n!deep/gen/\n");
    cbm_file_list_t list;
    ASSERT_TRUE(list_tree(root, &list));
    ASSERT_NOT_NULL(list.warnings);
    ASSERT_NOT_NULL(strstr(list.warnings, "Left out because of .gitignore: out\n"));
    ASSERT_STR_EQ(paths_of(&list), "b.h sub/a.h sub/deep/gen/x.h sub/own/gen/x.h");
    th_cleanup(root);
    PASS();
}

TEST(file_list_gitignore_of_the_engine_does_not_count) {
    static const char *const files[] = {"Default.uprojectdirs", "Game/Game.uproject", "Game/Source/a.h", NULL};
    char *root = make_tree(files);
    th_write_file(TH_PATH(root, ".gitignore"), "*\n!*/\nGame/\n");
    cbm_file_list_t list;
    ASSERT_TRUE(list_tree(root, &list));
    ASSERT_NULL(list.warnings);
    ASSERT_STR_EQ(paths_of(&list), "Game/Source/a.h");
    th_cleanup(root);

    static const char *const installed[] = {"Engine/Plugins/P/P.uplugin", "Engine/Source/X/lib/a.h", NULL};
    root = make_tree(installed);
    th_write_file(TH_PATH(root, "Engine/Source/X/.gitignore"), "lib/\n");
    ASSERT_TRUE(list_tree(TH_PATH(root, "Engine"), &list));
    ASSERT_STR_EQ(paths_of(&list), "Source/X/lib/a.h");
    th_cleanup(root);
    PASS();
}

TEST(file_list_does_not_follow_links) {
    static const char *const files[] = {"real/a.h", NULL};
    char *root = make_tree(files);
    ASSERT_EQ(th_make_junction(TH_PATH(root, "real"), TH_PATH(root, "link")), 0);
    ASSERT_EQ(th_make_junction(root, TH_PATH(root, "real/loop")), 0);
    cbm_file_list_t list;
    ASSERT_TRUE(list_tree(root, &list));
    ASSERT_STR_EQ(paths_of(&list), "real/a.h");
    ASSERT_EQ(th_unlink_force(TH_PATH(root, "real/loop")), 0);
    ASSERT_EQ(th_unlink_force(TH_PATH(root, "link")), 0);
    th_cleanup(root);
    PASS();
}

TEST(file_list_long_and_unicode_paths) {
    char *root = th_mktempdir("cbm_list");
    char path[1000];
    snprintf(path, sizeof(path), "%s", root);
    for (int i = 0; i < 6; i++) {
        snprintf(path + strlen(path), sizeof(path) - strlen(path), "/%050d", i);
    }
    snprintf(path + strlen(path), sizeof(path) - strlen(path), "/\xD0\x9A\xD0\xBE\xD0\xB4.h");
    ASSERT_EQ(th_write_file(path, "x"), 0);
    cbm_file_list_t list;
    ASSERT_TRUE(list_tree(root, &list));
    ASSERT_EQ(list.count, 1);
    ASSERT_STR_EQ(list.files[0].path, path + strlen(root) + 1);
    cbm_file_list_free(&list);
    th_cleanup(root);
    PASS();
}

TEST(file_list_threads_agree) {
    enum { DIRS = 60, FILES = 5 };
    char *root = th_mktempdir("cbm_list");
    char name[64];
    for (int d = 0; d < DIRS; d++) {
        for (int f = 0; f < FILES; f++) {
            snprintf(name, sizeof(name), "d%d/e%d/f%d.cpp", d % 7, d, f);
            th_write_file(TH_PATH(root, name), "x");
        }
    }
    for (int threads = 1; threads <= 32; threads *= 2) {
        cbm_file_list_opts_t opts = {.root = root, .extensions = EXTENSIONS, .threads = threads};
        cbm_file_list_t list;
        ASSERT_TRUE(cbm_file_list_build(&opts, &list));
        ASSERT_EQ(list.count, DIRS * FILES);
        for (size_t i = 1; i < list.count; i++) {
            ASSERT_TRUE(strcmp(list.files[i - 1].path, list.files[i].path) < 0);
        }
        cbm_file_list_free(&list);
    }
    th_cleanup(root);
    PASS();
}

/* What on_files() got: every path with a blank behind it. */
typedef struct {
    SRWLOCK lock;
    char paths[4096];
    size_t count;
    uint32_t flags;
} early_t;

static void take_early(void *context, const cbm_listed_file_t *files, size_t count) {
    early_t *early = context;
    AcquireSRWLockExclusive(&early->lock);
    for (size_t i = 0; i < count; i++) {
        size_t used = strlen(early->paths);
        snprintf(early->paths + used, sizeof(early->paths) - used, "%s ", files[i].path);
        early->flags |= files[i].flags;
        early->count += files[i].early && files[i].size == 7 && files[i].changed;
    }
    ReleaseSRWLockExclusive(&early->lock);
}

/* Files come early if nothing can leave them out any more, and `early` says which. */
TEST(file_list_passes_on_files_while_it_runs) {
    static const char *const files[] = {"a.h",    "x/b.h", "x/ThirdParty/c.h", "P/P.uplugin", "P/Source/d.h",
                                        "x/no.h", NULL};
    char *root = make_tree(files);
    th_write_file(TH_PATH(root, ".cbmignore"), "no.h\n");
    for (int third_party_none = 0; third_party_none < 2; third_party_none++) {
        early_t early = {.lock = SRWLOCK_INIT};
        cbm_file_list_opts_t opts = {.root = root,
                                     .extensions = EXTENSIONS,
                                     .third_party = third_party_none ? CBM_THIRD_PARTY_NONE : CBM_THIRD_PARTY_USED,
                                     .on_files = take_early,
                                     .on_files_context = &early};
        cbm_file_list_t list;
        ASSERT_TRUE(cbm_file_list_build(&opts, &list));
        ASSERT_EQ(list.count, third_party_none ? 3 : 4);
        ASSERT_EQ(early.count, list.count);
        ASSERT_EQ(early.flags & CBM_FILEF_PLUGIN, CBM_FILEF_PLUGIN); /* known although the .uplugin is in its parent */
        for (size_t i = 0; i < list.count; i++) {
            ASSERT_TRUE(list.files[i].early);
            ASSERT_NOT_NULL(strstr(early.paths, list.files[i].path));
        }
        cbm_file_list_free(&list);
    }
    /* With a project to be found, plugins and third-party code have to wait. */
    early_t early = {.lock = SRWLOCK_INIT};
    cbm_file_list_opts_t opts = {.root = root,
                                 .extensions = EXTENSIONS,
                                 .find_uproject = true,
                                 .on_files = take_early,
                                 .on_files_context = &early};
    cbm_file_list_t list;
    ASSERT_TRUE(cbm_file_list_build(&opts, &list));
    ASSERT_EQ(list.count, 4);
    ASSERT_EQ(early.count, 2);
    ASSERT_NOT_NULL(strstr(early.paths, "a.h "));
    ASSERT_NOT_NULL(strstr(early.paths, "x/b.h "));
    ASSERT_FALSE(find_file(&list, "P/Source/d.h")->early);
    ASSERT_FALSE(find_file(&list, "x/ThirdParty/c.h")->early);
    cbm_file_list_free(&list);
    th_cleanup(root);
    PASS();
}

TEST(file_list_third_party_flag) {
    static const char *const files[] = {"lib/a.h",
                                        "src/ThirdParty/x/a.h",
                                        "src/third_party/a.h",
                                        "src/3rdParty/a.h",
                                        "src/ThirdPartyEncoder/a.h",
                                        "vendor/a.h",
                                        NULL};
    char *root = make_tree(files);
    cbm_file_list_opts_t opts = {.root = root, .extensions = EXTENSIONS};
    cbm_file_list_t list;
    ASSERT_TRUE(cbm_file_list_build(&opts, &list));
    ASSERT_EQ(list.count, 6);
    ASSERT_EQ(find_file(&list, "lib/a.h")->flags, 0);
    ASSERT_EQ(find_file(&list, "src/ThirdPartyEncoder/a.h")->flags, 0);
    ASSERT_EQ(find_file(&list, "src/ThirdParty/x/a.h")->flags, CBM_FILEF_THIRD_PARTY);
    ASSERT_EQ(find_file(&list, "src/third_party/a.h")->flags, CBM_FILEF_THIRD_PARTY);
    ASSERT_EQ(find_file(&list, "vendor/a.h")->flags, CBM_FILEF_THIRD_PARTY);
    cbm_file_list_free(&list);
    opts.third_party = CBM_THIRD_PARTY_NONE;
    ASSERT_TRUE(cbm_file_list_build(&opts, &list));
    ASSERT_EQ(list.unused_third_party_files, 4);
    ASSERT_STR_EQ(paths_of(&list), "lib/a.h src/ThirdPartyEncoder/a.h");
    th_cleanup(root);
    PASS();
}

TEST(file_list_bad_root) {
    cbm_file_list_t list;
    ASSERT_FALSE(list_tree("C:/no/such/folder/cbm", &list));
    ASSERT_NOT_NULL(list.warnings);
    cbm_file_list_free(&list);
    PASS();
}

SUITE(file_list) {
    RUN_TEST(file_list_sorted_by_path);
    RUN_TEST(file_list_leaves_out_generated);
    RUN_TEST(file_list_keeps_legitimate_names);
    RUN_TEST(file_list_cbmignore);
    RUN_TEST(file_list_gitignore_only_for_folders);
    RUN_TEST(file_list_gitignore_of_the_engine_does_not_count);
    RUN_TEST(file_list_does_not_follow_links);
    RUN_TEST(file_list_long_and_unicode_paths);
    RUN_TEST(file_list_threads_agree);
    RUN_TEST(file_list_passes_on_files_while_it_runs);
    RUN_TEST(file_list_third_party_flag);
    RUN_TEST(file_list_bad_root);
}
