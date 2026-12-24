/* The methods for editors, docs/EDITOR.md: the requests as they come over the pipe, on a small tree. */
#include "test_framework.h"
#include "test_helpers.h"

#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/constants.h"
#include "foundation/platform.h"
#include "mcp/mcp.h"
#include "names/name_index.h"
#include "names/name_text.h"

#include <windows.h>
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

static const char actor_h[] = "#pragma once\n"                                                /* 1 */
                              "class AActor;\n"                                               /* 2 */
                              "class UObject {\n"                                             /* 3 */
                              "public:\n"                                                     /* 4 */
                              "    virtual void Tick(float Delta);\n"                         /* 5 */
                              "    int Id;\n"                                                 /* 6 */
                              "};\n"                                                          /* 7 */
                              "class AActor : public UObject {\n"                             /* 8 */
                              "public:\n"                                                     /* 9 */
                              "    typedef UObject Super;\n"                                  /* 10 */
                              "    AActor(int Start);\n"                                      /* 11 */
                              "    void Tick(float Delta) override;\n"                        /* 12 */
                              "    void Move(int X);\n"                                       /* 13 */
                              "    void Move(int X, int Y);\n"                                /* 14 */
                              "    int Health;\n"                                             /* 15 */
                              "    static int Count;\n"                                       /* 16 */
                              "};\n"                                                          /* 17 */
                              "#define TWICE(x) ((x) + (x))\n"                                /* 18 */
                              "namespace Tools { int Free(int a); }\n";                       /* 19 */
static const char actor_cpp[] = "#include \"Actor.h\"\n"                                      /* 1 */
                                "int AActor::Count = 0;\n"                                    /* 2 */
                                "void UObject::Tick(float Delta) { Id = 1; }\n"               /* 3 */
                                "AActor::AActor(int Start) : Health(Start) {}\n"              /* 4 */
                                "void AActor::Tick(float Delta)\n"                            /* 5 */
                                "{\n"                                                         /* 6 */
                                "    int Sum = Health;\n"                                     /* 7 */
                                "    Sum += Tools::Free(Sum); // Move it\n"                   /* 8 */
                                "    Move(Sum);\n"                                            /* 9 */
                                "    Move(Sum, 2);\n"                                         /* 10 */
                                "    Health = TWICE(Sum);\n"                                  /* 11 */
                                "}\n"                                                         /* 12 */
                                "void AActor::Move(int X) { Count++; }\n"                     /* 13 */
                                "void AActor::Move(int X, int Y) {}\n"                        /* 14 */
                                "int Tools::Free(int a) { return a; }\n";                     /* 15 */
static const char use_cpp[] = "#include \"Actor.h\"\n"                                        /* 1 */
                              "void Run(AActor *Actor, UObject *Object)\n"                    /* 2 */
                              "{\n"                                                           /* 3 */
                              "    /* \xD0\x94\xD0\xB0 \xF0\x9F\x98\x80 */ Actor->Tick(1);\n" /* 4: 2-byte and 4-byte */
                              "    Object->Tick(1);\n"                                        /* 5 */
                              "    AActor *Other = new AActor(3);\n"                          /* 6 */
                              "    Unknown->Tick(1);\n"                                       /* 7 */
                              "    if (Other) { int Actor = 1; Actor++; }\n"                  /* 8 */
                              "}\n";                                                          /* 9 */

