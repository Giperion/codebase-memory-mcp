/* Plugins and third-party modules of an Unreal Engine project, on small made-up engines. */
#include "../src/foundation/compat.h"
#include "test_framework.h"
#include "test_helpers.h"
#include "discover/file_list.h"
#include "discover/ue_module.h"
#include "discover/ue_project.h"

#include <string.h>

static const char *const EXTENSIONS[] = {".h", NULL};

static char root[300];

/* An engine and an empty project Game; every plugin and module gets a header a.h. */
static void begin(const char *uproject) {
    snprintf(root, sizeof(root), "%s", th_mktempdir("cbm_ue"));
    th_write_file(TH_PATH(root, "Default.uprojectdirs"), "");
    th_write_file(TH_PATH(root, "Engine/Config/Base.ini"), "");
    th_write_file(TH_PATH(root, "Engine/Source/Runtime/Core/Core.h"), "");
    th_mkdir_p(TH_PATH(root, "Engine/Plugins"));
    th_write_file(TH_PATH(root, "Game/Source/Game.h"), "");
    th_write_file(TH_PATH(root, "Game/Game.uproject"), uproject);
}

static void plugin(const char *dir, const char *descriptor) {
    char path[600];
    const char *slash = strrchr(dir, '/');
    snprintf(path, sizeof(path), "%s/%s/%s.uplugin", root, dir, slash + 1);
    th_write_file(path, descriptor);
    snprintf(path, sizeof(path), "%s/%s/a.h", root, dir);
    th_write_file(path, "");
}

static void module(const char *dir, const char *name, const char *rules) {
    char path[600];
    snprintf(path, sizeof(path), "%s/%s/%s.Build.cs", root, dir, name);
    th_write_file(path, rules);
    snprintf(path, sizeof(path), "%s/%s/a.h", root, dir);
    th_write_file(path, "");
}

static bool list_game(cbm_file_list_t *list) {
    cbm_file_list_opts_t opts = {.root = root, .extensions = EXTENSIONS, .uproject = "Game/Game.uproject"};
    return cbm_file_list_build(&opts, list);
}

static const char *plugins_of(cbm_file_list_t *list) {
    static char text[4096];
    text[0] = '\0';
    for (size_t i = 0; i < list->enabled_plugin_count; i++) {
        snprintf(text + strlen(text), sizeof(text) - strlen(text), "%s%s", i ? " " : "", list->enabled_plugins[i]);
    }
    return text;
}

static const cbm_listed_file_t *listed(const cbm_file_list_t *list, const char *path) {
    for (size_t i = 0; i < list->count; i++) {
        if (strcmp(list->files[i].path, path) == 0) {
            return &list->files[i];
        }
    }
    return NULL;
}

static void end(cbm_file_list_t *list) {
    cbm_file_list_free(list);
    th_cleanup(root);
}

