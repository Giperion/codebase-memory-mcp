/* The tools for C and C++ on the index of names and references: find_references, trace_path, search_graph,
 * get_code_snippet, get_file_outline, check_index_coverage, and how changed files get into the answers.
 *
 * What the old graph of C and C++ was tested for by lsp_resolution_probe, matrix_known_classes, lang_contract,
 * convergence_probe and others is asked here once more of the index that took its place. */
#include "test_framework.h"
#include "test_helpers.h"

#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/constants.h"
#include "foundation/platform.h"
#include "foundation/subprocess.h"
#include "mcp/folder_watch.h"
#include "mcp/index_supervisor.h"
#include "mcp/mcp.h"
#include "mcp/mcp_code.h"
#include "mcp/mcp_names.h"
#include "mcp/mcp_refs.h"
#include "names/name_index.h"
#include "names/name_internal.h"
#include "names/name_project.h"

#include <yyjson/yyjson.h>

/* ---- a small tree and its own cache ---- */

typedef struct {
    char *base;
    char root[CBM_SZ_1K];
    char *saved_cache;
    cbm_mcp_server_t *srv;
} fixture_t;

static void put(const fixture_t *fx, const char *path, const char *text) {
    char full[CBM_SZ_2K];
    snprintf(full, sizeof(full), "%s/%s", fx->root, path);
    th_write_file(full, text);
}

static bool open_empty(fixture_t *fx) {
    memset(fx, 0, sizeof(*fx));
    fx->base = _strdup(th_mktempdir("cbm-code"));
    char real[CBM_SZ_1K], cache[CBM_SZ_1K];
    if (!fx->base || !cbm_canonical_path(fx->base, real, sizeof(real))) {
        return false;
    }
    cbm_normalize_path_sep(real);
    snprintf(fx->root, sizeof(fx->root), "%s/tree", real);
    snprintf(cache, sizeof(cache), "%s/cache", real);
    fx->saved_cache = cbm_env_dup("CBM_CACHE_DIR");
    cbm_setenv("CBM_CACHE_DIR", cache, 1);
    fx->srv = cbm_mcp_server_new(NULL);
    return fx->srv != NULL;
}

static const char world_h[] = "#pragma once\n"
                              "class UObject {\n"
                              "public:\n"
                              "    virtual void Tick(float Delta);\n"
                              "};\n"
                              "class AActor : public UObject {\n"
                              "public:\n"
                              "    void Tick(float Delta) override;\n"
                              "    AActor *Owner();\n"
                              "    UPROPERTY()\n"
                              "    int Health;\n"
                              "};\n"
                              "class APawn : public AActor {\n"
                              "public:\n"
                              "    void Tick(float Delta) override;\n"
                              "};\n"
                              "class FTimer {\n"
                              "public:\n"
                              "    void Tick(float Delta);\n"
                              "};\n"
                              "enum EMode { Walk, Swim };\n"
                              "#define TWICE(x) ((x) + (x))\n"
                              "int Free(int a);\n"
                              "int Unused();\n";
static const char world_cpp[] = "#include \"World.h\"\n"
                                "void UObject::Tick(float Delta) {}\n"
                                "void AActor::Tick(float Delta) { UObject::Tick(Delta); Health = Free(2); }\n"
                                "AActor *AActor::Owner() { return this; }\n"
                                "void APawn::Tick(float Delta) { Owner()->Tick(Delta); Owner()->Tick(1);\n"
                                "    Owner()->Tick(2); }\n"
                                "void FTimer::Tick(float Delta) {}\n"
                                "int Free(int a) { return TWICE(a); }\n"
                                "int Unused() { return 0; }\n";
static const char use_cpp[] = "#include \"World.h\"\n"
                              "void Run(AActor *Actor, UObject *Object, FTimer &Timer, EMode Mode) {\n"
                              "    Actor->Tick(1);\n"
                              "    Object->Tick(1);\n"
                              "    Timer.Tick(1);\n"
                              "    if (Mode == Swim) { Unknown->Tick(1); }\n"
                              "    int (*p)(int) = &Free;\n"
                              "}\n"
                              "void Outer(APawn *Pawn) { Run(Pawn, Pawn, *(FTimer *)0, Walk); }\n"
                              "void Top() { Outer(0); }\n";
static const char gear_cs[] = "namespace Mill {\n"
                              "class Gear {\n"
                              "    public void Turn() { Grind(); }\n"
                              "    void Grind() { }\n"
                              "}\n"
                              "}\n";

static char *call(const fixture_t *fx, const char *tool, const char *args) {
    char *result = cbm_mcp_handle_tool(fx->srv, tool, args);
    yyjson_doc *doc = result ? yyjson_read(result, strlen(result), 0) : NULL;
    yyjson_val *content = yyjson_obj_get(yyjson_doc_get_root(doc), "content");
    const char *text = yyjson_get_str(yyjson_obj_get(yyjson_arr_get_first(content), "text"));
    char *copy = _strdup(text ? text : "");
    yyjson_doc_free(doc);
    free(result);
    return copy;
}

/* Does the answer have `expected` (and not have it, with a '!' in front)? */
static bool answers(const fixture_t *fx, const char *tool, const char *args, const char *expected) {
    char *text = call(fx, tool, args);
    bool absent = expected[0] == '!';
    bool right = (strstr(text, expected + absent) != NULL) != absent;
    if (!right) {
        printf("\n  %s %s\n  %s '%s':\n%s\n", tool, args, absent ? "says" : "does not say", expected + absent, text);
    }
    free(text);
    return right;
}

static bool index_tree(const fixture_t *fx, const char *more) {
    char args[CBM_SZ_2K];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\",\"name\":\"small\"%s}", fx->root, more);
    return answers(fx, "index_repository", args, "\"status\":\"indexed\"");
}

static bool open_fixture(fixture_t *fx, const char *mode) {
    if (!open_empty(fx)) {
        return false;
    }
    put(fx, "World.h", world_h);
    put(fx, "World.cpp", world_cpp);
    put(fx, "Use.cpp", use_cpp);
    put(fx, "Mill/Gear.cs", gear_cs);
    return index_tree(fx, mode);
}

static void close_fixture(fixture_t *fx) {
    cbm_mcp_server_free(fx->srv);
    cbm_name_index_settle();
    if (fx->saved_cache) {
        cbm_setenv("CBM_CACHE_DIR", fx->saved_cache, 1);
    } else {
        cbm_unsetenv("CBM_CACHE_DIR");
    }
    free(fx->saved_cache);
    th_rmtree(fx->base);
    free(fx->base);
}

#define SYMBOLS ",\"mode\":\"symbols\""
#define REFS(args, expected) ASSERT_TRUE(answers(&fx, "find_references", "{\"project\":\"small\"," args "}", expected))

/* ---- find_references ---- */

TEST(references_callers_are_grouped_and_told_apart) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx, SYMBOLS));
    /* One line per function, the path once; the call through UObject* may arrive in AActor. */
    REFS("\"name\":\"AActor::Tick\",\"relation\":\"callers\"",
         "[exact]\n"
         "Use.cpp\n"
         "  3 Run\n"
         "World.cpp\n"
         "  5x2,6 APawn::Tick\n"
         "[through a base class: virtual calls that may arrive here]\n");
    REFS("\"name\":\"AActor::Tick\",\"relation\":\"callers\"", "target: \"AActor::Tick virtual method World.cpp:3");
    REFS("\"name\":\"AActor::Tick\",\"relation\":\"callers\"", "\nexact: 4\nthrough_base: 1\nunresolved: 1\n");
    REFS("\"name\":\"AActor::Tick\",\"relation\":\"callers\"", "why_unresolved: \"1: ");
    REFS("\"name\":\"AActor::Tick\",\"relation\":\"callers\"", "![unresolved");
    REFS("\"name\":\"AActor::Tick\",\"relation\":\"callers\",\"unresolved\":true",
         "[unresolved: may or may not mean it]\nUse.cpp\n  6 Run (");
    REFS("\"name\":\"AActor::Tick\",\"relation\":\"callers\",\"unresolved\":true", "![exact]");
    REFS("\"name\":\"FTimer::Tick\",\"relation\":\"callers\"", "[exact]\nUse.cpp\n  5 Run\n");
    REFS("\"name\":\"AActor::Tick\",\"relation\":\"callers\",\"code\":true", "  3 Run | Actor->Tick(1);\n");
    REFS("\"name\":\"AActor::Tick\",\"relation\":\"callers\",\"path\":\"World\"", "below: World\n");
    /* Who changes the signature has to change the overrides, too, whichever way he asks. */
    REFS("\"name\":\"UObject::Tick\",\"relation\":\"callers\"", "virtual: \"2 overrides; a call through");
    REFS("\"name\":\"UObject::Tick\"", "virtual: \"2 overrides; a call through");
    REFS("\"name\":\"APawn::Tick\"", "!virtual: ");
    close_fixture(&fx);
    PASS();
}

TEST(references_uses_of_every_kind_of_symbol) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx, SYMBOLS));
    REFS("\"name\":\"AActor::Health\"", "World.cpp\n  3(write) AActor::Tick\n");
    REFS("\"name\":\"AActor::Health\",\"relation\":\"writes\"", "[exact]\nWorld.cpp\n  3 AActor::Tick\n");
    REFS("\"name\":\"AActor::Tick\",\"relation\":\"writes\"", "asks about a field or variable");
    REFS("\"name\":\"AActor::Health\"", "reflected field World.h:11");
    REFS("\"name\":\"AActor::Health\"", "not_visible: \"reflected: Blueprints");
    REFS("\"name\":\"AActor::Health\",\"relation\":\"callers\"", "relation: uses\n"); /* nobody calls a field */
    REFS("\"name\":\"TWICE\"", "target: \"TWICE macro World.h:22\"");
    REFS("\"name\":\"TWICE\"", "  8 Free\n");
    REFS("\"name\":\"FTimer\"", "  9 Outer\n");
    REFS("\"name\":\"EMode::Swim\"", "Use.cpp\n  6 Run\n"); /* the scope that people see */
    REFS("\"name\":\"Swim\"", "target: \"EMode::Swim enum_member World.h:21\"");
    /* A name without a call is a use, but no caller. */
    REFS("\"name\":\"Free\"", "  7(named) Run\n");
    REFS("\"name\":\"Free\",\"relation\":\"callers\"", "uses_without_call: \"1, relation=uses lists them\"");
    close_fixture(&fx);
    PASS();
}