static bool open_empty(fixture_t *fx) {
    memset(fx, 0, sizeof(*fx));
    fx->base = _strdup(th_mktempdir("cbm-editor"));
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

static bool index_tree(const fixture_t *fx, const char *more) {
    char args[CBM_SZ_2K];
    snprintf(args, sizeof(args), "{\"repo_path\":\"%s\",\"name\":\"small\",\"mode\":\"symbols\"%s}", fx->root, more);
    char *result = cbm_mcp_handle_tool(fx->srv, "index_repository", args);
    bool done = result && strstr(result, "indexed");
    free(result);
    return done;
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

/* ---- requests ---- */

/* The answer to a request; `params` with ' instead of ". `text`: the parameter of this name, or NULL. */
static yyjson_doc *request(const fixture_t *fx, const char *method, const char *params, const char *text) {
    char *quoted = _strdup(params);
    for (char *c = quoted; *c; c++) {
        *c = *c == '\'' ? '"' : *c;
    }
    yyjson_doc *in = yyjson_read(quoted, strlen(quoted), 0);
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc), *copy = yyjson_val_mut_copy(doc, yyjson_doc_get_root(in));
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_int(doc, root, "id", 7);
    yyjson_mut_obj_add_str(doc, root, "method", method);
    if (text) {
        yyjson_mut_obj_add_str(doc, copy, "text", text);
    }
    yyjson_mut_obj_add_val(doc, root, "params", copy);
    char *line = yyjson_mut_write(doc, YYJSON_WRITE_ALLOW_INVALID_UNICODE, NULL);
    char *answer = cbm_mcp_server_handle(fx->srv, line);
    yyjson_doc *out = answer ? yyjson_read(answer, strlen(answer), 0) : NULL;
    free(answer);
    free(line);
    yyjson_mut_doc_free(doc);
    yyjson_doc_free(in);
    free(quoted);
    return out;
}

static char shown[CBM_SZ_64K];

static void show(const char *format, ...) {
    size_t used = strlen(shown);
    va_list args;
    va_start(args, format);
    vsnprintf(shown + used, sizeof(shown) - used, format, args);
    va_end(args);
}

static const char *str(yyjson_val *object, const char *key) {
    const char *text = yyjson_get_str(yyjson_obj_get(object, key));
    return text ? text : "";
}

static int num(yyjson_val *object, const char *key) {
    return yyjson_get_int(yyjson_obj_get(object, key));
}

static bool begin_showing(yyjson_doc *doc, yyjson_val **result) {
    yyjson_val *root = yyjson_doc_get_root(doc), *error = yyjson_obj_get(root, "error");
    *result = yyjson_obj_get(root, "result");
    shown[0] = '\0';
    if (error || !*result) {
        show("error %d", num(error, "code"));
    }
    return *result != NULL;
}

/* "World.cpp World.h" */
static const char *files(const fixture_t *fx, const char *method, const char *params) {
    yyjson_doc *doc = request(fx, method, params, NULL);
    yyjson_val *result, *row;
    size_t i, max;
    if (begin_showing(doc, &result)) {
        yyjson_arr_foreach(yyjson_obj_get(result, "files"), i, max, row) {
            show("%s%s", i ? " " : "", str(row, "path"));
        }
    }
    yyjson_doc_free(doc);
    return shown;
}

static void show_places(yyjson_val *rows, const char *title) {
    size_t i, max;
    yyjson_val *row;
    yyjson_arr_foreach(rows, i, max, row) {
        show("%s%s%s:%d:%d%s", i ? "," : "", i ? "" : title, str(row, "path"), num(row, "line"), num(row, "column"),
             yyjson_get_bool(yyjson_obj_get(row, "here")) ? "*" : "");
    }
}

/* "symbol AActor::Tick def Actor.cpp:5:14* decl Actor.h:12:10 go Actor.h:12:10" */
static const char *meaning(const fixture_t *fx, const char *params, const char *text) {
    yyjson_doc *doc = request(fx, "editor/goto", params, text);
    yyjson_val *result;
    if (begin_showing(doc, &result)) {
        yyjson_val *symbol = yyjson_obj_get(result, "symbol"), *go = yyjson_obj_get(result, "go");
        show("%s%s", str(result, "means"), strcmp(str(result, "certainty"), "likely") == 0 ? "?" : "");
        if (symbol) {
            show(" %s%s%s", str(symbol, "scope"), *str(symbol, "scope") ? "::" : "", str(symbol, "name"));
        }
        show_places(yyjson_obj_get(result, "definitions"), " def ");
        show_places(yyjson_obj_get(result, "declarations"), " decl ");
        show_places(yyjson_obj_get(result, "candidates"), " like ");
        if (go) {
            show(" go %s:%d:%d", str(go, "path"), num(go, "line"), num(go, "column"));
        }
    }
    yyjson_doc_free(doc);
    return shown;
}

/* "3: Use.cpp:4:20+4 call Run; ..." */
static const char *places(const fixture_t *fx, const char *params, const char *text) {
    yyjson_doc *doc = request(fx, "editor/references", params, text);
    yyjson_val *result, *row;
    size_t i, max;
    if (begin_showing(doc, &result)) {
        show("%d:", num(result, "total"));
        yyjson_arr_foreach(yyjson_obj_get(result, "places"), i, max, row) {
            const char *certainty = str(row, "certainty");
            show(" %s:%d:%d+%d %s%s%s%s%s;", str(row, "path"), num(row, "line"), num(row, "column"), num(row, "length"),
                 str(row, "use"), yyjson_get_bool(yyjson_obj_get(row, "write")) ? "=" : "", *str(row, "in") ? " " : "",
                 str(row, "in"), strcmp(certainty, "exact") == 0 ? "" : certainty);
        }
    }
    yyjson_doc_free(doc);
    return shown;
}

/* A member of the result as JSON. */
static const char *part(const fixture_t *fx, const char *method, const char *params, const char *text,
                        const char *pointer) {
    yyjson_doc *doc = request(fx, method, params, text);
    yyjson_val *result;
    if (begin_showing(doc, &result)) {
        char *json = yyjson_val_write(yyjson_ptr_get(result, pointer), 0, NULL);
        show("%s", json ? json : "none");
        free(json);
    }
    yyjson_doc_free(doc);
    return shown;
}

static bool open_fixture(fixture_t *fx) {
    if (!open_empty(fx)) {
        return false;
    }
    put(fx, "Actor.h", actor_h);
    put(fx, "Actor.cpp", actor_cpp);
    put(fx, "Use.cpp", use_cpp);
    char params[CBM_SZ_2K];
    snprintf(params, sizeof(params), "{'path':'%s/Some.sln'}", fx->root);
    return index_tree(fx, "") && strcmp(part(fx, "editor/open", params, NULL, "/project"), "\"small\"") == 0;
}

/* Waits for what runs in the background. */
static bool wait_ready(const fixture_t *fx) {
    for (int i = 0; i < 2000; i++) {
        if (strcmp(part(fx, "editor/state", "{}", NULL, "/state"), "\"ready\"") == 0) {
            return true;
        }
        Sleep(5);
    }
    return false;
}

#define GOTO(params, expected) ASSERT_STR_EQ(meaning(&fx, params, NULL), expected)
#define GOTO_IN(text, params, expected) ASSERT_STR_EQ(meaning(&fx, params, text), expected)
#define REFS(params, expected) ASSERT_STR_EQ(places(&fx, params, NULL), expected)

/* A copy of a text in which the first `from` is `to`; one at a time. */
static const char *edit(const char *text, const char *from, const char *to) {
    static char out[CBM_SZ_16K];
    const char *at = strstr(text, from);
    snprintf(out, sizeof(out), "%.*s%s%s", at ? (int)(at - text) : 0, text, to, at ? at + strlen(from) : "");
    return out;
}

/* ---- project and state ---- */

TEST(editor_open_finds_the_project_of_a_path) {
    fixture_t fx;
    ASSERT_TRUE(open_empty(&fx));
    ASSERT_STR_EQ(part(&fx, "editor/state", "{}", NULL, "/state"), "\"missing\"");
    ASSERT_STR_EQ(part(&fx, "editor/symbols", "{'query':'x'}", NULL, ""), "error -32001");
    ASSERT_STR_EQ(part(&fx, "editor/open", "{'path':'C:/nowhere/a.sln'}", NULL, "/state"), "\"missing\"");
    put(&fx, "Game/Game.uproject", "{}");
    put(&fx, "Game/a.cpp", "int a;\n");
    ASSERT_TRUE(index_tree(&fx, ""));
    ASSERT_STR_EQ(part(&fx, "editor/open", "{'path':'C:/nowhere/a.sln'}", NULL, "/projects/0/name"), "\"small\"");
    char params[CBM_SZ_2K];
    snprintf(params, sizeof(params), "{'path':'%s/Game/a.cpp'}", fx.root);
    for (char *c = params + 9; *c; c++) { /* any slashes and case */
        *c = *c == '/' ? '\\' : (char)toupper(*c);
    }
    char doubled[CBM_SZ_4K] = "";
    for (const char *c = params; *c; c++) {
        size_t used = strlen(doubled);
        snprintf(doubled + used, sizeof(doubled) - used, *c == '\\' ? "\\\\" : "%c", *c);
    }
    ASSERT_STR_EQ(part(&fx, "editor/open", doubled, NULL, "/project"), "\"small\"");
    ASSERT_TRUE(wait_ready(&fx));
    ASSERT_STR_EQ(part(&fx, "editor/state", "{}", NULL, "/files"), "1");
    ASSERT_NOT_NULL(strstr(part(&fx, "editor/state", "{}", NULL, "/uproject"), "Game/Game.uproject"));
    ASSERT_STR_EQ(part(&fx, "editor/open", "{'project':'small'}", NULL, "/project"), "\"small\"");
    close_fixture(&fx);
    PASS();
}

TEST(editor_errors_and_hidden_methods) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx));
    ASSERT_STR_EQ(part(&fx, "editor/nothing", "{}", NULL, ""), "error -32601");
    ASSERT_STR_EQ(part(&fx, "editor/open", "{}", NULL, ""), "error -32602");
    ASSERT_STR_EQ(part(&fx, "editor/symbols", "{}", NULL, ""), "error -32602");
    ASSERT_STR_EQ(part(&fx, "editor/symbols", "{'query':'a','kinds':'gizmo'}", NULL, ""), "error -32602");
    ASSERT_STR_EQ(part(&fx, "editor/goto", "{'path':'Use.cpp'}", NULL, ""), "error -32602");
    ASSERT_STR_EQ(part(&fx, "editor/goto", "{'line':1,'column':1}", NULL, ""), "error -32602");
    ASSERT_STR_EQ(
        part(&fx, "editor/references", "{'path':'Actor.h','line':8,'name':'AActor','relation':'x'}", NULL, ""),
        "error -32602");
    ASSERT_STR_EQ(part(&fx, "editor/outline", "{'path':'none.cpp'}", NULL, ""), "error -32002");
    ASSERT_STR_EQ(part(&fx, "editor/symbols", "{'query':'a','project':'other'}", NULL, ""), "error -32001");
    /* Agents do not see them. */
    char *tools = cbm_mcp_tools_list();
    ASSERT_NULL(strstr(tools, "editor/"));
    ASSERT_EQ(cbm_mcp_tool_count(), 11);
    free(tools);
    char *result = cbm_mcp_handle_tool(fx.srv, "editor/state", "{}");
    ASSERT_NOT_NULL(strstr(result, "unknown tool"));
    free(result);
    close_fixture(&fx);
    PASS();
}