TEST(ue_plugins_defaults_and_dependencies) {
    begin(
        "{ // a comment\n \"Plugins\": [ {\"Name\": \"off\", \"Enabled\": false,}, {\"Name\": \"Asked\", \"Enabled\": "
        "true, \"SupportedTargetPlatforms\": [\"Linux\"]}, ], }");
    plugin("Engine/Plugins/On", "{\"EnabledByDefault\": true, \"Plugins\": [{\"Name\": \"Dep\", \"Enabled\": true}, "
                                "{\"Name\": \"NoDep\", \"Enabled\": false}]}");
    plugin("Engine/Plugins/Group/Dep", "{\"EnabledByDefault\": false, \"Plugins\": [{\"Name\": \"DepOfDep\", "
                                       "\"Enabled\": true, \"Optional\": true}]}");
    plugin("Engine/Plugins/DepOfDep", "{}");
    plugin("Engine/Plugins/NoDep", "{}");
    plugin("Engine/Plugins/Off", "{\"EnabledByDefault\": true}");
    plugin("Engine/Plugins/Asked", "\xEF\xBB\xBF{\"Installed\": false}");
    plugin("Game/Plugins/Mine", "{}");
    cbm_file_list_t list;
    ASSERT_TRUE(list_game(&list));
    ASSERT_STR_EQ(plugins_of(&list), "Asked Dep DepOfDep Mine On");
    ASSERT_NULL(listed(&list, "Engine/Plugins/NoDep/a.h"));
    ASSERT_NULL(listed(&list, "Engine/Plugins/Off/a.h"));
    ASSERT_EQ(list.unused_plugin_files, 2);
    ASSERT_EQ(listed(&list, "Engine/Plugins/Group/Dep/a.h")->flags, CBM_FILEF_PLUGIN);
    ASSERT_EQ(listed(&list, "Game/Plugins/Mine/a.h")->flags, CBM_FILEF_PLUGIN | CBM_FILEF_PROJECT);
    ASSERT_EQ(listed(&list, "Game/Source/Game.h")->flags, CBM_FILEF_PROJECT);
    ASSERT_EQ(listed(&list, "Engine/Source/Runtime/Core/Core.h")->flags, 0);
    ASSERT_NULL(list.warnings);
    end(&list);
    PASS();
}

/* A plugin the project switches off is still used when an enabled one needs it. */
TEST(ue_plugins_dependency_beats_disable) {
    begin("{\"Plugins\": [{\"Name\": \"B\", \"Enabled\": false}, {\"Name\": \"Gone\", \"Enabled\": true}]}");
    plugin("Engine/Plugins/A", "{\"EnabledByDefault\": true, \"Plugins\": [{\"Name\": \"B\", \"Enabled\": true}]}");
    plugin("Engine/Plugins/B", "{\"EnabledByDefault\": true}");
    cbm_file_list_t list;
    ASSERT_TRUE(list_game(&list));
    ASSERT_STR_EQ(plugins_of(&list), "A B");
    ASSERT_NOT_NULL(strstr(list.warnings, "Plugin Gone, wanted by Game.uproject, was not found."));
    end(&list);
    PASS();
}

TEST(ue_plugins_platform_and_target_lists) {
    begin("{\"Plugins\": ["
          "{\"Name\": \"Mac\", \"Enabled\": true, \"PlatformAllowList\": [\"Mac\"]},"
          "{\"Name\": \"Win\", \"Enabled\": true, \"WhitelistPlatforms\": [\"Win64\", \"Mac\"]},"
          "{\"Name\": \"NotWin\", \"Enabled\": true, \"PlatformDenyList\": [\"Win64\"]},"
          "{\"Name\": \"Editor\", \"Enabled\": true, \"TargetAllowList\": [\"Editor\"]},"
          "{\"Name\": \"Server\", \"Enabled\": true, \"TargetAllowList\": [\"Server\"]},"
          "{\"Name\": \"NoShip\", \"Enabled\": true, \"TargetConfigurationDenyList\": [\"Shipping\"]}]}");
    static const char *const names[] = {"Mac", "Win", "NotWin", "Editor", "Server", "NoShip", NULL};
    char dir[100];
    for (int i = 0; names[i]; i++) {
        snprintf(dir, sizeof(dir), "Engine/Plugins/%s", names[i]);
        plugin(dir, "{}");
    }
    plugin("Engine/Plugins/OnlyMac",
           "{\"EnabledByDefault\": true, \"HasExplicitPlatforms\": true, \"SupportedTargetPlatforms\": [\"Mac\"]}");
    cbm_file_list_t list;
    ASSERT_TRUE(list_game(&list));
    ASSERT_STR_EQ(plugins_of(&list), "Editor NoShip Win");
    end(&list);
    PASS();
}