TEST(references_callees_overrides_and_chains) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx, SYMBOLS));
    REFS("\"name\":\"AActor::Tick\",\"relation\":\"callees\"",
         "[in AActor::Tick World.cpp:3]\n  3 UObject::Tick World.h:4");
    REFS("\"name\":\"AActor::Tick\",\"relation\":\"callees\"", "  3 Free World.cpp:8\n");
    REFS("\"name\":\"Free\",\"relation\":\"callees\"", "  8(macro) TWICE World.h:22\n");
    REFS("\"name\":\"UObject::Tick\",\"relation\":\"overrides\"",
         "\ntotal: 2\nWorld.h\n  8 AActor::Tick\n  15 APawn::Tick\n");
    REFS("\"name\":\"APawn::Tick\",\"relation\":\"overridden\"", "World.h\n  8 AActor::Tick\n  4 UObject::Tick\n");
    REFS("\"name\":\"FTimer\",\"relation\":\"overrides\"", "asks about a function, but FTimer is a class");
    REFS("\"name\":\"FTimer::Tick\",\"relation\":\"callers\",\"depth\":3", "\ncallers: 3\n");
    REFS("\"name\":\"FTimer::Tick\",\"relation\":\"callers\",\"depth\":3",
         "[level 1: 1 callers]\nUse.cpp\n  5 Run\n"
         "[level 2: 1 callers]\nUse.cpp\n  9 Outer -> Run\n"
         "[level 3: 1 callers]\nUse.cpp\n  10 Top -> Outer\n");
    REFS("\"name\":\"Top\",\"relation\":\"callees\",\"depth\":2",
         "[level 1: 1 callees]\nUse.cpp\n  9 Outer\n[level 2: 1 callees]\nUse.cpp\n  2 Run <- Outer\n");
    /* Paging a chain keeps the names of functions on other pages. */
    REFS("\"name\":\"FTimer::Tick\",\"relation\":\"callers\",\"depth\":3,\"limit\":1,\"offset\":1",
         "shown: \"2-2 of 3\"\nnext_offset: 2\n");
    REFS("\"name\":\"FTimer::Tick\",\"relation\":\"callers\",\"depth\":3,\"limit\":1,\"offset\":1",
         "  9 Outer -> Run\n");
    REFS("\"name\":\"Run\",\"relation\":\"friends\"", "relation must be uses, writes, callers");
    close_fixture(&fx);
    PASS();
}

TEST(references_ask_back_when_the_name_is_ambiguous) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx, SYMBOLS));
    REFS("\"name\":\"Tick\"", "ambiguous: 4\n");
    REFS("\"name\":\"Tick\"", "  AActor::Tick method World.cpp:3 ");
    REFS("\"name\":\"Tick\"", "  FTimer::Tick method World.cpp:7 1\n"); /* with its number of places */
    REFS("\"name\":\"Tick\"", "![exact]");
    /* By place: the declaration, the definition, or a line in the body. */
    REFS("\"name\":\"World.h:15\",\"relation\":\"callees\"", "target: \"APawn::Tick");
    REFS("\"name\":\"World.cpp:6\",\"relation\":\"callees\"", "target: \"APawn::Tick");
    REFS("\"name\":\"World.cpp:7:14\",\"relation\":\"callers\"", "target: \"FTimer::Tick");
    /* Of several symbols on a line the one around them is meant, and the others are named. */
    REFS("\"name\":\"World.h:21\"", "target: \"EMode enum World.h:21\"\nsame_line: \"EMode::Walk, EMode::Swim\"\n");
    REFS("\"name\":\"World.h:21\",\"kind\":\"enum_member\"", "ambiguous: 2\n");
    REFS("\"name\":\"World.h:21\",\"kind\":\"enum_member\"",
         "\n  EMode::Walk enum_member World.h:21 1\n  EMode::Swim enum_member World.h:21 1\n");
    REFS("\"name\":\"World.h:900\"", "No symbol stands at World.h:900");
    REFS("\"name\":\"Nowhere.h:1\"", "not in the index");

    /* A macro, a function and a method of one name are three things. "::Twin" is the one at file level. */
    put(&fx, "Twin.h", "int Twin(int a);\nstruct FTwins { int Twin(int a); };\n");
    put(&fx, "TwinUse.cpp",
        "#include \"Twin.h\"\nint a() { return Twin(1); }\nint b(FTwins &t) { return t.Twin(2); }\n");
    REFS("\"name\":\"Twin\"", "same_name: \"1 other, not counted here: FTwins::Twin method Twin.h:2 (1 places)\"");
    REFS("\"name\":\"Twin\"", "[exact]\nTwinUse.cpp\n  2 a\n");
    REFS("\"name\":\"::Twin\"", "[exact]\nTwinUse.cpp\n  2 a\n");
    REFS("\"name\":\"Twin\"", "\ntotal: 1\n");
    REFS("\"name\":\"Twin\",\"relation\":\"callers\",\"depth\":2", "[level 1: 1 callers]\nTwinUse.cpp\n  2 a\n");
    REFS("\"name\":\"FTwins::Twin\"", "[exact]\nTwinUse.cpp\n  3 b\n");
    put(&fx, "TwinMacro.h", "#define Twin(a) (a)\n");
    REFS("\"name\":\"Twin\"", "[exact]\nTwinUse.cpp\n  2 a\n"); /* nobody uses the macro */
    put(&fx, "TwinMacroUse.cpp", "#include \"TwinMacro.h\"\nint c = Twin(1);\n");
    REFS("\"name\":\"Twin\"", "ambiguous: 3\n");
    REFS("\"name\":\"Twin\",\"kind\":\"macro\"", "target: \"Twin macro TwinMacro.h:1");
    REFS("\"name\":\"TwinMacro.h:1\"", "target: \"Twin macro TwinMacro.h:1");
    close_fixture(&fx);
    PASS();
}

/* All questions behind one call share one deadline, and a cancelled call asks nothing more. */
/* Two old libraries define a word of the language: nobody uses these macros, and the answer says why there are none. */
TEST(references_of_a_word_of_the_language) {
    fixture_t fx;
    ASSERT_TRUE(open_empty(&fx));
    put(&fx, "One/Old.h", "#define nullptr 0\n");
    put(&fx, "Two/Old.h", "#define nullptr 0\n");
    put(&fx, "Use.cpp", "int *P = nullptr;\n");
    ASSERT_TRUE(index_tree(&fx, SYMBOLS));
    REFS("\"name\":\"nullptr\"", "ambiguous: 2\nplaces: 0\n");
    REFS("\"name\":\"nullptr\"", "incomplete: \"the language has a word of this name");
    close_fixture(&fx);
    PASS();
}

TEST(references_of_a_place_show_that_place) {
    fixture_t fx;
    ASSERT_TRUE(open_empty(&fx));
    put(&fx, "A/Own.h",
        "#include \"Z/Traits.h\"\nstruct FOwn {};\n\ntemplate <> struct TTraits<FOwn> {\n    int Own; };\n");
    put(&fx, "Z/Traits.h", "#pragma once\n\n\n\n\n\ntemplate <typename T> struct TTraits {\n    int A; };\n");
    put(&fx, "N/Other.h", "namespace Other {\ntemplate <typename T> struct TTraits {\n    int B; }; }\n");
    put(&fx, "Use.cpp", "#include \"A/Own.h\"\nTTraits<int> X;\n");
    ASSERT_TRUE(index_tree(&fx, SYMBOLS));
    REFS("\"name\":\"Z/Traits.h:7\"", "target: \"TTraits struct Z/Traits.h:7\"");
    REFS("\"name\":\"A/Own.h:4\"", "target: \"TTraits struct A/Own.h:4\"");
    REFS("\"name\":\"N/Other.h:2\"", "Other::TTraits");
    close_fixture(&fx);
    PASS();
}

TEST(references_end_with_the_deadline_of_the_call) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx, SYMBOLS));
    cbm_name_cache_t *cache = cbm_name_cache_new();
    atomic_int cancelled = 0;
    cbm_code_request_t request = {
        .cache = cache, .project = "small", .args = "{\"name\":\"Free\"}", .cancelled = &cancelled, .deadline = 1};
    for (int i = 0; i < 3; i++) {
        bool unknown = false;
        char *error = NULL, *text = cbm_code_references(&request, &unknown, &error);
        const char *expected[] = {"the time for one call is over", "cancelled", "[exact]"};
        ASSERT_NOT_NULL(strstr(i < 2 ? error : text, expected[i]));
        ASSERT_EQ(text == NULL, i < 2);
        free(text);
        free(error);
        request.deadline = GetTickCount64() + 60000;
        atomic_store(&cancelled, i == 0);
    }
    cbm_name_cache_free(cache);
    close_fixture(&fx);
    PASS();
}