/* ---- files ---- */

static bool wait_files(const fixture_t *fx, const char *params, const char *expected) {
    for (int i = 0; i < 1500 && strcmp(files(fx, "editor/files", params), expected) != 0; i++) {
        Sleep(5);
    }
    return strcmp(shown, expected) == 0;
}

TEST(editor_files_by_fragments) {
    fixture_t fx;
    ASSERT_TRUE(open_empty(&fx));
    static const char *const all[] = {"Engine/Source/Runtime/Engine/Private/World.cpp",
                                      "Engine/Source/Runtime/Engine/Classes/World.h",
                                      "Engine/Source/Runtime/Engine/Private/WorldFolder.cpp",
                                      "Engine/Source/Runtime/Core/Async/TaskGraph.cpp",
                                      "Engine/Source/ThirdParty/Big/World.cpp",
                                      "Game/Source/Game/MyActor.h",
                                      "Game/Source/Game/ThingActor.h",
                                      "Engine/Source/Runtime/Engine/Classes/Actor.h",
                                      "Engine/Source/Runtime/Engine/Classes/SubActor.h"};
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        put(&fx, all[i], "int a;\n");
    }
    put(&fx, "Game/Game.uproject", "{}");
    put(&fx, "Game/Source/Game/Game.Build.cs", "class Game { }");
    put(&fx, "Game/Config/DefaultGame.ini", "[a]");
    put(&fx, "Game/Saved/Config/Other.ini", "[a]");
    ASSERT_TRUE(index_tree(&fx, ",\"third_party\":\"all\""));
    ASSERT_STR_EQ(part(&fx, "editor/open", "{'project':'small'}", NULL, "/project"), "\"small\"");
#define FILES(query, expected) ASSERT_STR_EQ(files(&fx, "editor/files", "{'query':'" query "'}"), expected)
    FILES("world.cpp", "Engine/Source/Runtime/Engine/Private/World.cpp Engine/Source/ThirdParty/Big/World.cpp");
    FILES("world cpp", "Engine/Source/Runtime/Engine/Private/World.cpp "
                       "Engine/Source/Runtime/Engine/Private/WorldFolder.cpp Engine/Source/ThirdParty/Big/World.cpp");
    FILES("cpp world", "Engine/Source/Runtime/Engine/Private/World.cpp "
                       "Engine/Source/Runtime/Engine/Private/WorldFolder.cpp Engine/Source/ThirdParty/Big/World.cpp");
    FILES("tskgr", "Engine/Source/Runtime/Core/Async/TaskGraph.cpp");
    FILES("WLDFLD", "Engine/Source/Runtime/Engine/Private/WorldFolder.cpp");
    /* The whole name first; of equal ones the game. */
    FILES("actor.h", "Engine/Source/Runtime/Engine/Classes/Actor.h Game/Source/Game/MyActor.h "
                     "Game/Source/Game/ThingActor.h Engine/Source/Runtime/Engine/Classes/SubActor.h");
    FILES("engine\\\\private folder", "Engine/Source/Runtime/Engine/Private/WorldFolder.cpp");
    FILES("thirdparty/world", "Engine/Source/ThirdParty/Big/World.cpp"); /* folders between them */
    FILES("runtime/world.cpp", "Engine/Source/Runtime/Engine/Private/World.cpp");
    FILES("async", "Engine/Source/Runtime/Core/Async/TaskGraph.cpp"); /* only a folder has it */
    FILES("nothing_like_that", "");
    FILES("async/", "Engine/Source/Runtime/Core/Async/TaskGraph.cpp");
    /* What is left out: by the name, or by a folder with a slash. Dots: the start of a name, or a part with the dot. */
    FILES("world -folder",
          "Engine/Source/Runtime/Engine/Classes/World.h Engine/Source/Runtime/Engine/Private/World.cpp "
          "Engine/Source/ThirdParty/Big/World.cpp");
    FILES("world -.h -thirdparty/ -.worldf", "Engine/Source/Runtime/Engine/Private/World.cpp");
    FILES("-engine tskgr", "Engine/Source/Runtime/Core/Async/TaskGraph.cpp");
    FILES(".actor", "Engine/Source/Runtime/Engine/Classes/Actor.h");
    FILES("nothing, tskgr cpp ,worldfolder -zzz",
          "Engine/Source/Runtime/Engine/Private/WorldFolder.cpp Engine/Source/Runtime/Core/Async/TaskGraph.cpp");
    ASSERT_STR_EQ(files(&fx, "editor/files", "{'query':'tskgr','abbreviations':false}"), "");
    ASSERT_STR_EQ(files(&fx, "editor/files", "{'query':'actor','origins':'project'}"),
                  "Game/Source/Game/MyActor.h Game/Source/Game/ThingActor.h");
    ASSERT_STR_EQ(files(&fx, "editor/files", "{'query':'world','origins':'third_party,plugin'}"),
                  "Engine/Source/ThirdParty/Big/World.cpp");
    ASSERT_STR_EQ(files(&fx, "editor/files", "{'query':'world','origins':'mars'}"), "error -32602");
    /* Files that are open come first, also those of other folders, and only once. */
    ASSERT_STR_EQ(files(&fx, "editor/files",
                        "{'query':'actor','open':['D:/Else/Actor.txt','engine\\\\source/runtime/engine/classes/"
                        "SubActor.h','D:/Else/World.h',7]}"),
                  "D:/Else/Actor.txt Engine/Source/Runtime/Engine/Classes/Actor.h "
                  "Engine/Source/Runtime/Engine/Classes/SubActor.h Game/Source/Game/MyActor.h "
                  "Game/Source/Game/ThingActor.h");
    ASSERT_STR_EQ(
        files(&fx, "editor/files", "{'query':' -thing -game','open':['Engine/Source/Runtime/Engine/Classes/Actor.h']}"),
        "Engine/Source/Runtime/Engine/Classes/Actor.h Game/Source/Game/MyActor.h");
    ASSERT_STR_EQ(part(&fx, "editor/files", "{'query':'world.cpp'}", NULL, "/files/1/origin"), "\"third_party\"");
    ASSERT_STR_EQ(part(&fx, "editor/files", "{'query':'actor','limit':1}", NULL, "/total"), "4");
    /* Files that are in no index; not what programs write. */
    ASSERT_TRUE(wait_files(&fx, "{'query':'build.cs'}", "Game/Source/Game/Game.Build.cs"));
    FILES(".ini", "Game/Config/DefaultGame.ini");
    ASSERT_STR_EQ(part(&fx, "editor/files", "{'query':'game.ini'}", NULL, "/partial"), "none");
    ASSERT_STR_EQ(part(&fx, "editor/files", "{'query':''}", NULL, "/total"), "5"); /* those of the game */
    ASSERT_STR_EQ(part(&fx, "editor/files", "{}", NULL, "/files/0/origin"), "\"project\"");
    /* New and deleted ones. */
    put(&fx, "Game/Source/Game/Fresh.cpp", "int b;\n");
    FILES("fresh", "Game/Source/Game/Fresh.cpp");
    remove(TH_PATH(fx.root, "Game/Source/Game/Fresh.cpp"));
    FILES("fresh", "");
    close_fixture(&fx);
    PASS();
}