TEST(ue_plugins_disable_engine_defaults) {
    begin("{\"DisableEnginePluginsByDefault\": true}");
    plugin("Engine/Plugins/A", "{\"EnabledByDefault\": true}");
    plugin("Game/Plugins/Mine", "{\"EnabledByDefault\": true}");
    cbm_file_list_t list;
    ASSERT_TRUE(list_game(&list));
    ASSERT_STR_EQ(plugins_of(&list), "Mine");
    end(&list);
    PASS();
}

TEST(ue_plugins_target_rules) {
    begin("{\"Plugins\": [{\"Name\": \"C\", \"Enabled\": true}]}");
    static const char *const names[] = {"A", "B", "C", "D", "E", "F", NULL};
    char dir[100];
    for (int i = 0; names[i]; i++) {
        snprintf(dir, sizeof(dir), "Engine/Plugins/%s", names[i]);
        plugin(dir, i < 2 ? "{}" : "{\"EnabledByDefault\": true}");
    }
    th_write_file(TH_PATH(root, "Game/Source/GameEditor.Target.cs"),
                  "public class GameEditorTarget : TargetRules {\n public GameEditorTarget(TargetInfo Target) {\n"
                  "  Type = TargetType.Editor;\n  if (X) { EnablePlugins.AddRange(new string[] { \"A\", @\"B\" }); }\n"
                  "  // DisablePlugins.Add(\"F\");\n  DisablePlugins.Add(\"C\");\n  DisablePlugins.Add(\"D\");\n"
                  "  if (Y) DisablePlugins.Add(\"E\");\n } }\n");
    cbm_file_list_t list;
    ASSERT_TRUE(list_game(&list));
    ASSERT_STR_EQ(plugins_of(&list), "A B E F");
    end(&list);
    PASS();
}

/* Same name: the plugin of the project wins, then the higher version. A platform extension goes with its parent. */
TEST(ue_plugins_same_name_and_extensions) {
    begin("{\"Plugins\": [{\"Name\": \"Two\", \"Enabled\": true}, {\"Name\": \"Rig\", \"Enabled\": true}]}");
    plugin("Engine/Plugins/a/Two", "{\"Version\": 1}");
    plugin("Engine/Plugins/b/Two", "{\"Version\": 2}");
    plugin("Engine/Plugins/Over", "{\"Version\": 9, \"EnabledByDefault\": true}");
    plugin("Game/Plugins/Over", "{\"Version\": 1}");
    plugin("Engine/Plugins/Rig", "{}");
    plugin("Engine/Platforms/PS5/Plugins/Rig_PS5", "{\"bIsPluginExtension\": true}");
    plugin("Engine/Platforms/PS5/Plugins/Other_PS5", "{\"bIsPluginExtension\": true}");
    cbm_file_list_t list;
    ASSERT_TRUE(list_game(&list));
    ASSERT_STR_EQ(plugins_of(&list), "Over Rig Two");
    ASSERT_NULL(listed(&list, "Engine/Plugins/a/Two/a.h"));
    ASSERT_NOT_NULL(listed(&list, "Engine/Plugins/b/Two/a.h"));
    ASSERT_NULL(listed(&list, "Engine/Plugins/Over/a.h"));
    ASSERT_NOT_NULL(listed(&list, "Game/Plugins/Over/a.h"));
    ASSERT_NOT_NULL(listed(&list, "Engine/Platforms/PS5/Plugins/Rig_PS5/a.h"));
    ASSERT_NULL(listed(&list, "Engine/Platforms/PS5/Plugins/Other_PS5/a.h"));
    end(&list);
    PASS();
}