/* The places decide which symbol a bare name means, and the other pages of the answer keep to it. */
TEST(references_take_the_most_used_symbol_on_every_page) {
    fixture_t fx;
    ASSERT_TRUE(open_empty(&fx));
    /* A forward declaration in a library must not hide the class that everybody uses. */
    put(&fx, "ThirdParty/Fwd.h", "class FBox;\nFBox *Dummy();\n");
    put(&fx, "Math/Box.h", "namespace Math { struct FBox { FBox(int); int Size; }; }\nusing namespace Math;\n");
    put(&fx, "BoxUse.cpp",
        "#include \"Math/Box.h\"\n"
        "void a(Math::FBox &b);\nvoid b(Math::FBox &b);\nvoid c(Math::FBox &b);\nvoid d(Math::FBox &b);\n"
        "void e(Math::FBox &b);\nvoid f(Math::FBox &b);\nvoid g(Math::FBox &b);\nvoid h(Math::FBox &b);\n"
        "void i(Math::FBox &b);\nvoid j(Math::FBox &b);\nMath::FBox *k() { return new Math::FBox(1); }\n");
    ASSERT_TRUE(index_tree(&fx, SYMBOLS));
    REFS("\"name\":\"FBox\"", "target: \"Math::FBox struct Math/Box.h:1\"");
    REFS("\"name\":\"FBox\"", "same_name: \"1 other, not counted here: FBox");
    REFS("\"name\":\"ThirdParty/Fwd.h:1\"", "target: \"FBox forward class ThirdParty/Fwd.h:1\"");
    REFS("\"name\":\"::FBox\"", "target: \"FBox forward class ThirdParty/Fwd.h:1\"");

    /* The first page is about the function at file level; then the methods get more calls. */
    put(&fx, "Go.h", "void Go();\nstruct FCar { void Go(); };\n");
    put(&fx, "GoUse.cpp",
        "#include \"Go.h\"\nvoid a1() { Go(); }\nvoid a2() { Go(); }\nvoid a3() { Go(); }\n"
        "void b1(FCar &c) { c.Go(); }\n");
    REFS("\"name\":\"Go\",\"relation\":\"callers\",\"limit\":1", "shown: \"1-1 of 3\"\nnext_offset: 1\n");
    put(&fx, "GoMore.cpp", "#include \"Go.h\"\nvoid c1(FCar &c) { c.Go(); c.Go(); c.Go(); c.Go(); c.Go(); c.Go(); }\n");
    REFS("\"name\":\"Go\",\"relation\":\"callers\",\"limit\":1,\"offset\":1", "shown: \"2-2 of 3\"\n");
    REFS("\"name\":\"Go\",\"relation\":\"callers\",\"limit\":1,\"offset\":1",
         "target: \"Go declaration function Go.h:1");
    REFS("\"name\":\"Go\",\"relation\":\"callers\"", "ambiguous: 2\nplaces: 10\n"); /* the largest first */
    REFS("\"name\":\"Go\",\"relation\":\"callers\"", "\n  FCar::Go method Go.h:2 7\n  Go function Go.h:1 3\n");

    /* Of many only the largest are listed, with the sum of the rest. */
    char text[4096] = "", line[128];
    for (int i = 0; i < 30; i++) {
        snprintf(line, sizeof(line), "struct FKind%d { int Spin(); };\nint s%d(FKind%d &k) { return k.Spin(); }\n", i,
                 i, i);
        strcat_s(text, sizeof(text), line);
    }
    put(&fx, "Spin.cpp", text);
    REFS("\"name\":\"Spin\",\"relation\":\"callers\"", "ambiguous: 30\nplaces: 30\n");
    REFS("\"name\":\"Spin\",\"relation\":\"callers\"", "candidates: 10 ");
    REFS("\"name\":\"Spin\",\"relation\":\"callers\"", "others: \"20 more symbols with together 20 places\"");
    close_fixture(&fx);
    PASS();
}

/* A place that is only likely says nothing about which symbol a bare name means. */
TEST(references_likely_places_have_no_vote) {
    fixture_t fx;
    ASSERT_TRUE(open_empty(&fx));
    /* An #include that only another platform has. */
    put(&fx, "ThirdParty/lib/Thing.h", "struct FThing { int A; };\n");
    put(&fx, "ThirdParty/lib/Lib.cpp",
        "#if PLATFORM_MAC\n#include \"Thing.h\"\n#endif\nvoid a(FThing &t);\nvoid b(FThing &t);\nvoid c(FThing &t);\n"
        "void d(FThing &t);\nvoid e(FThing &t);\nvoid f(FThing &t);\nvoid g(FThing &t);\nvoid h(FThing &t);\n");
    put(&fx, "Own/Thing.h", "#pragma once\nstruct FThing { int B; };\n");
    put(&fx, "Own/Use.cpp", "#include \"Thing.h\"\nvoid Own(FThing &t) { t.B = 1; }\nvoid Two(FThing &t);\n");
    ASSERT_TRUE(index_tree(&fx, SYMBOLS));
    REFS("\"name\":\"FThing\"", "ambiguous: 2\nplaces: 2\nlikely: 8\n");
    REFS("\"name\":\"FThing\"", "\n  FThing struct Own/Thing.h:2 2 0\n  FThing struct ThirdParty/lib/Thing.h:1 0 8\n");
    REFS("\"name\":\"Own/Thing.h:2\"", "\nexact: 2\nunresolved: 0\ndeclarations: 1\n"); /* not that of the other one */
    /* Asked for the one that has them, they are a section and a number of their own. */
    REFS("\"name\":\"ThirdParty/lib/Thing.h:1\"", "\nexact: 0\nlikely: 8\nunresolved: 0\n");
    REFS("\"name\":\"ThirdParty/lib/Thing.h:1\"", "\n[likely: several candidates");
    REFS("\"name\":\"ThirdParty/lib/Thing.h:1\"", "![exact]");
    REFS("\"name\":\"ThirdParty/lib/Thing.h:1\"", "!~");
    close_fixture(&fx);
    PASS();
}

static cbm_ref_hit_t a_hit(uint8_t certainty, bool likely, uint32_t line) {
    return (cbm_ref_hit_t){.certainty = certainty, .likely = likely, .line = line};
}

TEST(references_certain_places_come_first) {
    cbm_ref_hit_t hits[] = {a_hit(CBM_REF_UNRESOLVED, false, 1),   a_hit(CBM_REF_EXACT, true, 2),
                            a_hit(CBM_REF_EXACT, false, 3),        a_hit(CBM_REF_THROUGH_BASE, true, 4),
                            a_hit(CBM_REF_THROUGH_BASE, false, 5), a_hit(CBM_REF_EXACT, false, 6)};
    const uint32_t wanted[] = {3, 6, 5, 2, 4, 1};
    cbm_refs_sort_page(hits, 6);
    for (int i = 0; i < 6; i++) {
        ASSERT_EQ(hits[i].line, wanted[i]);
    }
    cbm_refs_sort_page(hits, 0);
    PASS();
}

/* Own declarations, local names and other symbols are three different things. */
TEST(references_tell_apart_what_is_left_out) {
    fixture_t fx;
    ASSERT_TRUE(open_empty(&fx));
    put(&fx, "Gate.h",
        "#pragma once\nstruct FGate { FGate(); ~FGate(); void Open(); int Width; };\nstruct FLid { void Open(); };\n");
    put(&fx, "Gate.cpp",
        "#include \"Gate.h\"\nFGate::FGate() {}\nFGate::~FGate() {}\nvoid FGate::Open() {}\n"
        "void FLid::Open() {}\nvoid Go(FGate &g) { g.Open(); }\n"
        "int Wide(int Width) { return Width + Width; }\n");
    ASSERT_TRUE(index_tree(&fx, SYMBOLS));
    REFS("\"name\":\"FGate::Open\"",
         "\ntotal: 1\nexact: 1\nunresolved: 0\ndeclarations: 2\nnot_it: \"2 places: other symbols\"\n");
    REFS("\"name\":\"Go\"", "\ntotal: 0\nexact: 0\nunresolved: 0\ndeclarations: 1\n");
    REFS("\"name\":\"Go\"", "!not_it");
    REFS("\"name\":\"Width\"", "\ndeclarations: 1\nnot_it: \"3 places: local names\"\n");
    /* with constructors and destructors: only the parameter and the scopes in Gate.cpp are uses */
    REFS("\"name\":\"FGate\"", "!not_it");
    close_fixture(&fx);
    PASS();
}

/* The candidates instead of an answer: but nobody must take them for all there is. */
TEST(references_ask_back_with_what_is_not_resolved) {
    fixture_t fx;
    ASSERT_TRUE(open_empty(&fx));
    put(&fx, "A.h", "struct FA { void Pour(int a); };\nstruct FB { void Pour(int a); };\n");
    put(&fx, "A.cpp",
        "#include \"A.h\"\nvoid Run() { Unknown->Pour(1); Unknown->Pour(2);\n    Unknown->Pour(3); }\n"
        "int Local() { int Pour = 1; return Pour; }\n");
    ASSERT_TRUE(index_tree(&fx, SYMBOLS));
    REFS("\"name\":\"Pour\"", "ambiguous: 2\nplaces: 0\nunresolved: 3\nwhy_unresolved: \"3: ");
    REFS("\"name\":\"Pour\"", "\nnot_counted: \"2 places: local names\"\n");
    REFS("\"name\":\"Pour\"", "![unresolved");
    REFS("\"name\":\"Pour\",\"unresolved\":true", "[unresolved: may or may not mean it]\nA.cpp\n  2 Run (");
    REFS("\"name\":\"Pour\",\"unresolved\":true,\"limit\":1,\"offset\":2",
         "shown: \"3-3 of 3\"\n[unresolved: may or may not mean it]\nA.cpp\n  3 Run (");
    REFS("\"name\":\"Pour\",\"unresolved\":true,\"format\":\"json\"", "\"places\":0,");
    REFS("\"name\":\"Pour\",\"unresolved\":true,\"format\":\"json\"",
         "\"unresolved_places\":[{\"path\":\"A.cpp\",\"line\":2,");
    REFS("\"name\":\"Pour\",\"unresolved\":true,\"format\":\"json\"", "!\"places\":[");
    close_fixture(&fx);
    PASS();
}