TEST(editor_sees_new_files_of_other_kinds) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx));
    ASSERT_TRUE(wait_files(&fx, "{'query':'note'}", ""));
    ASSERT_TRUE(wait_ready(&fx));
    put(&fx, "Note.ini", "a");
    ASSERT_TRUE(wait_files(&fx, "{'query':'note'}", "Note.ini")); /* after a pause of 5 seconds at most */
    close_fixture(&fx);
    PASS();
}

TEST(editor_counterpart_of_a_file) {
    fixture_t fx;
    ASSERT_TRUE(open_empty(&fx));
    static const char *const all[] = {"Src/Runtime/Engine/Private/Sub/World.cpp",
                                      "Src/Runtime/Engine/Public/Sub/World.h",
                                      "Src/Runtime/Engine/Public/Sub/World.inl",
                                      "Src/Editor/Tool/Far/Away/World.h",
                                      "Src/Runtime/Engine/Private/WorldA.cpp",
                                      "Src/Runtime/Alone.h",
                                      "Src/Other/Private/World.cpp",
                                      "Src/Runtime/Api/Two.h",
                                      "Src/Editor/Two.cpp"};
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        put(&fx, all[i], "int a;\n");
    }
    ASSERT_TRUE(index_tree(&fx, ""));
    ASSERT_STR_EQ(part(&fx, "editor/open", "{'project':'small'}", NULL, "/project"), "\"small\"");
    ASSERT_STR_EQ(files(&fx, "editor/counterpart", "{'path':'Src/Runtime/Engine/Private/Sub/World.cpp'}"),
                  "Src/Runtime/Engine/Public/Sub/World.h Src/Runtime/Engine/Public/Sub/World.inl");
    ASSERT_STR_EQ(files(&fx, "editor/counterpart", "{'path':'src\\\\runtime\\\\engine\\\\public\\\\sub\\\\world.H'}"),
                  "Src/Runtime/Engine/Private/Sub/World.cpp Src/Runtime/Engine/Public/Sub/World.inl");
    ASSERT_STR_EQ(files(&fx, "editor/counterpart", "{'path':'Src/Runtime/Alone.h'}"), "");
    ASSERT_STR_EQ(files(&fx, "editor/counterpart", "{'path':'Src/Runtime/Api/Two.h'}"), "Src/Editor/Two.cpp");
    ASSERT_STR_EQ(files(&fx, "editor/counterpart", "{'path':'Src/Runtime/Readme.md'}"), "");
    close_fixture(&fx);
    PASS();
}

/* ---- symbols and outline ---- */

TEST(editor_symbols_with_code) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx));
    ASSERT_STR_EQ(part(&fx, "editor/symbols", "{'query':'UObject::Tick','code':true}", NULL, "/symbols/0"),
                  "{\"name\":\"Tick\",\"scope\":\"UObject\",\"kind\":\"method\",\"path\":\"Actor.cpp\",\"line\":3,"
                  "\"end_line\":3,\"flags\":[\"definition\"],\"column\":15,\"length\":4,\"params\":\"(float Delta)\","
                  "\"code\":\"void UObject::Tick(float Delta) { Id = 1; }\",\"code_column\":1}");
    ASSERT_STR_EQ(
        part(&fx, "editor/symbols", "{'query':'actr'}", NULL, "/symbols/0"),
        "{\"name\":\"AActor\",\"scope\":\"\",\"kind\":\"class\",\"path\":\"Actor.h\",\"line\":8,\"end_line\":17,"
        "\"flags\":[\"definition\"]}");
    ASSERT_STR_EQ(part(&fx, "editor/symbols", "{'query':'move','kinds':'function','limit':1}", NULL, "/total"), "4");
    ASSERT_STR_EQ(part(&fx, "editor/symbols", "{'query':'move','path':'Actor.h'}", NULL, "/total"), "2");
    /* Words for the lists of an editor. */
#define TOTAL(params, expected) ASSERT_STR_EQ(part(&fx, "editor/symbols", params, NULL, "/total"), expected)
    TOTAL("{'query':'tick'}", "4");
    TOTAL("{'query':'tick -uobject'}", "2"); /* in the scope */
    TOTAL("{'query':'tick -TIC'}", "0");
    TOTAL("{'query':'tick -.obj -act.'}", "4"); /* neither starts nor ends like this */
    TOTAL("{'query':'tick -.uobj'}", "2");
    TOTAL("{'query':'.actor'}", "0");
    TOTAL("{'query':'.aact','kinds':'class'}", "1");
    TOTAL("{'query':'ctor.','kinds':'class'}", "1");
    TOTAL("{'query':'cto.','kinds':'class'}", "0");
    TOTAL("{'query':'UObject::.tick'}", "2");
    TOTAL("{'query':'actr'}", "3");
    TOTAL("{'query':'actr','abbreviations':false}", "0");
    TOTAL("{'query':'tick','origins':'third_party'}", "0");
    TOTAL("{'query':'tick','origins':'engine'}", "4"); /* without a game they are the same */
    TOTAL("{'query':'tick','origins':'project'}", "4");
    ASSERT_STR_EQ(part(&fx, "editor/symbols", "{'query':'tick','origins':'x'}", NULL, "/total"), "error -32602");
    ASSERT_STR_EQ(part(&fx, "editor/symbols", "{'query':' '}", NULL, "/symbols"), "[]");
    ASSERT_STR_EQ(part(&fx, "editor/symbols", "{'query':'zzz'}", NULL, "/symbols"), "[]");
    close_fixture(&fx);
    PASS();
}