/* Not in a Plugins folder: no plugin. Of another project: not this project's. Own but "not by default": taken. */
TEST(ue_plugins_elsewhere) {
    begin("{\"AdditionalPluginDirectories\": [\"../Shared\"]}");
    plugin("Engine/Source/Developer/Tracker", "{}");
    plugin("Samples/Lyra/Plugins/Lyra", "{}");
    plugin("Shared/Common", "{}");
    plugin("Game/Plugins/Feature", "{\"EnabledByDefault\": false}");
    plugin("Game/Plugins/Feature/Tests/Inner", "{}");
    cbm_file_list_t list;
    ASSERT_TRUE(list_game(&list));
    ASSERT_STR_EQ(plugins_of(&list), "Common Feature");
    ASSERT_NOT_NULL(listed(&list, "Engine/Source/Developer/Tracker/a.h"));
    ASSERT_NOT_NULL(listed(&list, "Game/Plugins/Feature/Tests/Inner/a.h"));
    ASSERT_NULL(listed(&list, "Samples/Lyra/Plugins/Lyra/a.h"));
    end(&list);
    PASS();
}

/* UnrealBuildTool builds a module the project names although its plugin is not enabled. */
TEST(ue_plugins_named_by_a_module) {
    begin("{}");
    plugin("Engine/Plugins/Net", "{}");
    module("Engine/Plugins/Net/Source/NetCode", "NetCode", "");
    plugin("Engine/Plugins/Tool", "{}");
    module("Engine/Plugins/Tool/Source/ToolCode", "ToolCode", "");
    module("Engine/Source/Programs/Prog", "Prog", "PrivateDependencyModuleNames.Add(\"ToolCode\");");
    module("Game/Source/Game", "Game",
           "PrivateDependencyModuleNames.AddRange(new string[] { \"Core\", \"NetCode\" });");
    cbm_file_list_t list;
    ASSERT_TRUE(list_game(&list));
    ASSERT_EQ(list.enabled_plugin_count, 0);
    ASSERT_NOT_NULL(listed(&list, "Engine/Plugins/Net/a.h"));
    ASSERT_NULL(listed(&list, "Engine/Plugins/Tool/a.h"));
    end(&list);
    PASS();
}

TEST(ue_third_party_used) {
    begin("{\"Plugins\": [{\"Name\": \"P\", \"Enabled\": true}]}");
    plugin("Engine/Plugins/P", "{}");
    plugin("Engine/Plugins/Q", "{}");
    module("Engine/Plugins/P/Source/P", "P", "AddEngineThirdPartyPrivateStaticDependencies(Target, \"zlib\");");
    module("Engine/Plugins/P/Source/ThirdParty/Own", "Own", "");
    module("Engine/Plugins/Q/Source/Q", "Q", "AddEngineThirdPartyPrivateStaticDependencies(Target, \"OnlyQ\");");
    module(
        "Engine/Source/Runtime/Core", "Core",
        "PublicSystemIncludePaths.Add(Path.Combine(Target.UEThirdPartySourceDirectory, \"ByPath/inc\")); // \"Dead\"");
    module("Engine/Source/ThirdParty/zlib", "ZLib", "class ZLib : ModuleRules { X(\"Deep\", \"zlib-1.3\"); }");
    module("Engine/Source/ThirdParty/zlib/zlib-1.3", "x", "");
    th_write_file(TH_PATH(root, "Engine/Source/ThirdParty/zlib/zlib-1.2.8/old.h"), "");
    module("Engine/Source/ThirdParty/Vendor/Deep", "Deep", "");
    module("Engine/Source/ThirdParty/Vendor/Unused", "Unused", "");
    module("Engine/Source/ThirdParty/Dead", "Dead", "");
    module("Engine/Source/ThirdParty/OnlyQ", "OnlyQ", "");
    module("Engine/Source/ThirdParty/ByPath", "UEByPath", "");
    module("Engine/Platforms/PS5/Source/ThirdParty/zlib", "zlib_PS5", "class zlib_PS5 : ZLib {}");
    th_write_file(TH_PATH(root, "Engine/Source/ThirdParty/NoRules/a.h"), "");
    th_write_file(TH_PATH(root, "Engine/Extras/ThirdPartyNotUE/x/a.h"), "");
    cbm_file_list_t list;
    ASSERT_TRUE(list_game(&list));
    ASSERT_NOT_NULL(listed(&list, "Engine/Source/ThirdParty/zlib/a.h"));
    ASSERT_NOT_NULL(listed(&list, "Engine/Source/ThirdParty/zlib/zlib-1.3/a.h"));
    ASSERT_NULL(listed(&list, "Engine/Source/ThirdParty/zlib/zlib-1.2.8/old.h"));
    ASSERT_NOT_NULL(listed(&list, "Engine/Source/ThirdParty/Vendor/Deep/a.h"));
    ASSERT_NULL(listed(&list, "Engine/Source/ThirdParty/Vendor/Unused/a.h"));
    ASSERT_NULL(listed(&list, "Engine/Source/ThirdParty/Dead/a.h"));
    ASSERT_NULL(listed(&list, "Engine/Source/ThirdParty/OnlyQ/a.h"));
    ASSERT_NOT_NULL(listed(&list, "Engine/Source/ThirdParty/ByPath/a.h"));
    ASSERT_NOT_NULL(listed(&list, "Engine/Platforms/PS5/Source/ThirdParty/zlib/a.h"));
    ASSERT_NOT_NULL(listed(&list, "Engine/Source/ThirdParty/NoRules/a.h"));
    ASSERT_NULL(listed(&list, "Engine/Extras/ThirdPartyNotUE/x/a.h"));
    ASSERT_NULL(listed(&list, "Engine/Plugins/P/Source/ThirdParty/Own/a.h"));
    cbm_file_list_free(&list);

    cbm_file_list_opts_t opts = {
        .root = root, .extensions = EXTENSIONS, .uproject = "Game/Game.uproject", .third_party = CBM_THIRD_PARTY_ALL};
    ASSERT_TRUE(cbm_file_list_build(&opts, &list));
    ASSERT_NOT_NULL(listed(&list, "Engine/Source/ThirdParty/Dead/a.h"));
    ASSERT_EQ(list.unused_third_party_files, 0);
    end(&list);
    PASS();
}