/* The same full name in two files, but C++ puts the members of a plain enum into the scope around it. */
TEST(references_by_place_are_about_that_place) {
    fixture_t fx;
    ASSERT_TRUE(open_empty(&fx));
    put(&fx, "Old/Spv.h", "namespace spv {\nenum Op {\n    OpAdd,\n};\n}\n");
    put(&fx, "Old/Use.cpp", "#include \"Spv.h\"\nint A = spv::OpAdd;\n");
    put(&fx, "New/Spv.hpp", "namespace spv {\n\nenum class Op {\n    OpAdd,\n};\n}\n");
    put(&fx, "New/Spv.hpp11", "namespace spv {\n\n\nenum Op { X, OpAdd };\n}\n"); /* its path starts like the other */
    put(&fx, "New/Use.cpp", "#include \"Spv.hpp\"\nspv::Op B = spv::Op::OpAdd;\nspv::Op C = spv::Op::OpAdd;\n");
    ASSERT_TRUE(index_tree(&fx, SYMBOLS));
    REFS("\"name\":\"Old/Spv.h:3\"", "target: \"spv::Op::OpAdd enum_member Old/Spv.h:3\"");
    REFS("\"name\":\"Old/Spv.h:3\"", "\ntotal: 1\nexact: 1\n");
    REFS("\"name\":\"New/Spv.hpp:4\"", "target: \"spv::Op::OpAdd enum_member New/Spv.hpp:4\"");
    REFS("\"name\":\"New/Spv.hpp:4\"", "\ntotal: 2\nexact: 2\n");
    REFS("\"name\":\"spv::Op::OpAdd\"", "New/Spv.hpp:4\"\n"); /* the place that is shown is that of the answer */
    REFS("\"name\":\"spv::Op::OpAdd\"", "\ntotal: 2\nexact: 2\n");
    /* A definition stands for the whole symbol. */
    put(&fx, "New/Fn.h", "namespace a { void Swap(int); }\nstruct Swap { void Swap2(); };\nvoid Swap(int);\n");
    put(&fx, "New/Fn.cpp",
        "#include \"Fn.h\"\nvoid a::Swap(int) {}\nvoid Go() { a::Swap(1); ::Swap(2); ::Swap(3); }\n");
    REFS("\"name\":\"New/Fn.cpp:2\"", "\ntotal: 1\nexact: 1\nunresolved: 0\ndeclarations: 2\n");
    REFS("\"name\":\"New/Fn.h:3\"", "\ntotal: 2\nexact: 2\n");
    /* A copy for the header tool stands for the real one. */
    put(&fx, "New/Real.h", "struct FReal { int Size; };\n");
    put(&fx, "New/Mirror.h", "#if !CPP\nstruct FReal\n{\n    int Size;\n};\n#endif\n");
    put(&fx, "New/Real.cpp", "#include \"Real.h\"\nint Get(FReal &R) { return R.Size; }\n");
    REFS("\"name\":\"New/Mirror.h:4\"", "target: \"FReal::Size field New/Real.h:1\"");
    REFS("\"name\":\"New/Mirror.h:4\"", "\ntotal: 1\nexact: 1\n");
    close_fixture(&fx);
    PASS();
}

/* A test calls functions, and a method of its fixture can have the same name. */
TEST(references_of_tests) {
    fixture_t fx;
    ASSERT_TRUE(open_empty(&fx));
    put(&fx, "Fix.cpp",
        "void Help();\nstruct FFix { void Save(); void Load(); };\n"
        "TEST_CASE_METHOD(FFix, \"Save\") { Save(); }\nTEST_CASE_METHOD(FFix, \"All\") { Load(); Help(); }\n"
        "void FFix::Save() {}\nvoid FFix::Load() {}\n");
    ASSERT_TRUE(index_tree(&fx, SYMBOLS));
    REFS("\"name\":\"FFix::Save\",\"relation\":\"callers\"", "target: \"FFix::Save method Fix.cpp:");
    REFS("\"name\":\"FFix::Save\",\"relation\":\"callers\"", "\nrelation: callers\ntotal: 1\nexact: 1\n");
    REFS("\"name\":\"Fix.cpp:4\",\"relation\":\"callees\"",
         "\nrelation: callees\ntotal: 3\nexact: 2\nunresolved: 1\n"); /* the macro */
    close_fixture(&fx);
    PASS();
}

/* The namespace around a declaration on the same line is not what a question about the line means. */
TEST(references_of_a_line_with_namespaces) {
    fixture_t fx;
    ASSERT_TRUE(open_empty(&fx));
    put(&fx, "Net.h", "namespace UE::Net { class FBlob; }\nnamespace UE::Net {\nclass FBlob { };\nFBlob *Make();\n}\n");
    put(&fx, "Net.cpp", "#include \"Net.h\"\nUE::Net::FBlob *Blob = UE::Net::Make();\n");
    ASSERT_TRUE(index_tree(&fx, SYMBOLS));
    REFS("\"name\":\"Net.h:1\"", "target: \"UE::Net::FBlob class ");
    REFS("\"name\":\"Net.h:1\"", "\nsame_line: \"UE, UE::Net\"\n");
    REFS("\"name\":\"Net.h:2\"", "target: \"UE::Net namespace Net.h:");
    REFS("\"name\":\"Net.h:2\"", "\nsame_line: UE\n");
    close_fixture(&fx);
    PASS();
}

/* The answer about a name that a macro puts together says whose places it shows. */
TEST(references_of_a_name_that_a_macro_makes) {
    fixture_t fx;
    ASSERT_TRUE(open_empty(&fx));
    put(&fx, "Args.cpp",
        "#define SLATE_ATTRIBUTE(Type, Name) Type _##Name; FArgs &Name##_Lambda(int F) { _##Name = F; return *this; }\n"
        "struct FArgs {\n    SLATE_ATTRIBUTE(int, Text)\n};\nvoid Run() { FArgs().Text_Lambda(2); }\n");
    ASSERT_TRUE(index_tree(&fx, SYMBOLS));
    REFS("\"name\":\"Text_Lambda\"", "target: \"FArgs::Text ");
    REFS("\"name\":\"Text_Lambda\"", "\nasked_for: \"Text_Lambda is what a macro or the header tool makes of this "
                                     "name; the places of both are counted\"\n");
    REFS("\"name\":\"Text_Lambda\"", "\ntotal: 1\nexact: 1\n");
    REFS("\"name\":\"FArgs::Text\"", "!asked_for");
    close_fixture(&fx);
    PASS();
}

/* A name that nothing declares is not one that does not exist. */
TEST(references_of_a_name_without_a_declaration) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx, SYMBOLS));
    put(&fx, "Api.h", "class SMALL_API FOne {};\nclass SMALL_API FTwo {};\n");
    put(&fx, "Api/More.h", "class SMALL_API FThree {};\n#if SMALL_API\n#endif\n");
    REFS("\"name\":\"SMALL_API\"",
         "undeclared: \"no declaration of SMALL_API found, but the name is written 4 times in 2 files.");
    REFS("\"name\":\"SMALL_API\"", "\nApi.h\n  1,2\nApi/More.h\n  1,2\n"); /* so few are shown at once */
    REFS("\"name\":\"SMALL_API\",\"path\":\"Api/\"", "written 2 times in 1 files");
    REFS("\"name\":\"SMALL_API\",\"unresolved\":true,\"limit\":1,\"offset\":2,\"code\":true",
         "shown: \"3-3 of 4\"\nnext_offset: 3\nApi/More.h\n  1 | class SMALL_API FThree {};\n");
    REFS("\"name\":\"SMALL_API\",\"format\":\"json\",\"code\":true",
         "{\"path\":\"Api.h\",\"line\":2,\"code\":\"class SMALL_API FTwo {};\"}");
    char text[4096] = "", line[64];
    for (int i = 0; i < 20; i++) {
        snprintf(line, sizeof(line), "class MANY_API FMany%d {};\n", i);
        strcat_s(text, sizeof(text), line);
    }
    put(&fx, "Many.h", text);
    REFS("\"name\":\"MANY_API\"", "\nhint: \"unresolved=true lists the places");
    REFS("\"name\":\"MANY_API\"", "!Many.h");
    REFS("\"name\":\"MANY_API\",\"unresolved\":true", "\nMany.h\n  1,2,3,4,");
    /* It exists, but not there or not as this. */
    REFS("\"name\":\"FNone::Owner\"", "'FNone::Owner' is not declared in this scope; there are 2 declarations of "
                                      "Owner: AActor::Owner method World.cpp:4");
    REFS("\"name\":\"AActor::Owner\",\"kind\":\"macro\"",
         "is not declared as this kind; there are 2 declarations of AActor::Owner: ");
    ASSERT_TRUE(answers(&fx, "trace_path", "{\"project\":\"small\",\"function_name\":\"SMALL_API\"}",
                        "undeclared: \"no declaration of SMALL_API"));
    close_fixture(&fx);
    PASS();
}

/* Every file defines the macro for itself: no answer holds for all of them. */
TEST(references_of_a_name_that_every_file_has) {
    enum { FILES = 120 };
    fixture_t fx;
    ASSERT_TRUE(open_empty(&fx));
    char path[64], text[256];
    for (int i = 0; i < FILES; i++) {
        snprintf(path, sizeof(path), "Part/P%d.cpp", i);
        snprintf(text, sizeof(text), "#define SPACE \"P%d\"\nconst char *Of%d() { return %s; }\n", i, i,
                 i < 6 ? "SPACE" : "0");
        put(&fx, path, text);
    }
    put(&fx, "Part/P0.cpp",
        "#define SPACE \"P\"\nconst char *A[] = {SPACE, SPACE, SPACE, SPACE, SPACE, SPACE, SPACE, SPACE};\n");
    ASSERT_TRUE(index_tree(&fx, SYMBOLS));
    REFS("\"name\":\"SPACE\"", "ambiguous: 120\nplaces: 13\nhint: \"So many separate symbols have this very name");
    REFS("\"name\":\"SPACE\"", "candidates: 3 ");
    REFS("\"name\":\"SPACE\"", "others: \"117 more symbols with together 3 places\"");
    REFS("\"name\":\"SPACE\",\"path\":\"Part/P3.cpp\"", "target: \"SPACE macro Part/P3.cpp:1\"");
    REFS("\"name\":\"SPACE\",\"path\":\"Part/P50.cpp\"", "target: \"SPACE macro Part/P50.cpp:1\"");
    REFS("\"name\":\"SPACE\",\"path\":\"Part/P50.cpp\"", "\ntotal: 0\n");
    close_fixture(&fx);
    PASS();
}