TEST(editor_outline_of_a_file_or_text) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx));
    ASSERT_STR_EQ(part(&fx, "editor/outline", "{'path':'Actor.h'}", NULL, "/symbols/6"),
                  "{\"name\":\"AActor\",\"scope\":\"AActor\",\"kind\":\"method\",\"line\":11,\"end_line\":11,"
                  "\"column\":5,\"length\":6,\"flags\":[],\"parent\":4,\"params\":\"(int Start)\"}");
    ASSERT_STR_EQ(part(&fx, "editor/outline", "{'path':'Actor.h'}", NULL, "/symbols/4/end_line"), "17");
    /* As it is in the editor, and of a file that no index has. */
    ASSERT_STR_EQ(part(&fx, "editor/outline", "{'path':'Actor.h'}",
                       "\r\n/* \xD0\x94 */ int f(int a, /* b */\r\n int c);", "/symbols"),
                  "[{\"name\":\"f\",\"scope\":\"\",\"kind\":\"function\",\"line\":2,\"end_line\":3,\"column\":13,"
                  "\"length\":1,\"flags\":[],\"parent\":-1,\"params\":\"(int a, int c)\"}]");
    put(&fx, "../Outside.cpp", "struct A { int x; };");
    char params[CBM_SZ_2K];
    snprintf(params, sizeof(params), "{'path':'%s/../Outside.cpp'}", fx.root);
    ASSERT_STR_EQ(part(&fx, "editor/outline", params, NULL, "/symbols/1/scope"), "\"A\"");
    ASSERT_STR_EQ(part(&fx, "editor/outline", "{'path':'a.txt'}", "class A {};", "/symbols"), "[]");
    ASSERT_STR_EQ(part(&fx, "editor/outline", "{'path':'Actor.h'}", "", "/symbols"), "[]");
    close_fixture(&fx);
    PASS();
}

/* ---- what a name means ---- */

#define TICK "symbol AActor::Tick def Actor.cpp:5:14 decl Actor.h:12:10 go Actor.cpp:5:14"

TEST(editor_goto_leads_to_the_definition_and_back) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx));
    GOTO("{'path':'Use.cpp','line':4,'column':24}", TICK); /* UTF-16 units: the comment has 4-byte characters */
    GOTO("{'path':'Use.cpp','line':4,'column':27}", TICK);
    GOTO("{'path':'Use.cpp','line':4,'column':28}", TICK); /* behind it */
    GOTO("{'path':'Use.cpp','line':4,'column':29}", "nothing");
    GOTO("{'path':'Use.cpp','line':4,'name':'Tick'}", TICK);
    ASSERT_STR_EQ(part(&fx, "editor/goto", "{'path':'Use.cpp','line':4,'column':25}", NULL, "/column"), "24");
    ASSERT_STR_EQ(part(&fx, "editor/goto", "{'path':'Use.cpp','line':4,'column':25}", NULL, "/length"), "4");
    GOTO("{'path':'Actor.cpp','line':5,'column':14}",
         "symbol AActor::Tick def Actor.cpp:5:14* decl Actor.h:12:10 go Actor.h:12:10");
    GOTO("{'path':'Actor.h','line':12,'column':10}",
         "symbol AActor::Tick def Actor.cpp:5:14 decl Actor.h:12:10* go Actor.cpp:5:14");
    /* The overload that is called, and the one that stands there. */
    GOTO("{'path':'Actor.cpp','line':9,'column':5}",
         "symbol AActor::Move def Actor.cpp:13:14 decl Actor.h:13:10 go Actor.cpp:13:14");
    GOTO("{'path':'Actor.cpp','line':10,'column':5}",
         "symbol AActor::Move def Actor.cpp:14:14 decl Actor.h:14:10 go Actor.cpp:14:14");
    GOTO("{'path':'Actor.h','line':14,'column':10}",
         "symbol AActor::Move def Actor.cpp:14:14 decl Actor.h:14:10* go Actor.cpp:14:14");
    GOTO("{'path':'Actor.cpp','line':8,'name':'Free'}",
         "symbol Tools::Free def Actor.cpp:15:12 decl Actor.h:19:23 go Actor.cpp:15:12");
    GOTO("{'path':'Actor.cpp','line':13,'name':'Count'}",
         "symbol AActor::Count def Actor.cpp:2:13 decl Actor.h:16:16 go Actor.cpp:2:13");
    close_fixture(&fx);
    PASS();
}