TEST(ue_project_found_by_itself) {
    begin("{}");
    plugin("Engine/Plugins/A", "{}");
    th_write_file(TH_PATH(root, "Templates/T/T.uproject"), "{}");
    th_write_file(TH_PATH(root, "Samples/Games/L/L.uproject"), "{}");
    th_write_file(TH_PATH(root, "Engine/Programs/P/P.uproject"), "{}");
    cbm_file_list_opts_t opts = {.root = root, .extensions = EXTENSIONS, .find_uproject = true};
    cbm_file_list_t list;
    ASSERT_TRUE(cbm_file_list_build(&opts, &list));
    ASSERT_NOT_NULL(list.uproject);
    ASSERT_NOT_NULL(strstr(list.uproject, "/Game/Game.uproject"));
    ASSERT_STR_EQ(list.project_dir, "Game");
    ASSERT_EQ(listed(&list, "Game/Source/Game.h")->flags, CBM_FILEF_PROJECT);
    ASSERT_NULL(listed(&list, "Engine/Plugins/A/a.h"));
    cbm_file_list_free(&list);

    th_write_file(TH_PATH(root, "Second/Second.uproject"), "{}");
    ASSERT_TRUE(cbm_file_list_build(&opts, &list));
    ASSERT_NULL(list.uproject);
    ASSERT_NOT_NULL(strstr(list.warnings, "Second/Second.uproject"));
    ASSERT_NOT_NULL(listed(&list, "Engine/Plugins/A/a.h"));
    end(&list);
    PASS();
}