/* Only the initial value of a variable calls it: that is no function, but "none" would be wrong. */
TEST(references_chain_without_a_function) {
    fixture_t fx;
    ASSERT_TRUE(open_empty(&fx));
    put(&fx, "V.cpp",
        "int Make() { return 1; }\nint Value = Make();\nint Never() { return 1; }\n"
        "int Round(int a) { return a ? Round(a - 1) : 0; }\n");
    ASSERT_TRUE(index_tree(&fx, SYMBOLS));
    REFS("\"name\":\"Make\",\"relation\":\"callers\",\"depth\":2",
         "\ncallers: 1\n[level 1: 1 callers]\nV.cpp\n  2 Value\n");
    REFS("\"name\":\"Round\",\"relation\":\"callers\",\"depth\":2",
         "\ncallers: 0\nagain: \"1 calls lead to one of these");
    REFS("\"name\":\"Round\",\"relation\":\"callers\",\"depth\":2", "!none in");
    REFS("\"name\":\"Never\",\"relation\":\"callers\",\"depth\":2", "none in 1 C and C++ files");
    close_fixture(&fx);
    PASS();
}

TEST(references_say_what_was_searched_and_cut_off) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx, SYMBOLS));
    REFS("\"name\":\"Unused\",\"relation\":\"callers\"", "\ntotal: 0\n");
    REFS("\"name\":\"Unused\",\"relation\":\"callers\"", "none in 3 C and C++ files. Not visible here: Blueprints");
    REFS("\"name\":\"Unuse\"",
         "'Unuse' is not in the index of C and C++: nothing declares it or names it. Similar: Unused (World.cpp:9)");
    REFS("\"name\":\"AActor::Tick\",\"relation\":\"callers\",\"limit\":2", "shown: \"1-2 of 5\"\nnext_offset: 2\n");
    REFS("\"name\":\"AActor::Tick\",\"relation\":\"callers\",\"limit\":2,\"offset\":3", "shown: \"4-5 of 5\"\n[exact]");
    REFS("\"name\":\"AActor::Tick\",\"relation\":\"callers\",\"limit\":2,\"offset\":3", "!next_offset");
    ASSERT_TRUE(answers(&fx, "find_references", "{\"name\":\"Free\"}", "relation: uses")); /* the only project */
    ASSERT_TRUE(answers(&fx, "find_references", "{\"project\":\"small\"}", "name is required"));
    ASSERT_TRUE(answers(&fx, "find_references", "{\"project\":\"none\",\"name\":\"Free\"}", "not indexed"));

    char *json = call(&fx, "find_references",
                      "{\"name\":\"AActor::Tick\",\"relation\":\"callers\",\"format\":\"json\",\"code\":true}");
    yyjson_doc *doc = yyjson_read(json, strlen(json), 0);
    yyjson_val *places = yyjson_obj_get(yyjson_doc_get_root(doc), "places");
    yyjson_val *first = yyjson_arr_get_first(places), *last = yyjson_arr_get_last(places);
    ASSERT_EQ(yyjson_arr_size(places), 5);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(first, "path")), "Use.cpp");
    ASSERT_EQ(yyjson_get_int(yyjson_obj_get(first, "line")), 3);
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(first, "in")), "Run");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(first, "code")), "Actor->Tick(1);");
    ASSERT_STR_EQ(yyjson_get_str(yyjson_obj_get(last, "certainty")), "through_base");
    yyjson_doc_free(doc);
    free(json);
    close_fixture(&fx);
    PASS();
}

/* ---- what the old resolver of C and C++ was tested for ---- */

typedef struct {
    const char *files[4][2];
    const char *function; /* who calls it? */
    const char *expected;
} shape_t;

static const shape_t SHAPES[] = {
    /* lsp_resolution_probe: C */
    {{{"util.c", "int add(int a, int b) { return a + b; }\n"},
      {"main.c", "int add(int a, int b);\n\nint run(int x) { return add(x, 1); }\n"}},
     "add",
     "main.c\n  3 run\n"},
    {{{"buf.c", "typedef struct { int cap; } Buf;\nBuf *buf_new(int cap) { return 0; }\n"},
      {"main.c",
       "typedef struct { int cap; } Buf;\nBuf *buf_new(int cap);\nBuf *make_buf(int n) { return buf_new(n); }\n"}},
     "buf_new",
     "main.c\n  3 make_buf\n"},
    {{{"node.c", "typedef struct Node { struct Node *next; } Node;\nint node_val(const Node *n) { return 1; }\n"},
      {"main.c", "typedef struct Node { struct Node *next; } Node;\nint node_val(const Node *n);\n"
                 "int run(Node *head) { return node_val(head->next); }\n"}},
     "node_val",
     "main.c\n  3 run\n"},
    {{{"cmp.c", "int int_cmp(const void *a, const void *b) { return 0; }\n"},
      {"sort.c", "typedef int (*CmpFn)(const void *, const void *);\nint int_cmp(const void *a, const void *b);\n"
                 "int my_sort(int *arr) {\n    CmpFn fn = int_cmp;\n    return int_cmp(&arr[0], &arr[1]);\n}\n"}},
     "int_cmp",
     "sort.c\n  5 my_sort\n"},
    {{{"ops.c", "typedef struct { int (*compute)(int); } Ops;\nOps make_ops(void) { Ops o; return o; }\n"},
      {"main.c", "typedef struct { int (*compute)(int); } Ops;\nOps make_ops(void);\n"
                 "int run(int n) {\n    Ops o = make_ops();\n    return o.compute(n);\n}\n"}},
     "make_ops",
     "main.c\n  4 run\n"},
    /* lsp_resolution_probe: C++ */
    {{{"counter.h", "class Counter {\npublic:\n    void inc() { n++; }\n    int n;\n};\n"},
      {"main.cpp", "#include \"counter.h\"\nint run() {\n    Counter c;\n    c.inc();\n    return c.n;\n}\n"}},
     "Counter::inc",
     "main.cpp\n  4 run\n"},
    {{{"registry.h", "class Registry {\npublic:\n    static int count() { return 42; }\n};\n"},
      {"main.cpp", "#include \"registry.h\"\nint run() { return Registry::count(); }\n"}},
     "Registry::count",
     "main.cpp\n  2 run\n"},
    {{{"builder.h",
       "class Builder {\npublic:\n    Builder& add(int x) { return *this; }\n    int build() { return 1; }\n};\n"},
      {"main.cpp", "#include \"builder.h\"\nint run() { return Builder().add(1).build(); }\n"}},
     "Builder::build",
     "main.cpp\n  2 run\n"},
    {{{"shape.h", "class Shape {\npublic:\n    virtual int area() const { return 0; }\n};\n"},
      {"circle.cpp",
       "#include \"shape.h\"\nclass Circle : public Shape {\npublic:\n"
       "    int area() const override { return 3; }\n    int run() const { return Shape::area(); }\n};\n"}},
     "Shape::area",
     "circle.cpp\n  5 Circle::run\n"},
    {{{"algo.h", "template<typename T>\nT clamp_to(T v, T lo) {\n    return v < lo ? lo : v;\n}\n"},
      {"main.cpp", "#include \"algo.h\"\nint run(int n) { return clamp_to(n, 0); }\n"}},
     "clamp_to",
     "main.cpp\n  2 run\n"},
    {{{"logger.h", "class Logger {\npublic:\n    void log(const char *msg) {}\n};\n"},
      {"service.cpp", "#include \"logger.h\"\nclass Service {\n    Logger logger;\npublic:\n"
                      "    void run(const char *m) { logger.log(m); }\n};\n"}},
     "Logger::log",
     "service.cpp\n  5 Service::run\n"},
    /* repro_lsp_c_cpp: smart pointers, implicit this, a function of the namespace of an argument */
    {{{"a.cpp", "template<class T> class TSharedPtr { public: T *operator->(); };\n"
                "class Door {\npublic:\n    void Open() { Unlock(); }\n    void Unlock() {}\n};\n"
                "void run(TSharedPtr<Door> D) { D->Open(); }\n"}},
     "Door::Open",
     "a.cpp\n  7 run\n"},
    {{{"a.cpp", "class Door {\npublic:\n    void Open() { Unlock(); }\n    void Unlock() {}\n};\n"}},
     "Door::Unlock",
     "a.cpp\n  3 Door::Open\n"},
    /* repro_reference_precision: the same method name in unrelated classes */
    {{{"calls.cpp", "class Alpha {\npublic:\n    void go() {}\n};\nclass Beta {\npublic:\n    void go() {}\n};\n"
                    "void a(Alpha &x) { x.go(); }\nvoid b(Beta &x) { x.go(); }\n"}},
     "Alpha::go",
     "calls.cpp\n  9 a\n"},
    /* edge_structural: a function that calls itself */
    {{{"self.c", "int fact(int n) { return n < 2 ? 1 : n * fact(n - 1); }\n"}}, "fact", "self.c\n  1 fact\n"},
};

TEST(references_resolve_the_shapes_of_the_old_graph) {
    for (size_t i = 0; i < sizeof(SHAPES) / sizeof(SHAPES[0]); i++) {
        fixture_t fx;
        ASSERT_TRUE(open_empty(&fx));
        for (int f = 0; f < 4 && SHAPES[i].files[f][0]; f++) {
            put(&fx, SHAPES[i].files[f][0], SHAPES[i].files[f][1]);
        }
        ASSERT_TRUE(index_tree(&fx, SYMBOLS));
        char args[256];
        snprintf(args, sizeof(args), "{\"name\":\"%s\",\"relation\":\"callers\"}", SHAPES[i].function);
        ASSERT_TRUE(answers(&fx, "find_references", args, SHAPES[i].expected));
        ASSERT_TRUE(answers(&fx, "find_references", args, "\ntotal: 1\n"));
        close_fixture(&fx);
    }
    PASS();
}

/* index_resilience and parse_coverage: broken code costs nothing around it. */
TEST(references_survive_broken_code) {
    fixture_t fx;
    ASSERT_TRUE(open_empty(&fx));
    put(&fx, "broken.cpp", "int Good() { return 1; }\nvoid Bad( { ][ \"\n}}}\nint Late() { return Good(); }\n");
    put(&fx, "empty.cpp", "");
    ASSERT_TRUE(index_tree(&fx, SYMBOLS));
    REFS("\"name\":\"Good\"", "target: \"Good function broken.cpp:1\"");
    ASSERT_TRUE(answers(&fx, "check_index_coverage", "{\"project\":\"small\",\"paths\":[\"empty.cpp\"]}",
                        " indexed 0 current\n"));
    close_fixture(&fx);
    PASS();
}