TEST(editor_goto_of_other_names) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx));
    GOTO("{'path':'Actor.cpp','line':7,'name':'Health'}", "symbol AActor::Health def Actor.h:15:9 go Actor.h:15:9");
    GOTO("{'path':'Actor.h','line':15,'name':'Health'}", "symbol AActor::Health def Actor.h:15:9*");
    GOTO("{'path':'Actor.cpp','line':11,'name':'TWICE'}", "symbol TWICE def Actor.h:18:9 go Actor.h:18:9");
    GOTO("{'path':'Use.cpp','line':2,'name':'AActor'}", "symbol AActor def Actor.h:8:7 go Actor.h:8:7");
    GOTO("{'path':'Actor.h','line':2,'name':'AActor'}", "symbol AActor def Actor.h:8:7 go Actor.h:8:7");
    /* An object is made: the class, and its constructor beside it. */
    GOTO("{'path':'Use.cpp','line':6,'column':25}", "symbol AActor def Actor.h:8:7 go Actor.h:8:7");
    ASSERT_STR_EQ(part(&fx, "editor/goto", "{'path':'Use.cpp','line':6,'column':25}", NULL, "/constructor/line"), "4");
    GOTO("{'path':'Actor.cpp','line':4,'column':9}",
         "symbol AActor::AActor def Actor.cpp:4:9* decl Actor.h:11:5 go Actor.h:11:5");
    /* Local names, the inner one hides the outer one. */
    GOTO("{'path':'Actor.cpp','line':11,'name':'Sum'}", "local go Actor.cpp:7:9");
    GOTO("{'path':'Actor.cpp','line':7,'name':'Sum'}", "local go Actor.cpp:7:9");
    GOTO("{'path':'Use.cpp','line':5,'name':'Object'}", "local go Use.cpp:2:34");
    GOTO("{'path':'Use.cpp','line':8,'column':34}", "local go Use.cpp:8:22");
    /* Files. */
    GOTO("{'path':'Use.cpp','line':1,'column':14}", "file go Actor.h:1:1");
    GOTO("{'path':'Use.cpp','line':1,'column':3}", "file go Actor.h:1:1");
    GOTO_IN("#include <no.h>\n", "{'path':'Use.cpp','line':1,'column':3}", "file");
    GOTO_IN("#include <x/Actor.h>\n#include \"../tree/Actor.h\"\n", "{'path':'Use.cpp','line':1,'column':3}", "file");
    /* Not known: what has the name anywhere. */
    GOTO("{'path':'Use.cpp','line':7,'name':'Tick'}",
         "unknown like Actor.cpp:3:15,Actor.cpp:5:14,Actor.h:5:18,Actor.h:12:10");
    GOTO("{'path':'Use.cpp','line':7,'name':'Unknown'}", "unknown");
    GOTO("{'path':'Actor.cpp','line':8,'column':34}", /* in a comment */
         "unknown like Actor.cpp:13:14,Actor.cpp:14:14,Actor.h:13:10,Actor.h:14:10");
    GOTO("{'path':'Actor.cpp','line':7,'column':6}", "nothing");   /* int */
    GOTO("{'path':'Actor.cpp','line':10,'column':15}", "nothing"); /* 2 */
    GOTO("{'path':'Actor.cpp','line':99,'column':1}", "nothing");
    GOTO("{'path':'Actor.cpp','line':1,'column':999}", "file go Actor.h:1:1");
    GOTO("{'path':'Missing.cpp','line':1,'column':1}", "error -32002");
    /* A file that is in no index: only the word is known. */
    GOTO_IN("void f() { Tools::Free(1); }", "{'path':'C:/else/New.cpp','line':1,'column':20}",
            "unknown like Actor.cpp:15:12,Actor.h:19:23 go Actor.cpp:15:12");
    close_fixture(&fx);
    PASS();
}

TEST(editor_goto_with_types) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx));
    put(&fx, "Types.cpp",
        "#include \"Actor.h\"\n"                           /* 1 */
        "template <class T> struct TList { T *Items; };\n" /* 2 */
        "TList<AActor> All;\n"                             /* 3 */
        "AActor *Find(int Id);\n"                          /* 4 */
        "void Go()\n"                                      /* 5 */
        "{\n"                                              /* 6 */
        "    auto Found = Find(1);\n"                      /* 7 */
        "    int Number = Found->Health;\n"                /* 8 */
        "}\n");
#define TYPE(params, pointer) part(&fx, "editor/goto", params, NULL, pointer)
    ASSERT_STR_EQ(TYPE("{'path':'Types.cpp','line':8,'name':'Found','types':true}", "/types/0/name"), "\"AActor\"");
    ASSERT_STR_EQ(TYPE("{'path':'Types.cpp','line':8,'name':'Found','types':true}", "/types/0/line"), "8");
    ASSERT_STR_EQ(TYPE("{'path':'Types.cpp','line':8,'name':'Found'}", "/types"), "none");
    ASSERT_STR_EQ(TYPE("{'path':'Actor.cpp','line':7,'name':'Health'}", "/definitions/0/code_column"), "5");
    ASSERT_STR_EQ(TYPE("{'path':'Types.cpp','line':8,'name':'Number','types':true}", "/types"), "none");
    ASSERT_STR_EQ(TYPE("{'path':'Types.cpp','line':3,'name':'All','types':true}", "/types/0/name"), "\"TList\"");
    ASSERT_STR_EQ(TYPE("{'path':'Types.cpp','line':3,'name':'All','types':true}", "/types/1/name"), "\"AActor\"");
    ASSERT_STR_EQ(TYPE("{'path':'Types.cpp','line':7,'name':'Find','types':true}", "/types/0/name"), "\"AActor\"");
    ASSERT_STR_EQ(TYPE("{'path':'Actor.h','line':8,'name':'AActor','types':true}", "/bases/0/name"), "\"UObject\"");
    ASSERT_STR_EQ(TYPE("{'path':'Actor.h','line':3,'name':'UObject','types':true}", "/bases"), "none");
    close_fixture(&fx);
    PASS();
}

TEST(editor_goto_in_text_that_is_not_saved) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx));
    /* Lines were added above: the places in this file move along. */
    const char *moved = edit(actor_cpp, "int AActor::Count", "// new\n\nint Fresh;\nint AActor::Count");
    GOTO_IN(moved, "{'path':'Actor.cpp','line':12,'column':5}",
            "symbol AActor::Move def Actor.cpp:16:14 decl Actor.h:13:10 go Actor.cpp:16:14");
    GOTO_IN(moved, "{'path':'Actor.cpp','line':14,'name':'Sum'}", "local go Actor.cpp:10:9");
    /* The function itself is another one: new local names count, too. */
    const char *changed = edit(actor_cpp, "    Move(Sum);\n",
                               "    AActor *Brand = 0;\n    Brand->Health = 1;\n    Brand->Move(1, 2);\n    "
                               "for (int Lap = 0; Lap < 3; Lap++) {}\n    Move(Sum);\n");
    GOTO_IN(changed, "{'path':'Actor.cpp','line':10,'column':12}",
            "symbol AActor::Health def Actor.h:15:9 go Actor.h:15:9");
    GOTO_IN(changed, "{'path':'Actor.cpp','line':10,'column':5}", "local go Actor.cpp:9:13");
    GOTO_IN(changed, "{'path':'Actor.cpp','line':11,'column':12}",
            "symbol AActor::Move def Actor.cpp:18:14 decl Actor.h:14:10 go Actor.cpp:18:14");
    GOTO_IN(changed, "{'path':'Actor.cpp','line':12,'column':32}", "local go Actor.cpp:12:14");
    GOTO_IN(changed, "{'path':'Actor.cpp','line':13,'column':5}",
            "symbol AActor::Move def Actor.cpp:17:14 decl Actor.h:13:10 go Actor.cpp:17:14");
    /* New functions, of a class and without one. */
    const char *function = edit(actor_cpp, "int Tools::Free",
                                "void AActor::Brand(UObject *Thing) { Thing->Tick(1); Health = 2; }\nint Tools::Free");
    GOTO_IN(function, "{'path':'Actor.cpp','line':15,'column':46}",
            "symbol UObject::Tick def Actor.cpp:3:15 decl Actor.h:5:18 go Actor.cpp:3:15");
    GOTO_IN(function, "{'path':'Actor.cpp','line':15,'name':'Health'}",
            "symbol AActor::Health def Actor.h:15:9 go Actor.h:15:9");
    GOTO_IN(function, "{'path':'Actor.cpp','line':15,'name':'Brand'}", "symbol AActor::Brand def Actor.cpp:15:14*");
    /* A new member in a header, and one in a method that is written there. */
    const char *member =
        edit(actor_h, "    int Health;\n", "    int Health;\n    UObject *Fresh;\n    int Get() { return Health; }\n");
    GOTO_IN(member, "{'path':'Actor.h','line':16,'column':5}", "symbol UObject def Actor.h:3:7 go Actor.h:3:7");
    GOTO_IN(member, "{'path':'Actor.h','line':17,'name':'Health'}",
            "symbol AActor::Health def Actor.h:15:9 go Actor.h:15:9");
    GOTO_IN(member, "{'path':'Actor.h','line':20,'name':'TWICE'}", "symbol TWICE def Actor.h:20:9*");
    /* Only this text knows it. */
    const char *fresh = edit(use_cpp, "void Run(", "int Fresh(int a) { return a; }\nvoid Run(");
    char *both = _strdup(fresh);
    GOTO_IN(edit(both, "Object->Tick(1)", "Fresh(1)"), "{'path':'Use.cpp','line':6,'column':5}",
            "symbol? Fresh def Use.cpp:2:5 go Use.cpp:2:5");
    free(both);
    /* Half a line, as while typing; line ends of Windows; nothing at all. */
    GOTO_IN(edit(use_cpp, "    Object->Tick(1);\n", "    if (Object\n    Actor->Tick\n"),
            "{'path':'Use.cpp','line':6,'column':12}", TICK);
    GOTO_IN("#include \"Actor.h\"\r\nvoid Run(AActor *A)\r\n{\r\n\tA->Tick(1);\r\n}\r\n",
            "{'path':'Use.cpp','line':4,'column':5}", TICK);
    GOTO_IN("", "{'path':'Use.cpp','line':1,'column':1}", "nothing");
    close_fixture(&fx);
    PASS();
}