/* Engine indexed alone, the project somewhere else. */
TEST(ue_project_outside_the_root) {
    begin("{}");
    plugin("Engine/Plugins/A", "{}");
    plugin("Engine/Plugins/B", "{}");
    plugin("Game/Plugins/Mine", "{\"Plugins\": [{\"Name\": \"A\", \"Enabled\": true}]}");
    char engine[400], project[400];
    snprintf(engine, sizeof(engine), "%s/Engine", root);
    snprintf(project, sizeof(project), "%s/Game/Game.uproject", root);
    cbm_file_list_opts_t opts = {.root = engine, .extensions = EXTENSIONS, .uproject = project};
    cbm_file_list_t list;
    ASSERT_TRUE(cbm_file_list_build(&opts, &list));
    ASSERT_STR_EQ(plugins_of(&list), "A Mine");
    ASSERT_NOT_NULL(listed(&list, "Plugins/A/a.h"));
    ASSERT_NULL(listed(&list, "Plugins/B/a.h"));
    ASSERT_NULL(list.project_dir);
    ASSERT_NOT_NULL(strstr(list.warnings, "not below the indexed folder"));
    end(&list);
    PASS();
}

TEST(ue_project_unreadable) {
    begin("{ broken");
    cbm_file_list_t list;
    ASSERT_FALSE(list_game(&list));
    ASSERT_NOT_NULL(strstr(list.warnings, "Game.uproject"));
    end(&list);
    PASS();
}

TEST(ue_third_party_names) {
    ASSERT_TRUE(cbm_is_third_party_name("ThirdParty", 10));
    ASSERT_TRUE(cbm_is_third_party_name("Third-Party", 11));
    ASSERT_TRUE(cbm_is_third_party_name("ThirdPartyNotUE", 15));
    ASSERT_FALSE(cbm_is_third_party_name("ThirdPartyEncoder", 17));
    ASSERT_FALSE(cbm_is_third_party_name("External", 8));
    ASSERT_FALSE(cbm_is_third_party_name("", 0));
    PASS();
}

/* ---- the headers that a module gets from the build ---- */

/* "A.h B.h?": '?' stands for likely. */
static const char *headers_of(const char *rules) {
    static char text[1024];
    CBMArena arena;
    cbm_ue_module_t module;
    cbm_arena_init(&arena);
    cbm_ue_module_read(&arena, rules, &module);
    text[0] = '\0';
    for (size_t i = 0; i < module.count; i++) {
        size_t len = strlen(text);
        snprintf(text + len, sizeof(text) - len, "%s%s%s", len ? " " : "", module.headers[i].path,
                 module.headers[i].likely ? "?" : "");
    }
    cbm_arena_destroy(&arena);
    return text;
}