/* ---- the other tools ---- */

#define ASK(tool, args, expected) ASSERT_TRUE(answers(&fx, tool, "{\"project\":\"small\"," args "}", expected))

TEST(code_tools_answer_for_cpp_without_a_graph) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx, SYMBOLS));
    ASK("trace_path", "\"function_name\":\"FTimer::Tick\",\"direction\":\"inbound\"", "[exact]\nUse.cpp\n  5 Run\n");
    ASK("trace_path", "\"function_name\":\"FTimer::Tick\",\"direction\":\"inbound\"", "!callees");
    ASK("trace_path", "\"function_name\":\"Outer\"", "relation: callees\n"); /* both */
    ASK("trace_path", "\"function_name\":\"Outer\",\"format\":\"json\"", "\"callees\":{\"target\"");

    ASK("search_graph", "\"name_pattern\":\"^A[A-Z].*r$\"", "  AActor class World.h:6-12");
    ASK("search_graph", "\"name_pattern\":\"tick\"", "\ntotal: 8\n"); /* four declarations, four definitions */
    ASK("search_graph", "\"name_pattern\":\"tick\",\"limit\":3,\"offset\":6", "returned: 2\nhas_more: false\n");
    ASK("search_graph", "\"name_pattern\":\"tick\",\"file_pattern\":\"*.h\"", "\ntotal: 4\n");
    ASK("search_graph", "\"qn_pattern\":\"^APawn::\"", "\ntotal: 2\n");
    ASK("search_graph", "\"label\":\"Macro\"", "  TWICE macro World.h:22-22");
    ASK("search_graph", "\"label\":\"Class\"", "\ntotal: 4\n");
    ASK("search_graph", "\"query\":\"actor\"", "AActor class");
    ASK("search_graph", "\"name_pattern\":\"(\"", "invalid regular expression");
    ASK("search_graph", "\"name_pattern\":\"Tick\",\"min_degree\":2", "known for C# and Rust only");
    ASK("search_graph", "\"name_pattern\":\"Tick\"", "[C# and Rust]\ngraph: not built, not searched");

    ASK("get_code_snippet", "\"qualified_name\":\"AActor::Tick\"",
        "source: |\n  void AActor::Tick(float Delta) { UObject::Tick(Delta); Health = Free(2); }\n");
    ASK("get_code_snippet", "\"qualified_name\":\"World.h:9\"", "only a declaration");
    ASK("get_code_snippet", "\"qualified_name\":\"Tick\"", "status: ambiguous\n");
    ASK("get_code_snippet", "\"qualified_name\":\"FTimer\"", "source: |\n  class FTimer {\n");
    ASK("get_code_snippet", "\"qualified_name\":\"FTimer\",\"source_mode\":\"outline\"", "Tick method 19-19");
    ASK("get_code_snippet", "\"qualified_name\":\"FTimer\",\"max_lines\":2", "next_start_line: 19\n");
    ASK("get_code_snippet", "\"qualified_name\":\"FTimer\",\"start_line\":19",
        "source: |\n      void Tick(float Delta);\n");
    ASK("get_code_snippet", "\"qualified_name\":\"Nothing\"", "find_symbol(name=...)");

    ASK("get_file_outline", "\"file_path\":\"World.h\",\"labels\":[\"macro\"]", "TWICE macro 22\n");
    ASK("get_file_outline", "\"file_path\":\"World.h\"",
        "(cols: qn label lines)\n  UObject class 2-5\n  UObject::Tick method 4\n");
    ASK("check_index_coverage", "\"paths\":[\"World.h\",\"Missing.h\"]", "status: indexed\n");
    ASK("check_index_coverage", "\"paths\":[\"World.h\",\"Missing.h\"]", "status: not_indexed\n");
    ASK("check_index_coverage", "\"scopes\":[\".\"]", "c_cpp_files");
    ASK("index_status", "\"verbose\":false", "graph: none\n");
    ASK("index_status", "\"verbose\":false", "when: \"before every question about C and C++\"");
    ASSERT_TRUE(answers(&fx, "list_projects", "{\"detail\":\"stats\"}", "c_cpp_symbols"));
    /* Without "project": there is only one. */
    ASSERT_TRUE(answers(&fx, "trace_path", "{\"function_name\":\"Outer\"}", "relation: callees\n"));
    ASSERT_TRUE(answers(&fx, "search_graph", "{\"label\":\"Macro\"}", "TWICE macro"));
    ASSERT_TRUE(answers(&fx, "get_code_snippet", "{\"qualified_name\":\"AActor::Tick\"}", "source: |\n"));
    ASSERT_TRUE(answers(&fx, "get_file_outline", "{\"file_path\":\"World.h\",\"labels\":[\"macro\"]}", "TWICE macro"));
    ASSERT_TRUE(answers(&fx, "trace_path", "{}", "function_name is required"));
    ASK("delete_project", "\"format\":\"tree\"", "\"deleted\"");
    REFS("\"name\":\"Free\"", "not indexed");
    close_fixture(&fx);
    PASS();
}

/* An overloaded function: all bodies are offered, a place chooses one, and the declaration above the name belongs to
 * the source. */
TEST(code_snippet_offers_overloads) {
    fixture_t fx;
    ASSERT_TRUE(open_empty(&fx));
    put(&fx, "a.h",
        "class A {\npublic:\n    template <class T>\n    T\n    Get(T x) { return x; }\n    int Get() { return 1; "
        "}\n};\n");
    ASSERT_TRUE(index_tree(&fx, SYMBOLS));
    ASK("get_code_snippet", "\"qualified_name\":\"A::Get\"", "A::Get method a.h:6-6");
    ASK("get_code_snippet", "\"qualified_name\":\"a.h:5\"",
        "source: |\n      template <class T>\n      T\n      Get(T x)");
    close_fixture(&fx);
    PASS();
}

/* C and C++ do not get into the graph any more; C# does, and both are in one answer. */
TEST(graph_has_only_csharp_and_rust) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx, ""));
    cbm_name_index_settle();
    ASK("search_graph", "\"name_pattern\":\"^(Gear|FTimer)$\"", "[C and C++]\ntotal: 1\n");
    ASK("search_graph", "\"name_pattern\":\"^(Gear|FTimer)$\"", "Gear Class");
    ASK("search_graph", "\"name_pattern\":\"^FTimer$\"", "[C# and Rust]\ntotal: 0\n");
    ASK("search_graph", "\"name_pattern\":\"^(Gear|FTimer)$\",\"format\":\"json\"", "{\"c_cpp\":{\"total\":1");
    ASK("search_graph", "\"name_pattern\":\"^(Gear|FTimer)$\",\"format\":\"json\"", "small.Mill.Gear");
    ASK("trace_path", "\"function_name\":\"Grind\",\"direction\":\"inbound\"", "Turn");
    ASK("find_references", "\"name\":\"Grind\",\"relation\":\"callers\"", "Turn"); /* asked of the graph */
    ASK("trace_path", "\"function_name\":\"Free\",\"direction\":\"inbound\"", "AActor::Tick");
    ASK("get_code_snippet", "\"qualified_name\":\"Gear\"", "class Gear");
    ASK("get_file_outline", "\"file_path\":\"Mill/Gear.cs\"", "Turn Method");
    ASK("check_index_coverage", "\"paths\":[\"Mill/Gear.cs\"]", "no_recorded_issue");
    ASK("index_status", "\"verbose\":false", "graph: ready\n");
    /* One name in both halves: each answer names the other one. */
    put(&fx, "Mill/Both.cs", "class Pair { public void Free() { } public void Tick() { } }\n");
    ASSERT_TRUE(index_tree(&fx, ""));
    ASK("find_references", "\"name\":\"Free\"",
        "\ncsharp_rust: \"1 in C# or Rust, not counted here: small.Mill.Both.Pair.Free Method line 1; ask trace_path");
    ASK("find_references", "\"name\":\"Free\"", "with the qualified name\"\n[exact]\n"); /* the end of the head */
    ASK("find_references", "\"name\":\"Free\",\"format\":\"json\"", "\"csharp_rust\":\"1 in C# or Rust");
    ASK("find_references", "\"name\":\"AActor::Tick\"", "!csharp_rust"); /* another class */
    ASK("find_references", "\"name\":\"Run\"", "!csharp_rust");
    ASK("trace_path", "\"function_name\":\"Free\"", "c_cpp: \"2 in C or C++, not counted here: ");
    ASK("get_code_snippet", "\"qualified_name\":\"Free\"", "csharp_rust: \"1 in C# or Rust");
    /* A target that only its name speaks for is marked, and an edge from the language is not. */
    put(&fx, "Mill/Loose.cs",
        "class Loose { public void Drop() { } }\n"
        "class Hand { public void Guess(dynamic x) { x.Drop(); } public void Sure(Loose x) { x.Drop(); } }\n");
    ASSERT_TRUE(index_tree(&fx, ""));
    ASK("trace_path", "\"function_name\":\"Guess\",\"direction\":\"outbound\"", "\ncallees_uncertain: \"small.Mill.");
    ASK("trace_path", "\"function_name\":\"Guess\",\"direction\":\"outbound\",\"format\":\"json\"",
        "guessed by the name alone");
    ASK("trace_path", "\"function_name\":\"Sure\",\"direction\":\"outbound\"", "!callees_uncertain");
    ASK("trace_path", "\"function_name\":\"Sure\",\"direction\":\"outbound\"", "Drop");
    /* The graph follows when it is asked to. */
    put(&fx, "Mill/Wheel.cs", "class Wheel { public void Roll() { } }\n");
    ASSERT_TRUE(index_tree(&fx, ""));
    ASK("search_graph", "\"name_pattern\":\"^Wheel$\"", "Wheel Class");
    close_fixture(&fx);
    PASS();
}

/* ---- changed files ---- */