/* Changes that nobody asked the index about, and wrong ones: no text may break anything. */
TEST(editor_goto_survives_any_text) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx));
    char params[CBM_SZ_256], text[CBM_SZ_4K];
    static const char *const junk[] = {"{",       "}",       "(", "<",  "\"",       "/*",
                                       "#if 0\n", "#else\n", "~", "::", "\xC3\xA9", "template<"};
    size_t len = strlen(actor_cpp);
    unsigned seed = 7;
    for (int i = 0; i < 3000; i++) {
        seed = seed * 1103515245u + 12345u;
        size_t cut = (seed >> 8) % len, from = (seed >> 4) % len;
        snprintf(text, sizeof(text), "%.*s%s%s", (int)cut, actor_cpp, junk[i % 12], actor_cpp + (i % 3 ? cut : from));
        snprintf(params, sizeof(params), "{'path':'Actor.cpp','line':%u,'column':%u,'types':true}",
                 1 + (seed >> 6) % 16, 1 + (seed >> 12) % 40);
        const char *answer = meaning(&fx, params, text);
        if (strstr(answer, "error")) {
            printf("\n  %s\n%s\n", params, text);
        }
        ASSERT_NULL(strstr(answer, "error"));
    }
    GOTO("{'path':'Use.cpp','line':4,'name':'Tick'}", TICK);
    close_fixture(&fx);
    PASS();
}

/* ---- references ---- */

TEST(editor_references_in_pages) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx));
    /* Those that are certain, those through a base class, and what is not known. */
    REFS("{'path':'Actor.h','line':12,'name':'Tick'}",
         "3: Use.cpp:4:24+4 call Run; Use.cpp:5:13+4 call Runthrough_base; Use.cpp:7:14+4 unknown Rununresolved;");
    REFS("{'path':'Use.cpp','line':4,'column':24,'limit':1}", "3: Use.cpp:4:24+4 call Run;");
    REFS("{'path':'Use.cpp','line':4,'column':24,'limit':1,'offset':1}", "3: Use.cpp:5:13+4 call Runthrough_base;");
#define PART(params, pointer) part(&fx, "editor/references", params, NULL, pointer)
    ASSERT_STR_EQ(PART("{'path':'Use.cpp','line':4,'column':24,'limit':1}", "/next_offset"), "1");
    ASSERT_STR_EQ(PART("{'path':'Use.cpp','line':4,'column':24,'offset':2}", "/next_offset"), "none");
    ASSERT_STR_EQ(PART("{'path':'Actor.h','line':5,'name':'Tick'}", "/overrides"), "1");
    ASSERT_STR_EQ(PART("{'path':'Use.cpp','line':4,'column':24}", "/places/0/code"),
                  "\"/* \xD0\x94\xD0\xB0 \xF0\x9F\x98\x80 */ Actor->Tick(1);\"");
    ASSERT_STR_EQ(PART("{'path':'Use.cpp','line':4,'column':24}", "/places/0/code_column"), "5");
    ASSERT_STR_EQ(PART("{'path':'Use.cpp','line':4,'column':24,'code':false}", "/places/0/code"), "none");
    ASSERT_STR_EQ(PART("{'path':'Use.cpp','line':4,'column':24}", "/declarations"), "2");
    REFS("{'path':'Actor.h','line':15,'name':'Health','relation':'writes'}",
         "2: Actor.cpp:4:29+6 value= AActor::AActor; Actor.cpp:11:5+6 value= AActor::Tick;");
    REFS("{'path':'Actor.h','line':8,'name':'AActor','relation':'callers'}", "1: Use.cpp:6:25+6 construct Run;");
    REFS("{'path':'Actor.h','line':5,'name':'Tick','relation':'overrides'}", "1: Actor.h:12:10+4 override AActor;");
    REFS("{'path':'Actor.h','line':12,'name':'Tick','relation':'overridden'}", "1: Actor.h:5:18+4 override UObject;");
    ASSERT_STR_EQ(
        PART("{'path':'Actor.cpp','line':5,'name':'Tick','relation':'callees','limit':1}", "/places/0/to/name"),
        "\"Free\"");
    REFS("{'path':'Actor.h','line':12,'name':'Tick','below':'Actor'}", "0:");
    REFS("{'path':'Actor.h','line':3,'name':'UObject','relation':'overrides'}", "1: Actor.h:8:7+6 override AActor;");
    REFS("{'path':'Actor.h','line':8,'name':'AActor','relation':'overrides'}", "0:");
    /* What is not in the list. */
    ASSERT_STR_EQ(PART("{'path':'Actor.h','line':12,'name':'Tick'}", "/not_it/symbols"), "2");
    ASSERT_STR_EQ(PART("{'path':'Actor.h','line':12,'name':'Tick'}", "/reasons/0/places"), "1");
    ASSERT_STR_EQ(PART("{'path':'Actor.h','line':15,'name':'Health','relation':'writes'}", "/other_uses"), "1");
    close_fixture(&fx);
    PASS();
}