TEST(ue_module_headers) {
#define IN_RULES(BODY) headers_of("using System;\npublic class A : ModuleRules { public A() : base(T) {\n" BODY "\n} }")
#define PCH "PrivatePCHHeaderFile = "
    ASSERT_STR_EQ(IN_RULES(PCH "\"Private/A.h\";"), "Private/A.h");
    ASSERT_STR_EQ(IN_RULES("PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs; this." PCH "@\"Private\\A.h\";"),
                  "Private/A.h");
    ASSERT_STR_EQ(IN_RULES("// " PCH "\"A.h\";\n/* " PCH "\"A.h\"; */"), "");
    ASSERT_STR_EQ(IN_RULES("if (" PCH "= \"A.h\") { x = 1; }"), "");
    ASSERT_STR_EQ(IN_RULES(PCH "Path.Combine(ModuleDirectory, \"Private\", \"A.h\");"), "Private/A.h");
    ASSERT_STR_EQ(IN_RULES(PCH "ModuleDirectory + \"/A.h\";"), "/A.h");
    /* What is not known is not guessed. */
    ASSERT_STR_EQ(IN_RULES(PCH "\"Private/\" + Name + \".h\";"), "");
    ASSERT_STR_EQ(IN_RULES(PCH "$\"Private/{Name}.h\";"), "");
    /* The last one counts; what stands under a condition may be there instead. */
    ASSERT_STR_EQ(IN_RULES(PCH "\"A.h\"; " PCH "\"B.h\";"), "B.h");
    ASSERT_STR_EQ(IN_RULES(PCH "\"A.h\"; " PCH "null;"), "");
    ASSERT_STR_EQ(IN_RULES(PCH "\"A.h\"; if (Target.bBuildEditor) " PCH "\"B.h\";"), "A.h? B.h?");
    ASSERT_STR_EQ(IN_RULES("if (X) { " PCH "\"A.h\"; } else { " PCH "\"B.h\"; }"), "A.h? B.h?");
    ASSERT_STR_EQ(IN_RULES(PCH "Target.bBuildEditor ? \"A.h\" : \"B.h\";"), "A.h? B.h?");
    ASSERT_STR_EQ(IN_RULES("#if UE_5_0_OR_LATER\n" PCH "\"A.h\";\n#endif\n"), "A.h?");
    ASSERT_STR_EQ(IN_RULES("#if UE_5_0_OR_LATER\nint x;\n#endif\n" PCH "\"A.h\";"), "A.h");
    ASSERT_STR_EQ(IN_RULES("if (X) { char c = '}'; } " PCH "\"A.h\";"), "A.h");
    /* Without precompiled headers, or when the sources include them. */
    ASSERT_STR_EQ(IN_RULES("PCHUsage = PCHUsageMode.NoPCHs; " PCH "\"A.h\";"), "");
    ASSERT_STR_EQ(IN_RULES(PCH "\"A.h\"; PCHUsage = ModuleRules.PCHUsageMode.UseSharedPCHs;"), "");
    ASSERT_STR_EQ(IN_RULES(PCH "\"A.h\"; PCHUsage = PCHUsageMode.NoSharedPCHs;"), "A.h");
    ASSERT_STR_EQ(IN_RULES(PCH "\"A.h\"; if (X) { PCHUsage = PCHUsageMode.NoPCHs; }"), "A.h?");
    ASSERT_STR_EQ(IN_RULES("ForceIncludeFiles.Add(\"A.h\"); PCHUsage = PCHUsageMode.NoPCHs;"), "A.h");
    ASSERT_STR_EQ(IN_RULES("ForceIncludeFiles.AddRange(new string[] { \"A.h\", \"B.h\" }); " PCH "\"C.h\";"),
                  "A.h B.h C.h");
    PASS();
}

TEST(ue_module_header_paths) {
    CBMArena arena;
    cbm_arena_init(&arena);
    ASSERT_STR_EQ(cbm_ue_module_path(&arena, "Game/Source/A", "Private/A.h"), "Game/Source/A/Private/A.h");
    ASSERT_STR_EQ(cbm_ue_module_path(&arena, "Game/Source/A", "../B/./Public//B.h"), "Game/Source/B/Public/B.h");
    ASSERT_STR_EQ(cbm_ue_module_path(&arena, "A", "../B.h"), "B.h");
    ASSERT_STR_EQ(cbm_ue_module_path(&arena, "", "A.h"), "A.h");
    ASSERT_NULL(cbm_ue_module_path(&arena, "A", "../../B.h"));
    cbm_arena_destroy(&arena);
    PASS();
}

SUITE(ue_project) {
    RUN_TEST(ue_plugins_defaults_and_dependencies);
    RUN_TEST(ue_plugins_dependency_beats_disable);
    RUN_TEST(ue_plugins_platform_and_target_lists);
    RUN_TEST(ue_plugins_disable_engine_defaults);
    RUN_TEST(ue_plugins_target_rules);
    RUN_TEST(ue_plugins_same_name_and_extensions);
    RUN_TEST(ue_plugins_elsewhere);
    RUN_TEST(ue_plugins_named_by_a_module);
    RUN_TEST(ue_third_party_used);
    RUN_TEST(ue_project_found_by_itself);
    RUN_TEST(ue_project_outside_the_root);
    RUN_TEST(ue_project_unreadable);
    RUN_TEST(ue_third_party_names);
    RUN_TEST(ue_module_headers);
    RUN_TEST(ue_module_header_paths);
}