TEST(changed_files_are_in_the_next_answer) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx, SYMBOLS));
    REFS("\"name\":\"Unused\"", "\ntotal: 0\n");
    put(&fx, "New.cpp", "#include \"World.h\"\nint Brand() { return Unused(); }\n"); /* a new file */
    REFS("\"name\":\"Unused\"", "[exact]\nNew.cpp\n  2 Brand\n");
    put(&fx, "New.cpp", "#include \"World.h\"\n\nint Other() { return Unused(); }\n"); /* a changed one */
    REFS("\"name\":\"Unused\"", "[exact]\nNew.cpp\n  3 Other\n");
    ASK("find_symbol", "\"name\":\"Brand\"", "total: 0");
    ASK("get_code_snippet", "\"qualified_name\":\"Other\"", "source: |\n  int Other() { return Unused(); }\n");
    char from[CBM_SZ_2K], to[CBM_SZ_2K];
    snprintf(from, sizeof(from), "%s/New.cpp", fx.root);
    snprintf(to, sizeof(to), "%s/Moved.cpp", fx.root);
    ASSERT_EQ(rename(from, to), 0);
    REFS("\"name\":\"Unused\"", "[exact]\nMoved.cpp\n  3 Other\n");
    ASSERT_EQ(cbm_unlink(to), 0);
    REFS("\"name\":\"Unused\"", "\ntotal: 0\n");
    /* A folder that comes from elsewhere brings its files. */
    char outside[CBM_SZ_2K], inside[CBM_SZ_2K], file[CBM_SZ_2K];
    snprintf(outside, sizeof(outside), "%s/Part.v2", fx.base);
    snprintf(inside, sizeof(inside), "%s/Part.v2", fx.root);
    snprintf(file, sizeof(file), "%s/deep/P.cpp", outside);
    ASSERT_EQ(th_write_file(file, "int Unused();\nint Part() { return Unused(); }\n"), 0);
    ASSERT_EQ(rename(outside, inside), 0);
    REFS("\"name\":\"Unused\"", "[exact]\nPart.v2/deep/P.cpp\n  2 Part\n");
    ASSERT_EQ(rename(inside, outside), 0);
    REFS("\"name\":\"Unused\"", "\ntotal: 0\n");
    /* Another process with the same project sees the same. */
    cbm_mcp_server_t *first = fx.srv;
    fx.srv = cbm_mcp_server_new(NULL);
    put(&fx, "New.cpp", "int Unused();\nint Third() { return Unused(); }\n");
    REFS("\"name\":\"Unused\"", "  2 Third\n");
    cbm_mcp_server_free(fx.srv);
    fx.srv = first;
    REFS("\"name\":\"Unused\"", "  2 Third\n");
    close_fixture(&fx);
    PASS();
}

static HANDLE keep_for_itself(const fixture_t *fx, const char *path) {
    char full[CBM_SZ_2K];
    snprintf(full, sizeof(full), "%s/%s", fx->root, path);
    wchar_t *wide = cbm_path_to_wide(full);
    HANDLE file = CreateFileW(wide, GENERIC_READ, 0, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    free(wide);
    return file;
}

/* A file or folder that somebody keeps for himself: every answer says so, and the first question after that is right,
 * though nothing has changed any more. */
TEST(unread_files_are_named_and_tried_again) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx, SYMBOLS));
    REFS("\"name\":\"Unused\"", "\ntotal: 0\n");
    put(&fx, "World.cpp", "#include \"World.h\"\nint Unused() { return 0; }\nint Fresh() { return Unused(); }\n");
    HANDLE file = keep_for_itself(&fx, "World.cpp");
    ASSERT_NEQ(file, INVALID_HANDLE_VALUE);
    for (int i = 0; i < 2; i++) {
        REFS("\"name\":\"Unused\"", "outdated: \"changes in 1 files or folders are missing, they cannot be read at the "
                                    "moment: World.cpp. The next");
        ASK("find_symbol", "\"name\":\"Fresh\"", "outdated: ");
        ASK("search_graph", "\"name_pattern\":\"Fresh\"", "outdated: ");
        REFS("\"name\":\"Fresh\"", "not in the index of C and C++");
        REFS("\"name\":\"Fresh\"", "\noutdated: changes in 1 files"); /* perhaps only therefore */
        ASK("get_code_snippet", "\"qualified_name\":\"Fresh\"", "\noutdated: changes in 1 files");
    }
    CloseHandle(file);
    REFS("\"name\":\"Unused\"", "[exact]\nWorld.cpp\n  3 Fresh\n");
    REFS("\"name\":\"Unused\"", "!outdated");

    put(&fx, "Part/Part.cpp", "#include \"../World.h\"\nint Part() { return Unused(); }\n");
    REFS("\"name\":\"Unused\"", "Part/Part.cpp\n  2 Part\n");
    HANDLE folder = keep_for_itself(&fx, "Part");
    ASSERT_NEQ(folder, INVALID_HANDLE_VALUE);
    put(&fx, "World.cpp", "#include \"World.h\"\nint Unused() { return 0; }\n");
    REFS("\"name\":\"Unused\"", "Part/Part.cpp\n  2 Part\n"); /* its files are not lost */
    REFS("\"name\":\"Unused\"", "they cannot be read at the moment: Part/. The next question tries again.");
    CloseHandle(folder);
    REFS("\"name\":\"Unused\"", "!outdated");
    REFS("\"name\":\"Unused\"", "Part/Part.cpp\n  2 Part\n");
    close_fixture(&fx);
    PASS();
}

/* Another process has changed the options, or has put the index of another folder in this place. */
TEST(what_others_do_to_the_index_is_noticed) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx, SYMBOLS));
    REFS("\"name\":\"Free\"", "AActor::Tick");
    cbm_name_project_t known;
    ASSERT_TRUE(cbm_name_project_load("small", &known));
    free(known.third_party);
    known.third_party = _strdup("none");
    put(&fx, "ThirdParty/zip.h", "int zip_open();\n");
    ASSERT_TRUE(cbm_name_project_save(&known));
    ASK("index_status", "\"verbose\":false", "third_party: none");
    ASK("find_symbol", "\"name\":\"zip_open\"", "total: 0");

    char index[CBM_SZ_2K], other[CBM_SZ_2K], args[CBM_SZ_4K];
    snprintf(other, sizeof(other), "%s/other", fx.base);
    cbm_normalize_path_sep(other);
    ASSERT_EQ(th_write_file(TH_PATH(other, "Other.cpp"), "int Free(int a) { return a; }\n"), 0);
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\",\"name\":\"other\",\"mode\":\"symbols\"}", other);
    ASSERT_TRUE(answers(&fx, "index_repository", args, "\"status\":\"indexed\""));
    size_t size = 0;
    ASSERT_TRUE(cbm_name_project_index_path("other", index, sizeof(index)));
    char *bytes = ni_read_file(index, &size);
    ASSERT_NOT_NULL(bytes);
    ASSERT_TRUE(cbm_name_project_index_path("small", index, sizeof(index)));
    ASSERT_TRUE(ni_publish(index, bytes, size));
    free(bytes);
    REFS("\"name\":\"Free\"", "AActor::Tick"); /* built again */
    /* Without updates it is refused. */
    free(known.root);
    known.root = _strdup("K:/elsewhere");
    ASSERT_TRUE(cbm_name_project_save(&known));
    cbm_name_cache_t *cache = cbm_name_cache_new();
    ASSERT_NULL(cbm_name_cache_index(cache, "small"));
    cbm_name_cache_free(cache);
    cbm_name_project_free(&known);
    close_fixture(&fx);
    PASS();
}

/* A few changes in a large tree are kept in memory: the file stays, and every tool sees them. */
TEST(few_changes_do_not_write_the_index) {
    fixture_t fx;
    ASSERT_TRUE(open_empty(&fx));
    put(&fx, "World.h", world_h);
    put(&fx, "World.cpp", world_cpp);
    size_t cap = 400000, used = 0;
    char *text = malloc(cap);
    while (used < cap - 100) {
        used += (size_t)snprintf(text + used, cap - used, "int Ballast%zu(int a) { return a; }\n", used);
    }
    put(&fx, "Ballast.cpp", text);
    free(text);
    ASSERT_TRUE(index_tree(&fx, SYMBOLS));
    char index[CBM_SZ_2K];
    ASSERT_TRUE(cbm_name_project_index_path("small", index, sizeof(index)));
    cbm_name_index_settle();
    uint64_t file = cbm_name_index_file_version(index);
    put(&fx, "New.cpp", "#include \"World.h\"\nint Brand() { return Unused(); }\n");
    REFS("\"name\":\"Unused\"", "[exact]\nNew.cpp\n  2 Brand\n");
    ASK("find_symbol", "\"name\":\"Brand\"", "New.cpp:2");
    ASK("get_code_snippet", "\"qualified_name\":\"Brand\"", "int Brand()");
    ASK("index_status", "\"verbose\":false", "files: 4\n");
    ASK("index_status", "\"verbose\":false", "newest_version: \"in the memory of this server\"");
    ASSERT_EQ(cbm_name_index_file_version(index), file);
    /* A second server finds the change by itself. */
    cbm_mcp_server_t *first = fx.srv;
    fx.srv = cbm_mcp_server_new(NULL);
    REFS("\"name\":\"Unused\"", "[exact]\nNew.cpp\n  2 Brand\n");
    cbm_mcp_server_free(fx.srv);
    fx.srv = first;
    /* index_repository writes; the version in memory is gone then. */
    put(&fx, "New.cpp", "#include \"World.h\"\n\nint Brand() { return Unused(); }\n");
    REFS("\"name\":\"Unused\"", "[exact]\nNew.cpp\n  3 Brand\n");
    ASSERT_TRUE(index_tree(&fx, SYMBOLS));
    ASSERT_NEQ(cbm_name_index_file_version(index), file);
    ASSERT_EQ(cbm_name_index_file_version(index), cbm_name_index_version(index));
    REFS("\"name\":\"Unused\"", "[exact]\nNew.cpp\n  3 Brand\n");
    close_fixture(&fx);
    PASS();
}