TEST(editor_references_of_local_and_unknown_names) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx));
    REFS("{'path':'Actor.cpp','line':10,'name':'Sum'}",
         "6: Actor.cpp:7:9+3 value=; Actor.cpp:8:5+3 value=; Actor.cpp:8:24+3 value; Actor.cpp:9:10+3 value; "
         "Actor.cpp:10:10+3 value; Actor.cpp:11:20+3 value;");
    ASSERT_STR_EQ(PART("{'path':'Actor.cpp','line':10,'name':'Sum'}", "/means"), "\"local\"");
    /* Not the one of the inner block. */
    REFS("{'path':'Use.cpp','line':2,'name':'Actor'}", "2: Use.cpp:2:18+5 value; Use.cpp:4:17+5 value;");
    const char *changed = edit(actor_cpp, "    Move(Sum);\n", "    int More = Sum;\n    Move(More);\n");
    ASSERT_STR_EQ(places(&fx, "{'path':'Actor.cpp','line':10,'name':'More'}", changed),
                  "2: Actor.cpp:9:9+4 value=; Actor.cpp:10:10+4 value;");
    REFS("{'path':'Use.cpp','line':7,'name':'Unknown'}", "0:");
    ASSERT_STR_EQ(PART("{'path':'Use.cpp','line':7,'name':'Unknown'}", "/means"), "\"unknown\"");
    close_fixture(&fx);
    PASS();
}

/* ---- how new the answers are ---- */

TEST(editor_answers_at_once_or_up_to_date) {
    fixture_t fx;
    ASSERT_TRUE(open_fixture(&fx));
    ASSERT_TRUE(wait_ready(&fx));
    put(&fx, "New.cpp", "int BrandNew = 1;\n");
    ASSERT_STR_EQ(part(&fx, "editor/symbols", "{'query':'BrandNew','wait':false}", NULL, "/stale"), "true");
    ASSERT_TRUE(wait_ready(&fx));
    ASSERT_STR_EQ(part(&fx, "editor/symbols", "{'query':'BrandNew','wait':false}", NULL, "/total"), "1");
    ASSERT_STR_EQ(part(&fx, "editor/symbols", "{'query':'BrandNew','wait':false}", NULL, "/stale"), "none");
    put(&fx, "New.cpp", "int BrandNew = 1;\nint BrandNew2;\n");
    ASSERT_STR_EQ(part(&fx, "editor/symbols", "{'query':'BrandNew'}", NULL, "/total"), "2"); /* waits */
    /* Many at once, while the update runs behind them. */
    for (int i = 0; i < 40; i++) {
        char text[CBM_SZ_256];
        snprintf(text, sizeof(text), "int BrandNew = %d;\nint Round%d;\n", i, i);
        put(&fx, "New.cpp", text);
        GOTO("{'path':'Use.cpp','line':4,'name':'Tick','wait':false}", TICK);
        ASSERT_STR_EQ(files(&fx, "editor/files", "{'query':'new.cpp','wait':false}"), "New.cpp");
    }
    ASSERT_STR_EQ(part(&fx, "editor/symbols", "{'query':'Round39'}", NULL, "/total"), "1");
    close_fixture(&fx);
    PASS();
}

/* ---- the text helpers ---- */

static bool has_parameters(const char *text, const char *expected) {
    char *found = cbm_text_parameters(text, strlen(text), 0);
    bool right = found ? expected && strcmp(found, expected) == 0 : !expected;
    if (!right) {
        printf("\n  %s: %s\n", text, found ? found : "(none)");
    }
    free(found);
    return right;
}

TEST(editor_text_columns_and_parameters) {
    const char *text = "a\xD0\x94\xF0\x9F\x98\x80z\xC4"; /* 1, 1, 2, 1 units, and a byte that is no UTF-8 */
    ASSERT_EQ(cbm_text_units(text, strlen(text)), 6);
    ASSERT_EQ(cbm_text_bytes(text, strlen(text), 4), 7);
    ASSERT_EQ(cbm_text_bytes(text, strlen(text), 99), strlen(text));
    ASSERT_EQ(cbm_text_line("a\r\nb\nc", 6, 3), 5);
    ASSERT_EQ(cbm_text_line("a\r\nb\nc", 6, 4), 6);
    ASSERT_EQ(cbm_text_line_length("a\r\nb", 4, 0), 1);
    ASSERT_EQ(cbm_text_find("xTick Tick", 10, 0, "Tick"), 6);
    ASSERT_EQ(cbm_text_find("void operator  ==(int)", 22, 0, "operator=="), 5);
    ASSERT_EQ(cbm_text_find("~A();", 5, 0, "~A"), 0);
    ASSERT_EQ(cbm_text_find("abc", 3, 0, "d"), 3);
    ASSERT_TRUE(has_parameters("f(int a,\r\n\t  int b = g(1, \")\") /* c */)", "(int a, int b = g(1, \")\"))"));
    ASSERT_TRUE(has_parameters("f", NULL));
    ASSERT_TRUE(has_parameters("f;(a)", NULL));
    ASSERT_TRUE(has_parameters("operator()(int a) const", "(int a)"));
    ASSERT_TRUE(has_parameters("operator ==(int a)", "(int a)"));
    ASSERT_TRUE(has_parameters("f(int a", "(int a"));
    ASSERT_TRUE(has_parameters("f(/* a", "("));
    PASS();
}

SUITE(editor) {
    RUN_TEST(editor_text_columns_and_parameters);
    RUN_TEST(editor_open_finds_the_project_of_a_path);
    RUN_TEST(editor_errors_and_hidden_methods);
    RUN_TEST(editor_files_by_fragments);
    RUN_TEST(editor_sees_new_files_of_other_kinds);
    RUN_TEST(editor_counterpart_of_a_file);
    RUN_TEST(editor_symbols_with_code);
    RUN_TEST(editor_outline_of_a_file_or_text);
    RUN_TEST(editor_goto_leads_to_the_definition_and_back);
    RUN_TEST(editor_goto_of_other_names);
    RUN_TEST(editor_goto_with_types);
    RUN_TEST(editor_goto_in_text_that_is_not_saved);
    RUN_TEST(editor_goto_survives_any_text);
    RUN_TEST(editor_references_in_pages);
    RUN_TEST(editor_references_of_local_and_unknown_names);
    RUN_TEST(editor_answers_at_once_or_up_to_date);
}