/* An answer from an index that could not be brought up to date says so. */
TEST(outdated_answers_say_so) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx, SYMBOLS));
    char away[CBM_SZ_2K];
    snprintf(away, sizeof(away), "%s/away", fx.base);
    /* Windows keeps a watched folder in its place, so a server that does not watch yet asks. */
    cbm_mcp_server_free(fx.srv);
    fx.srv = cbm_mcp_server_new(NULL);
    ASSERT_EQ(rename(fx.root, away), 0);
    REFS("\"name\":\"Free\"", "outdated: \"changes since ");
    ASK("find_symbol", "\"name\":\"Free\"", "outdated: ");
    ASK("search_graph", "\"name_pattern\":\"Free\"", "outdated: ");
    ASK("get_code_snippet", "\"qualified_name\":\"Free\"", "freshness: missing");
    ASSERT_EQ(rename(away, fx.root), 0);
    REFS("\"name\":\"Free\"", "!outdated");
    ASSERT_EQ(rename(fx.root, away), 0); /* and also when nothing else has happened */
    REFS("\"name\":\"Free\"", "outdated: \"changes since ");
    ASSERT_EQ(rename(away, fx.root), 0);
    REFS("\"name\":\"Free\"", "!outdated");
    close_fixture(&fx);
    PASS();
}

TEST(folder_watch_tells_what_changed) {
    fixture_t fx;
    ASSERT_TRUE(open_empty(&fx));
    put(&fx, "a/one.cpp", "");
    cbm_folder_watch_t *w = cbm_folder_watch_open(fx.root);
    ASSERT_NOT_NULL(w);
    ASSERT_EQ(cbm_folder_watch_poll(w), 0);
    put(&fx, "a/one.cpp", "int x;");
    ASSERT_EQ(cbm_folder_watch_poll(w), CBM_CHANGED_SYMBOLS);
    ASSERT_EQ(cbm_folder_watch_poll(w), 0);
    put(&fx, "a/two.cs", "class A {}");
    put(&fx, "a/three.rs", "fn a() {}");
    ASSERT_EQ(cbm_folder_watch_poll(w), CBM_CHANGED_GRAPH | CBM_CHANGED_FILES);
    put(&fx, "a/note.txt", "text");
    put(&fx, "a/one.obj", "binary");
    ASSERT_EQ(cbm_folder_watch_poll(w), CBM_CHANGED_FILES);
    put(&fx, "Game.uproject", "{}");
    ASSERT_EQ(cbm_folder_watch_poll(w), CBM_CHANGED_ALL);
    put(&fx, "a/Game.Build.cs", "class G {}");
    ASSERT_EQ(cbm_folder_watch_poll(w), CBM_CHANGED_ALL);
    put(&fx, "new/note.txt", ""); /* the new folder may have come with sources */
    ASSERT_EQ(cbm_folder_watch_poll(w), CBM_CHANGED_ALL);
    put(&fx, "a/shader.usf", "void Main() {}");
    ASSERT_EQ(cbm_folder_watch_poll(w), CBM_CHANGED_FILES);
    put(&fx, ".codebase-memory.json", "{\"extra_extensions\":{\".usf\":\"c++\"}}");
    ASSERT_EQ(cbm_folder_watch_poll(w), CBM_CHANGED_ALL);
    put(&fx, "a/shader.usf", "void Main2() {}");
    ASSERT_EQ(cbm_folder_watch_poll(w), CBM_CHANGED_SYMBOLS);
    for (int i = 0; i < 6000; i++) { /* more than Windows keeps */
        char name[64];
        snprintf(name, sizeof(name), "a/quite_a_long_name_for_a_file_%d.txt", i % 50);
        put(&fx, name, "");
    }
    ASSERT_EQ(cbm_folder_watch_poll(w), CBM_CHANGED_ALL);
    ASSERT_EQ(cbm_folder_watch_poll(w), 0);

    char away[CBM_SZ_1K]; /* another folder of the same name is not the one that was watched */
    snprintf(away, sizeof(away), "%s.away", fx.root);
    ASSERT_EQ(rename(fx.root, away), 0);
    ASSERT_EQ(cbm_folder_watch_poll(w), CBM_CHANGED_ALL);
    ASSERT_EQ(cbm_folder_watch_poll(w), CBM_CHANGED_ALL); /* still gone */
    put(&fx, "a/one.cpp", "int y;");
    ASSERT_EQ(cbm_folder_watch_poll(w), CBM_CHANGED_ALL);
    ASSERT_EQ(cbm_folder_watch_poll(w), 0);
    put(&fx, "a/one.cpp", "int z;");
    ASSERT_EQ(cbm_folder_watch_poll(w), CBM_CHANGED_SYMBOLS);
    th_rmtree(away);
    cbm_folder_watch_close(w);
    ASSERT_NULL(cbm_folder_watch_open(TH_PATH(fx.base, "nowhere")));
    close_fixture(&fx);
    PASS();
}

/* ---- the graph in the background, as in the program ---- */

/* argv[2]: the root. Indexes in worker processes, answers at once for C++, and waits for the graph. */
TEST_ROLE(code_tools_host) {
    if (argc != 3) {
        return 2;
    }
    cbm_index_supervisor_mark_host();
    fixture_t fx = {.srv = cbm_mcp_server_new(NULL)};
    char args[CBM_SZ_2K], status[CBM_SZ_2K];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\",\"name\":\"small\"}", argv[2]);
    snprintf(status, sizeof(status), "{\"repo_path\":\"%s\",\"name\":\"small\",\"status\":true}", argv[2]);
    bool right = answers(&fx, "index_repository", args, "\"graph\":\"building in the background\"") &&
                 answers(&fx, "find_references", "{\"name\":\"Free\"}", "AActor::Tick");
    for (int i = 0; right && i < 1000 && answers(&fx, "index_repository", status, "\"state\":\""); i++) {
        char *text = call(&fx, "index_repository", status);
        bool running = strstr(text, "\"running\"") != NULL;
        free(text);
        if (!running) {
            break;
        }
        Sleep(20);
    }
    right = right && answers(&fx, "index_repository", status, "\"succeeded\"") &&
            answers(&fx, "index_status", "{\"project\":\"small\"}", "graph: ready\n") &&
            answers(&fx, "search_graph", "{\"project\":\"small\",\"name_pattern\":\"^Gear$\"}", "Gear Class");
    cbm_mcp_server_free(fx.srv);
    return right ? 0 : 1;
}

static int run_host(const fixture_t *fx, const char *fault) {
    char output[CBM_SZ_1K];
    snprintf(output, sizeof(output), "%s/answer.txt", fx->base);
    const char *argv[] = {cbm_test_program_path, "code_tools_host", fx->root, NULL};
    cbm_proc_opts_t opts = {.bin = cbm_test_program_path, .argv = argv, .stdout_file = output};
    cbm_proc_result_t result = {0};
    if (fault) {
        cbm_setenv("CBM_TEST_FAULT", fault, 1);
    }
    (void)cbm_subprocess_run(&opts, &result);
    cbm_unsetenv("CBM_TEST_FAULT");
    if (result.exit_code != 0) {
        FILE *file = cbm_fopen(output, "rb");
        char line[CBM_SZ_1K];
        while (file && fgets(line, sizeof(line), file)) {
            printf("%s", line);
        }
        if (file) {
            fclose(file);
        }
    }
    return result.exit_code;
}

TEST(graph_is_built_behind_the_answer) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx, SYMBOLS));
    ASSERT_EQ(run_host(&fx, NULL), 0);
    /* A C# file that breaks the graph stage is left out; C and C++ do not notice. */
    put(&fx, "Mill/Bad.cs", "class Bad { }\n");
    ASSERT_EQ(run_host(&fx, "graph:crash:Bad.cs"), 0);
    ASK("index_status", "\"diagnostics\":\"full\"", "graph_without: 1\n  - \"Mill/Bad.cs: crash\"");
    close_fixture(&fx);
    PASS();
}

SUITE(code_tools) {
    (void)cbm_unsetenv("CBM_OLD_C_GRAPH"); /* see test_main.c */
    RUN_TEST(references_callers_are_grouped_and_told_apart);
    RUN_TEST(references_uses_of_every_kind_of_symbol);
    RUN_TEST(references_callees_overrides_and_chains);
    RUN_TEST(references_ask_back_when_the_name_is_ambiguous);
    RUN_TEST(references_likely_places_have_no_vote);
    RUN_TEST(references_certain_places_come_first);
    RUN_TEST(references_tell_apart_what_is_left_out);
    RUN_TEST(references_ask_back_with_what_is_not_resolved);
    RUN_TEST(references_by_place_are_about_that_place);
    RUN_TEST(references_of_tests);
    RUN_TEST(references_of_a_line_with_namespaces);
    RUN_TEST(references_of_a_name_that_a_macro_makes);
    RUN_TEST(references_of_a_name_without_a_declaration);
    RUN_TEST(references_of_a_name_that_every_file_has);
    RUN_TEST(references_chain_without_a_function);
    RUN_TEST(references_of_a_word_of_the_language);
    RUN_TEST(references_of_a_place_show_that_place);
    RUN_TEST(references_end_with_the_deadline_of_the_call);
    RUN_TEST(references_take_the_most_used_symbol_on_every_page);
    RUN_TEST(references_say_what_was_searched_and_cut_off);
    RUN_TEST(references_resolve_the_shapes_of_the_old_graph);
    RUN_TEST(references_survive_broken_code);
    RUN_TEST(code_tools_answer_for_cpp_without_a_graph);
    RUN_TEST(code_snippet_offers_overloads);
    RUN_TEST(graph_has_only_csharp_and_rust);
    RUN_TEST(changed_files_are_in_the_next_answer);
    RUN_TEST(few_changes_do_not_write_the_index);
    RUN_TEST(unread_files_are_named_and_tried_again);
    RUN_TEST(what_others_do_to_the_index_is_noticed);
    RUN_TEST(outdated_answers_say_so);
    RUN_TEST(folder_watch_tells_what_changed);
    RUN_TEST(graph_is_built_behind_the_answer);
    (void)cbm_setenv("CBM_OLD_C_GRAPH", "1", 1);
}
