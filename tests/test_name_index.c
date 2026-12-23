/* The name index: matching, ranking, the file and its replacement under running readers. */
#include "test_framework.h"
#include "test_helpers.h"

#include <stdint.h>

#include "names/name_index.h"
#include "names/name_internal.h"
#include "names/name_match.h"

static const cbm_lang_module_t cpp = {.name = "c++", .scope_separator = "::"};
static const cbm_lang_module_t csharp = {.name = "c#", .scope_separator = "."};

/* ---- a small code base ---- */

typedef struct {
    const char *path;
    uint32_t flags; /* CBM_FILEF_* */
    const char *scope;
    const char *name;
    uint8_t kind;
    uint16_t symbol_flags;
    uint32_t line, lines;
} row_t;

enum { DEF = CBM_SYMF_DEFINITION, FWD = CBM_SYMF_FORWARD, THIRD = CBM_FILEF_THIRD_PARTY, PLUGIN = CBM_FILEF_PLUGIN };

#define CORE "Engine/Source/Runtime/Core/Public/"
#define ENGINE "Engine/Source/Runtime/Engine/"
#define TASKS CORE "Async/TaskGraphInterfaces.h"
#define ARRAY CORE "Containers/Array.h"
#define DELEGATES CORE "Delegates/DelegateCombinations.h"
#define PRIMITIVE ENGINE "Classes/Components/PrimitiveComponent.h"
#define WORLD ENGINE "Classes/Engine/World.h"
#define ACTOR ENGINE "Classes/GameFramework/Actor.h"
#define MOVEMENT ENGINE "Classes/GameFramework/CharacterMovementComponent.h"
#define AI_TICK "Engine/Plugins/AI/Private/AITick.cpp"

/* Rows of one file stand together. */
static const row_t unreal[] = {
    {"Engine/Extras/Share/ShareArray.h", 0, NULL, "TArray", CBM_SYM_CLASS, DEF, 18, 40},
    {AI_TICK, PLUGIN, "FTestHelper", "Tick", CBM_SYM_METHOD, DEF, 5, 3},
    {AI_TICK, PLUGIN, "FTestHelper", "GetWorld", CBM_SYM_METHOD, DEF, 15, 3},
    {TASKS, 0, NULL, "FTaskGraphInterface", CBM_SYM_CLASS, DEF, 158, 170},
    {TASKS, 0, "FTaskGraphInterface", "WaitUntilTaskCompletes", CBM_SYM_METHOD, DEF, 313, 5},
    {TASKS, 0, "FTaskGraphInterface", "IsRunning", CBM_SYM_METHOD, 0, 180, 1},
    {TASKS, 0, NULL, "TStatId", CBM_SYM_CLASS, FWD, 20, 1},
    {TASKS, 0, NULL, "UWorld", CBM_SYM_CLASS, FWD, 21, 1},
    {ARRAY, 0, NULL, "TArray", CBM_SYM_CLASS, DEF, 752, 2800},
    {ARRAY, 0, "TArray", "TArray", CBM_SYM_METHOD, DEF, 800, 3},
    {ARRAY, 0, "TArray", "TArray", CBM_SYM_METHOD, DEF, 810, 3},
    {ARRAY, 0, "TArray", "TArray", CBM_SYM_METHOD, DEF, 820, 3},
    {ARRAY, 0, "TArray", "TArray", CBM_SYM_METHOD, DEF, 830, 3},
    {ARRAY, 0, "TArray<InElementType, InAllocator>", "Add", CBM_SYM_METHOD, DEF, 2600, 3},
    {CORE "Containers/ArrayView.h", 0, NULL, "TArrayView", CBM_SYM_CLASS, DEF, 60, 500},
    {DELEGATES, 0, NULL, "DECLARE_DELEGATE", CBM_SYM_MACRO, DEF, 20, 1},
    {DELEGATES, 0, NULL, "DECLARE_DYNAMIC_MULTICAST_DELEGATE", CBM_SYM_MACRO, DEF, 38, 1},
    {DELEGATES, 0, NULL, "DECLARE_MULTICAST_DELEGATE_OneParam", CBM_SYM_MACRO, DEF, 49, 1},
    {CORE "Logging/LogMacros.h", 0, NULL, "UE_LOG", CBM_SYM_MACRO, DEF, 346, 5},
    {CORE "Math/UnrealMathUtility.h", 0, "FMath", "Lerp", CBM_SYM_METHOD, DEF, 1146, 4},
    {PRIMITIVE, 0, NULL, "UPrimitiveComponent", CBM_SYM_CLASS, DEF, 323, 3100},
    {PRIMITIVE, 0, "UPrimitiveComponent", "bSelectable", CBM_SYM_FIELD, DEF, 400, 1},
    {ENGINE "Classes/Components/StaticMeshComponent.h", 0, NULL, "UStaticMeshComponent", CBM_SYM_CLASS, DEF, 108, 900},
    {ENGINE "Classes/Engine/LODActor.h", 0, "ALODActor", "StaticMeshComponent", CBM_SYM_FIELD, DEF, 79, 1},
    {WORLD, 0, NULL, "UWorld", CBM_SYM_CLASS, DEF, 862, 3700},
    {WORLD, 0, "UWorld", "SpawnActor", CBM_SYM_METHOD, 0, 3400, 1},
    {WORLD, 0, NULL, "UWorldProxy", CBM_SYM_CLASS, DEF, 115, 60},
    {WORLD, 0, "FObserver", "World", CBM_SYM_FIELD, DEF, 200, 1},
    {WORLD, 0, NULL, "GWorld", CBM_SYM_VARIABLE, DEF, 4444, 1},
    {ACTOR, 0, NULL, "AActor", CBM_SYM_CLASS, DEF, 285, 4000},
    {ACTOR, 0, "AActor", "PrimitiveComponents", CBM_SYM_FIELD, DEF, 900, 1},
    {MOVEMENT, 0, NULL, "UCharacterMovementComponent", CBM_SYM_CLASS, DEF, 136, 2600},
    {ENGINE "Private/Actor.cpp", 0, "AActor", "Tick", CBM_SYM_METHOD, DEF, 2096, 30},
    {ENGINE "Private/Actor.cpp", 0, "AActor", "GetWorld", CBM_SYM_METHOD, DEF, 760, 20},
    {ENGINE "Private/LevelActor.cpp", 0, "UWorld", "SpawnActor", CBM_SYM_METHOD, DEF, 495, 300},
    {ENGINE "Private/LevelTick.cpp", 0, "UWorld", "Tick", CBM_SYM_METHOD, DEF, 1506, 400},
    {ENGINE "Private/World.cpp", 0, "UWorld", "GetWorldSettings", CBM_SYM_METHOD, DEF, 5000, 10},
    {ENGINE "Private/World.cpp", 0, "UE::Net::Private", "ServerStat", CBM_SYM_FUNCTION, DEF, 6000, 10},
    {"Engine/Source/ThirdParty/Boost/actor.hpp", THIRD, "boost::phoenix", "actor", CBM_SYM_CLASS, DEF, 139, 100},
    {"Engine/Source/ThirdParty/Boost/array.hpp", THIRD, "boost", "array", CBM_SYM_CLASS, DEF, 61, 200},
};
enum { UNREAL_ROWS = sizeof(unreal) / sizeof(unreal[0]), MAX_FILE_ROWS = 64 };

static uint32_t file_rows(const row_t *rows, uint32_t count) {
    uint32_t n = 1;
    while (n < count && n < MAX_FILE_ROWS && strcmp(rows[n].path, rows[0].path) == 0) {
        n++;
    }
    return n;
}

static cbm_symbol_t to_symbol(const row_t *row) {
    return (cbm_symbol_t){.name = row->name,
                          .name_len = (uint32_t)strlen(row->name),
                          .qualifier = row->scope,
                          .qualifier_len = row->scope ? (uint32_t)strlen(row->scope) : 0,
                          .parent = -1,
                          .line = row->line,
                          .end_line = row->line + row->lines - 1,
                          .flags = row->symbol_flags,
                          .kind = row->kind};
}

static cbm_listed_file_t listed(const row_t *rows, uint32_t count) {
    return (cbm_listed_file_t){rows[0].path, 1000 + count, 5000 + rows[0].line, rows[0].flags, .changed = 7000};
}

static bool add_rows(cbm_name_builder_t *b, int shard, const row_t *rows, uint32_t count) {
    cbm_symbol_t symbols[MAX_FILE_ROWS];
    for (uint32_t i = 0; i < count; i++) {
        symbols[i] = to_symbol(&rows[i]);
    }
    cbm_listed_file_t file = listed(rows, count);
    return cbm_name_builder_add(b, shard, &file, &cpp, symbols, count, NULL);
}

/* `step` changes which shard gets which file. */
static bool write_rows(const char *path, const row_t *rows, uint32_t count, int shards, int step) {
    cbm_name_builder_t *b = cbm_name_builder_new(shards, "K:/UE6");
    bool done = b != NULL;
    int file = 0;
    for (uint32_t i = 0, n; done && i < count; i += n, file++) {
        n = file_rows(rows + i, count - i);
        done = add_rows(b, file * step % shards, rows + i, n);
    }
    done = done && cbm_name_builder_finish(b, path);
    cbm_name_builder_free(b);
    return done;
}

static char test_dir[MAX_PATH];
static char index_path[MAX_PATH + 16];

static bool make_dir(void) {
    char *dir = th_mktempdir("names");
    if (!dir) {
        return false;
    }
    snprintf(test_dir, sizeof(test_dir), "%s", dir);
    snprintf(index_path, sizeof(index_path), "%s/ue.names", dir);
    return true;
}

static cbm_name_index_t *open_unreal(void) {
    return make_dir() && write_rows(index_path, unreal, UNREAL_ROWS, 3, 1) ? cbm_name_index_open(index_path) : NULL;
}

static cbm_name_result_t find(const cbm_name_index_t *ix, const char *text) {
    cbm_name_query_t query = {.text = text, .third_party_last = true, .limit = 20};
    cbm_name_result_t result;
    if (!cbm_name_index_search(ix, &query, &result)) {
        result.count = -1;
    }
    return result;
}

/* "Scope::Name" of hit n. */
static const char *hit(const cbm_name_result_t *r, int n) {
    static char text[512];
    if (n >= r->count) {
        return "(none)";
    }
    snprintf(text, sizeof(text), "%s%s%s", r->hits[n].scope, *r->hits[n].scope ? "::" : "", r->hits[n].name);
    return text;
}

/* ---- matching ---- */

static uint8_t match(const char *text, const char *name, bool slow) {
    char padded[512] = {0};
    snprintf(padded, sizeof(padded), "%s", name);
    cbm_name_pattern_t p;
    if (!cbm_name_pattern_init(&p, text, strlen(text))) {
        return CBM_NM_NONE;
    }
    uint32_t len = (uint32_t)strlen(name);
    uint8_t penalty = slow ? cbm_name_match_slow(&p, padded, len) : cbm_name_match(&p, padded, len);
    if (penalty != CBM_NM_NONE && (p.letters & ~cbm_name_letters(name, len))) {
        penalty = CBM_NM_NONE - 1; /* the letters would have rejected a match */
    }
    cbm_name_pattern_free(&p);
    return penalty;
}

#define CYR_K "\xD0\x9A"

TEST(name_match_kinds) {
    static const struct {
        const char *text, *name;
        uint8_t from, to;
    } cases[] = {
        {"TArray", "TArray", CBM_NM_EXACT_CASE, CBM_NM_EXACT_CASE},
        {"tarray", "TArray", CBM_NM_EXACT, CBM_NM_EXACT},
        {"array", "TArray", CBM_NM_EXACT_NO_PREFIX, CBM_NM_EXACT_NO_PREFIX},
        {"islocked", "bIsLocked", CBM_NM_EXACT_NO_PREFIX, CBM_NM_EXACT_NO_PREFIX},
        {"ext", "TEXT", CBM_NM_INSIDE, CBM_NM_INSIDE}, /* a macro has no prefix letter */
        {"getw", "GetWorld", CBM_NM_PREFIX + CBM_NM_PARTIAL_WORD, CBM_NM_PREFIX + CBM_NM_PARTIAL_WORD},
        {"taskgraph", "FTaskGraphInterface", CBM_NM_PREFIX, CBM_NM_PREFIX},
        {"declare", "DECLARE_DELEGATE", CBM_NM_PREFIX, CBM_NM_PREFIX},
        {"world", "GetWorld", CBM_NM_WORD, CBM_NM_WORD},
        {"controller", "UAIController", CBM_NM_WORD, CBM_NM_WORD},
        {"delegate", "DECLARE_DELEGATE", CBM_NM_WORD, CBM_NM_WORD},
        {"gw", "GetWorld", CBM_NM_ALL_INITIALS, CBM_NM_ALL_INITIALS},
        {"tgi", "FTaskGraphInterface", CBM_NM_ALL_INITIALS, CBM_NM_ALL_INITIALS},
        {"ftgi", "FTaskGraphInterface", CBM_NM_ALL_INITIALS, CBM_NM_ALL_INITIALS},
        {"ddmd", "DECLARE_DYNAMIC_MULTICAST_DELEGATE", CBM_NM_ALL_INITIALS, CBM_NM_ALL_INITIALS},
        {"gworld", "GetWorldSettings", CBM_NM_INITIALS, CBM_NM_INSIDE - 1},
        {"rray", "TArray", CBM_NM_INSIDE, CBM_NM_INSIDE},
        {"gtwrld", "GetWorld", CBM_NM_ABBREVIATION, CBM_NM_NONE - 2},
        {"primcomp", "UPrimitiveComponent", CBM_NM_INITIALS, CBM_NM_INSIDE - 1},
        {"tick", "StaticCheckKey", CBM_NM_NONE, CBM_NM_NONE}, /* would need places inside of other words */
        {"etwrld", "GetWorld", CBM_NM_NONE, CBM_NM_NONE},
        {"worldx", "GetWorld", CBM_NM_NONE, CBM_NM_NONE},
        {"tarrayy", "TArray", CBM_NM_NONE, CBM_NM_NONE},
        {"gtwrld", "FGetWorld", CBM_NM_ABBREVIATION + 5, CBM_NM_ABBREVIATION + 5}, /* one more than GetWorld */
        {"gtwrld", "GetWorld", CBM_NM_ABBREVIATION + 4, CBM_NM_ABBREVIATION + 4},
        {CYR_K "ирил", CYR_K "ириллица", CBM_NM_PREFIX + CBM_NM_PARTIAL_WORD, CBM_NM_PREFIX + CBM_NM_PARTIAL_WORD},
        {"кирил", CYR_K "ириллица", CBM_NM_PREFIX + CBM_NM_PARTIAL_WORD, CBM_NM_PREFIX + CBM_NM_PARTIAL_WORD},
        {"кириллица", CYR_K "ириллица", CBM_NM_EXACT, CBM_NM_EXACT},
        {CYR_K "ириллица", CYR_K "ириллица", CBM_NM_EXACT_CASE, CBM_NM_EXACT_CASE},
        {"ёжсюртук", "FЁжСюртук", CBM_NM_INSIDE, CBM_NM_INSIDE},
        {"ЇЖАК", "їжак", CBM_NM_EXACT, CBM_NM_EXACT},
        {"größe", "GRÖßE", CBM_NM_EXACT, CBM_NM_EXACT},
        {"×", "÷", CBM_NM_NONE, CBM_NM_NONE}, /* 0xC397 and 0xC3B7 are no letters */
        {"кирил", "Kirill", CBM_NM_NONE, CBM_NM_NONE},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        for (int slow = 0; slow < 2; slow++) {
            uint8_t penalty = match(cases[i].text, cases[i].name, slow);
            if (penalty < cases[i].from || penalty > cases[i].to) {
                printf("%s in %s (%s): %d ", cases[i].text, cases[i].name, slow ? "slow" : "fast", penalty);
                FAIL("unexpected penalty");
            }
        }
    }
    PASS();
}

static uint32_t next_random(uint32_t *state) {
    *state = *state * 1664525u + 1013904223u;
    return *state >> 16;
}

/* Few different letters, so that most pairs match in several ways. */
static void random_text(uint32_t *state, char *text, uint32_t len, bool with_upper) {
    static const char letters[] = "abaabbFABAB_7F";
    static const char *const wide[] = {"а", "А", "р", "Р", "é", "É"};
    bool any_wide = next_random(state) % 8 == 0;
    for (uint32_t i = 0; i < len; i++) {
        if (any_wide && i + 2 <= len && next_random(state) % 3 == 0) {
            memcpy(text + i++, wide[next_random(state) % 6], 2);
        } else {
            text[i] = letters[next_random(state) % (with_upper ? 14 : 6)];
        }
    }
    text[len] = 0;
}

TEST(name_match_fast_equals_slow) {
    uint32_t state = 1;
    for (int i = 0; i < 400000; i++) {
        char name[65];
        char text[65];
        random_text(&state, name, 1 + next_random(&state) % (i % 8 ? 12 : 64), true);
        random_text(&state, text, 1 + next_random(&state) % (i % 16 ? 5 : 64), next_random(&state) & 1);
        uint8_t fast = match(text, name, false);
        uint8_t slow = match(text, name, true);
        if (fast != slow) {
            printf("'%s' in '%s': fast %d, slow %d ", text, name, fast, slow);
            FAIL("the two matchers differ");
        }
    }
    PASS();
}

/* ---- ranking ---- */

TEST(name_index_finds_what_an_agent_types) {
    static const struct {
        const char *text, *first;
    } cases[] = {
        {"TaskGr", "FTaskGraphInterface"},
        {"taskgr", "FTaskGraphInterface"},
        {"tgi", "FTaskGraphInterface"},
        {"ftgi", "FTaskGraphInterface"},
        {"task graph interface", "FTaskGraphInterface"},
        {"graph task", "FTaskGraphInterface"},
        {"FTaskGraph::Wait", "FTaskGraphInterface::WaitUntilTaskCompletes"},
        {"FTaskGraphInterface.IsRunning", "FTaskGraphInterface::IsRunning"},
        {"gtwrld", "AActor::GetWorld"}, /* engine before plugin */
        {"gw", "GWorld"},               /* then AActor::GetWorld, see below */
        {"getw", "AActor::GetWorld"},
        {"getworld", "AActor::GetWorld"},
        {"world", "UWorld"}, /* not the field World */
        {"UWorld", "UWorld"},
        {"World->GetWorldSettings()", "UWorld::GetWorldSettings"},
        {"tick", "AActor::Tick"},
        {"UWorld::Tick", "UWorld::Tick"},
        {"UWorld.Tick", "UWorld::Tick"},
        {"world tick", "UWorld::Tick"},
        {"UWorld::Tick(ELevelTick TickType, float DeltaSeconds)", "UWorld::Tick"},
        {"SpawnActor", "UWorld::SpawnActor"},
        {"actor", "AActor"}, /* not boost */
        {"TArray", "TArray"},
        {"array", "TArray"},
        {"TArray<FName>::Add", "TArray::Add"},
        {"arrayview", "TArrayView"},
        {"UPrimitiveComponent", "UPrimitiveComponent"},
        {"UPrimitiveComponent*", "UPrimitiveComponent"},
        {"primitive component", "UPrimitiveComponent"},
        {"primcomp", "UPrimitiveComponent"},
        {"static mesh component", "UStaticMeshComponent"},
        {"smc", "UStaticMeshComponent"},
        {"charmovecomp", "UCharacterMovementComponent"},
        {"UE_LOG", "UE_LOG"},
        {"uelog", "UE_LOG"},
        {"ddmd", "DECLARE_DYNAMIC_MULTICAST_DELEGATE"},
        {"declare delegate", "DECLARE_DELEGATE"},
        {"DELEGATE_OneParam", "DECLARE_MULTICAST_DELEGATE_OneParam"},
        {"FMath::Lerp", "FMath::Lerp"},
        {"selectable", "UPrimitiveComponent::bSelectable"},
        {"net stat", "UE::Net::Private::ServerStat"},
        {"UE::Net::ServerStat", "UE::Net::Private::ServerStat"},
        {"*lerp*", "FMath::Lerp"},
    };
    cbm_name_index_t *ix = open_unreal();
    ASSERT_NOT_NULL(ix);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        cbm_name_result_t r = find(ix, cases[i].text);
        if (strcmp(hit(&r, 0), cases[i].first) != 0) {
            printf("\"%s\": %s ", cases[i].text, hit(&r, 0));
            FAIL("another hit is first");
        }
        ASSERT_GTE(r.total, 1);
        cbm_name_result_free(&r);
    }
    cbm_name_index_close(ix);
    th_cleanup(test_dir);
    PASS();
}

TEST(name_index_orders_equal_names) {
    cbm_name_index_t *ix = open_unreal();
    ASSERT_NOT_NULL(ix);
    cbm_name_result_t r = find(ix, "TArray");
    ASSERT_EQ(r.total, 7);
    ASSERT_EQ(r.count, 7);
    ASSERT_STR_EQ(r.hits[0].path, ARRAY); /* the large class before the stand-in */
    ASSERT_EQ(r.hits[0].line, 752);
    ASSERT_EQ(r.hits[0].end_line, 752 + 2800 - 1);
    ASSERT_STR_EQ(r.hits[0].lang, "c++");
    ASSERT_EQ(r.hits[0].kind, CBM_SYM_CLASS);
    ASSERT_EQ(r.hits[1].line, 18);
    ASSERT_EQ(r.hits[2].line, 800); /* two overloads, then other names, then the rest of the overloads */
    ASSERT_EQ(r.hits[3].line, 810);
    ASSERT_STR_EQ(r.hits[4].name, "TArrayView");
    ASSERT_EQ(r.hits[5].line, 820);
    ASSERT_TRUE(r.hits[0].score > r.hits[4].score);
    cbm_name_result_free(&r);

    r = find(ix, "SpawnActor");
    ASSERT_EQ(r.count, 2);
    ASSERT_EQ(r.hits[0].line, 495); /* definition before declaration */
    cbm_name_result_free(&r);

    r = find(ix, "gw");
    ASSERT_STR_EQ(hit(&r, 1), "AActor::GetWorld");
    cbm_name_result_free(&r);
    cbm_name_index_close(ix);
    th_cleanup(test_dir);
    PASS();
}

/* ---- names that many places have ---- */

enum { MIRROR = DEF | CBM_SYMF_MIRROR, MACRO = DEF | CBM_SYMF_VIA_MACRO, PROJECT = CBM_FILEF_PROJECT };

#define MIRRORS "Engine/Source/Runtime/CoreUObject/Public/UObject/NoExportTypes.h"
#define MATH_FORWARD CORE "Math/MathFwd.h"
#define SPATIAL CORE "Math/StaticSpatialIndex.h"
#define PROCESS(platform) CORE platform "/" platform "PlatformProcess.h"
#define TRACE ENGINE "Private/ObjectTrace.cpp"
#define OBJECTS "Engine/Source/Runtime/CoreUObject/Private/UObject/UObjectGlobals.cpp"
#define OBJECTS_H "Engine/Source/Runtime/CoreUObject/Public/UObject/UObjectGlobals.h"
#define INSIGHTS "Engine/Source/Developer/TraceInsights/Private/TaskGraphProfilerManager.h"
#define SHARED "Engine/Extras/TextureShare/Source/Containers.h"
#define GAME "Game/Source/Game/"

/* The shape of the engine around names that were ranked wrongly once. */
static const row_t crowded[] = {
    {SHARED, 0, NULL, "FVector2D", CBM_SYM_STRUCT, DEF, 101, 11},
    {SHARED, 0, NULL, "FMatrix", CBM_SYM_STRUCT, DEF, 116, 10},
    {SHARED, 0, NULL, "FString", CBM_SYM_STRUCT, DEF, 164, 126},
    {SHARED, 0, NULL, "int32", CBM_SYM_ALIAS, DEF, 20, 1},
    {MIRRORS, 0, NULL, "FVector", CBM_SYM_STRUCT, MIRROR, 637, 11},
    {MIRRORS, 0, "FVector", "X", CBM_SYM_FIELD, MIRROR, 640, 1},
    {MIRRORS, 0, NULL, "FVector2D", CBM_SYM_STRUCT, MIRROR, 746, 8},
    {MIRRORS, 0, NULL, "FPlane", CBM_SYM_STRUCT, MIRROR, 793, 5},
    {MIRRORS, 0, NULL, "FMatrix", CBM_SYM_STRUCT, MIRROR, 1826, 15},
    {MIRRORS, 0, NULL, "FBox", CBM_SYM_STRUCT, MIRROR, 1619, 11},
    {MIRRORS, 0, NULL, "FTransform", CBM_SYM_STRUCT, MIRROR, 2176, 14},
    {MIRRORS, 0, NULL, "FOnlyMirrored", CBM_SYM_STRUCT, MIRROR, 3000, 14},
    {SPATIAL, 0, "FStaticSpatialIndex::FProfile2D", "FVector", CBM_SYM_ALIAS, DEF, 18, 1},
    {SPATIAL, 0, "FStaticSpatialIndex::FProfile2D", "FBox", CBM_SYM_ALIAS, DEF, 20, 1},
    {CORE "Math/Vector.isph", 0, NULL, "FVector", CBM_SYM_STRUCT, DEF, 52, 5},
    {CORE "Math/Vector.isph", 0, NULL, "VectorNormalizeKernel", CBM_SYM_FUNCTION, DEF, 90, 5},
    {MATH_FORWARD, 0, NULL, "FVector", CBM_SYM_ALIAS, DEF, 48, 1},
    {MATH_FORWARD, 0, NULL, "FVector2D", CBM_SYM_ALIAS, DEF, 49, 1},
    {MATH_FORWARD, 0, NULL, "FMatrix", CBM_SYM_ALIAS, DEF, 52, 1},
    {MATH_FORWARD, 0, NULL, "FPlane", CBM_SYM_ALIAS, DEF, 53, 1},
    {MATH_FORWARD, 0, NULL, "FTransform", CBM_SYM_ALIAS, DEF, 54, 1},
    {MATH_FORWARD, 0, NULL, "FBox", CBM_SYM_ALIAS, DEF, 56, 1},
    {MATH_FORWARD, 0, NULL, "FVector2d", CBM_SYM_ALIAS, DEF, 63, 1},
    {ENGINE "../Experimental/ChaosCore/Public/Chaos/Transform.h", 0, NULL, "FTransform", CBM_SYM_ALIAS, DEF, 108, 1},
    {ENGINE "Private/Annotations.h", 0, "SceneData::Annotation", "FTransform", CBM_SYM_ALIAS, DEF, 46, 1},
    {ENGINE "Private/ShaderValue.cpp", 0, "UE::Shader::Private", "Cast", CBM_SYM_FUNCTION, DEF, 343, 30},
    {"Engine/Source/Runtime/CoreUObject/Public/Templates/Casts.h", 0, NULL, "Cast", CBM_SYM_FUNCTION, DEF, 89, 79},
    {ENGINE "Public/Collection.h", 0, "FManagedCollection", "Cast", CBM_SYM_METHOD, DEF, 127, 1},
    {"Engine/Plugins/Slow/Private/Graph.cpp", PLUGIN, NULL, "Cast", CBM_SYM_FUNCTION, DEF, 10, 9},
    {"Engine/Plugins/Media/Public/Planes.h", PLUGIN, "FPlaneDesc", "FPlane", CBM_SYM_STRUCT, DEF, 13, 43},
    {GAME "Private/TestScene.h", PROJECT, "SwcTest", "FBox", CBM_SYM_STRUCT, DEF, 48, 37},
    {GAME "Public/GameWeapon.h", PROJECT, NULL, "UGameWeapon", CBM_SYM_CLASS, DEF, 30, 60},
    {GAME "Private/GameWeapon.cpp", PROJECT, "UGameWeapon", "Fire", CBM_SYM_METHOD, DEF, 80, 25},
    {"Engine/Plugins/Shooter/Public/Weapon.h", PLUGIN, "UShooterWeapon", "Fire", CBM_SYM_METHOD, DEF, 60, 5},
    {ENGINE "HttpClient/Private/LaneTrace.cpp", 0, NULL, "FCriticalSection", CBM_SYM_STRUCT, DEF, 22, 6},
    {CORE "HAL/CriticalSection.h", 0, NULL, "FCriticalSection", CBM_SYM_ALIAS, DEF, 53, 1},
    {CORE "Containers/UnrealString.h", 0, NULL, "FString", CBM_SYM_CLASS, MACRO, 13, 1},
    {CORE "Android/AndroidJavaEnv.h", 0, "UE::Jni::Java::Lang", "FString", CBM_SYM_ALIAS, DEF, 153, 1},
    {PROCESS("Android"), 0, NULL, "FPlatformProcess", CBM_SYM_ALIAS, DEF, 60, 1},
    {PROCESS("Android"), 0, "FAndroidPlatformProcess", "Sleep", CBM_SYM_METHOD, DEF, 30, 9},
    {PROCESS("IOS"), 0, NULL, "FPlatformProcess", CBM_SYM_ALIAS, DEF, 63, 1},
    {PROCESS("Linux"), 0, NULL, "FPlatformProcess", CBM_SYM_ALIAS, DEF, 22, 1},
    {PROCESS("Mac"), 0, NULL, "FPlatformProcess", CBM_SYM_ALIAS, DEF, 271, 1},
    {PROCESS("Mac"), 0, NULL, "FMacPlatformProcess", CBM_SYM_STRUCT, DEF, 137, 130},
    {PROCESS("Windows"), 0, NULL, "FPlatformProcess", CBM_SYM_ALIAS, DEF, 307, 1},
    {PROCESS("Windows"), 0, NULL, "FWindowsPlatformProcess", CBM_SYM_STRUCT, DEF, 77, 220},
    {PROCESS("Windows"), 0, "FWindowsPlatformProcess", "Sleep", CBM_SYM_METHOD, 0, 200, 1},
    {TRACE, 0, NULL, "World", CBM_SYM_STRUCT, MACRO, 82, 7},
    {TRACE, 0, NULL, "Actor", CBM_SYM_STRUCT, MACRO, 92, 7},
    {ENGINE "Classes/Engine/Engine.h", 0, "FWorldContext", "World", CBM_SYM_METHOD, DEF, 482, 4},
    {WORLD, 0, NULL, "UWorld", CBM_SYM_CLASS, DEF, 862, 3573},
    {ENGINE "Private/World.cpp", 0, "UWorld", "GetWorld", CBM_SYM_METHOD, DEF, 1982, 7},
    {ENGINE "Private/Net/Analytics.h", 0, NULL, "FGetWorld", CBM_SYM_ALIAS, DEF, 16, 1},
    {ENGINE "Private/Sound.cpp", 0, "FActiveSound", "GetWorldID", CBM_SYM_METHOD, DEF, 348, 1},
    {ENGINE "Private/Helper.cpp", 0, NULL, "GetWorld", CBM_SYM_FUNCTION, DEF | CBM_SYMF_STATIC, 5, 1},
    {ACTOR, 0, NULL, "AActor", CBM_SYM_CLASS, DEF, 285, 4000},
    {TASKS, 0, NULL, "FTaskGraphInterface", CBM_SYM_CLASS, DEF, 158, 190},
    {TASKS, 0, NULL, "TASKGRAPH_SCOPE", CBM_SYM_MACRO, DEF, 20, 1},
    {INSIGHTS, 0, "UE::Insights", "FTaskGraphRelation", CBM_SYM_CLASS, DEF, 14, 38},
    {INSIGHTS, 0, "UE::Insights", "FTaskGraphTabs", CBM_SYM_STRUCT, DEF, 60, 5},
    {ENGINE "Private/DataflowTaskGraph.h", 0, "UE::Dataflow", "FTaskGraph", CBM_SYM_STRUCT, DEF, 27, 50},
    {OBJECTS, 0, NULL, "LoadObject", CBM_SYM_STRUCT, MACRO, 1452, 3},
    {OBJECTS, 0, NULL, "StaticLoadObject", CBM_SYM_FUNCTION, DEF, 1500, 40},
    {OBJECTS_H, 0, NULL, "StaticLoadObject", CBM_SYM_FUNCTION, 0, 900, 1},
    {OBJECTS_H, 0, NULL, "LoadObject", CBM_SYM_FUNCTION, DEF, 2258, 4},
    {"Engine/Plugins/Mutable/Internal/LoadUtils.h", PLUGIN, "Mutable", "LoadObject", CBM_SYM_FUNCTION, DEF, 26, 7},
    {"Engine/Plugins/Mutable/Private/Loader.h", PLUGIN, "FLoader", "StaticLoadObject", CBM_SYM_METHOD, DEF, 6, 7},
    {CORE "HAL/Platform.h", 0, NULL, "int32", CBM_SYM_ALIAS, DEF, 1208, 1},
    {CORE "HAL/Platform.h", 0, NULL, "TEXT", CBM_SYM_MACRO, DEF, 1350, 1},
    {CORE "GenericPlatform/GenericPlatform.h", 0, "FGenericTypes", "int32", CBM_SYM_ALIAS, DEF, 57, 1},
    {CORE "Internationalization/Text.h", 0, NULL, "FText", CBM_SYM_CLASS, DEF, 406, 560},
    {CORE "Internationalization/TextTests/TextTest.cpp", 0, NULL, "Text", CBM_SYM_TEST, MACRO, 7, 1},
    {CORE "HAL/Event.h", 0, NULL, "FEvent", CBM_SYM_CLASS, DEF, 21, 107},
    {"Engine/Source/Runtime/RHI/Public/GPUProfiler.h", 0, "UE::RHI", "FEvent", CBM_SYM_STRUCT, DEF, 83, 218},
    {"Engine/Source/Programs/Tracer/Foundation.h", 0, NULL, "FEvent", CBM_SYM_STRUCT, DEF, 8, 900},
    {"Engine/Source/ThirdParty/Box/box.h", THIRD, NULL, "FBox", CBM_SYM_CLASS, DEF, 5, 900},
};
enum { CROWDED_ROWS = sizeof(crowded) / sizeof(crowded[0]), FANS = 200 };

/* The rows above and files that declare UWorld, AActor and FText forward. */
static cbm_name_index_t *open_crowded(void) {
    static char paths[FANS][48];
    static row_t rows[CROWDED_ROWS + 3 * FANS];
    memcpy(rows, crowded, sizeof(crowded));
    for (int i = 0; i < FANS; i++) {
        static const char *const types[3] = {"UWorld", "AActor", "FText"};
        snprintf(paths[i], sizeof(paths[i]), ENGINE "Public/F%03d.h", i);
        for (int k = 0; k < 3; k++) {
            rows[CROWDED_ROWS + 3 * i + k] = (row_t){paths[i], 0, NULL, types[k], CBM_SYM_CLASS, FWD, 5 + k, 1};
        }
    }
    return make_dir() && write_rows(index_path, rows, CROWDED_ROWS + 3 * FANS, 5, 2) ? cbm_name_index_open(index_path)
                                                                                     : NULL;
}

TEST(name_index_finds_the_real_thing_among_equal_names) {
    static const struct {
        const char *text, *first, *path;
        uint32_t line;
    } cases[] = {
        {"FVector", "FVector", MATH_FORWARD, 48},
        {"fvector", "FVector", MATH_FORWARD, 48},
        {"vector", "FVector", MATH_FORWARD, 48},
        {"normalizekernel", "VectorNormalizeKernel", CORE "Math/Vector.isph", 90},
        {"FVector2D", "FVector2D", MATH_FORWARD, 49},
        {"FVector2d", "FVector2d", MATH_FORWARD, 63},
        {"FMatrix", "FMatrix", MATH_FORWARD, 52},
        {"matrix", "FMatrix", MATH_FORWARD, 52},
        {"FPlane", "FPlane", MATH_FORWARD, 53},
        {"plane", "FPlane", MATH_FORWARD, 53},
        {"FTransform", "FTransform", MATH_FORWARD, 54},
        {"transform", "FTransform", MATH_FORWARD, 54},
        {"FBox", "FBox", MATH_FORWARD, 56},
        {"box", "FBox", MATH_FORWARD, 56},
        {"SwcTest::FBox", "SwcTest::FBox", GAME "Private/TestScene.h", 48},
        {"FPlaneDesc::FPlane", "FPlaneDesc::FPlane", "Engine/Plugins/Media/Public/Planes.h", 13},
        {"FOnlyMirrored", "FOnlyMirrored", MIRRORS, 3000},
        {"onlymir", "FOnlyMirrored", MIRRORS, 3000},
        {"FCriticalSection", "FCriticalSection", CORE "HAL/CriticalSection.h", 53},
        {"critsec", "FCriticalSection", CORE "HAL/CriticalSection.h", 53},
        {"Cast", "Cast", "Engine/Source/Runtime/CoreUObject/Public/Templates/Casts.h", 89},
        {"cast", "Cast", "Engine/Source/Runtime/CoreUObject/Public/Templates/Casts.h", 89},
        {"Shader::Cast", "UE::Shader::Private::Cast", ENGINE "Private/ShaderValue.cpp", 343},
        {"FPlatformProcess", "FPlatformProcess", PROCESS("Windows"), 307},
        {"platformprocess", "FPlatformProcess", PROCESS("Windows"), 307},
        {"PlatformProcess::Sleep", "FWindowsPlatformProcess::Sleep", PROCESS("Windows"), 200},
        {"sleep", "FWindowsPlatformProcess::Sleep", PROCESS("Windows"), 200},
        {"FMacPlatformProcess", "FMacPlatformProcess", PROCESS("Mac"), 137},
        {"UWorld", "UWorld", WORLD, 862},
        {"world", "UWorld", WORLD, 862},
        {"World", "UWorld", WORLD, 862},
        {"actor", "AActor", ACTOR, 285},
        {"Actor", "AActor", ACTOR, 285},
        {"FWorldContext::World", "FWorldContext::World", ENGINE "Classes/Engine/Engine.h", 482},
        {"gtwrld", "UWorld::GetWorld", ENGINE "Private/World.cpp", 1982},
        {"GetWorld", "UWorld::GetWorld", ENGINE "Private/World.cpp", 1982},
        {"FGetWorld", "FGetWorld", ENGINE "Private/Net/Analytics.h", 16},
        {"task graph int", "FTaskGraphInterface", TASKS, 158},
        {"FTaskGraph", "UE::Dataflow::FTaskGraph", ENGINE "Private/DataflowTaskGraph.h", 27},
        {"FTaskGraphTabs", "UE::Insights::FTaskGraphTabs", INSIGHTS, 60},
        {"LoadObject", "LoadObject", OBJECTS_H, 2258},
        {"StaticLoadObject", "StaticLoadObject", OBJECTS, 1500},
        {"staticload", "StaticLoadObject", OBJECTS, 1500},
        {"int32", "int32", CORE "HAL/Platform.h", 1208},
        {"TEXT", "TEXT", CORE "HAL/Platform.h", 1350},
        {"text", "FText", CORE "Internationalization/Text.h", 406},
        {"Text", "FText", CORE "Internationalization/Text.h", 406},
        {"FString", "FString", CORE "Containers/UnrealString.h", 13},
        {"string", "FString", CORE "Containers/UnrealString.h", 13},
        {"FEvent", "FEvent", CORE "HAL/Event.h", 21},
        {"RHI::FEvent", "UE::RHI::FEvent", "Engine/Source/Runtime/RHI/Public/GPUProfiler.h", 83},
        {"Fire", "UGameWeapon::Fire", GAME "Private/GameWeapon.cpp", 80},
        {"weapon", "UGameWeapon", GAME "Public/GameWeapon.h", 30},
    };
    cbm_name_index_t *ix = open_crowded();
    ASSERT_NOT_NULL(ix);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        cbm_name_result_t r = find(ix, cases[i].text);
        if (r.count < 1 || strcmp(hit(&r, 0), cases[i].first) != 0 || strcmp(r.hits[0].path, cases[i].path) != 0 ||
            r.hits[0].line != cases[i].line) {
            printf("\"%s\": %s %s:%u ", cases[i].text, hit(&r, 0), r.count ? r.hits[0].path : "",
                   r.count ? r.hits[0].line : 0);
            FAIL("another hit is first");
        }
        cbm_name_result_free(&r);
    }
    /* The mirror is behind everything of the same name, third-party code included, and before all constructors. */
    cbm_name_result_t r = find(ix, "TaskGr"); /* the classes of the profiler are behind */
    ASSERT_STR_EQ(r.hits[0].name, "TASKGRAPH_SCOPE");
    ASSERT_STR_EQ(r.hits[1].name, "FTaskGraphInterface");
    cbm_name_result_free(&r);
    r = find(ix, "FBox");
    ASSERT_EQ(r.count, 5);
    ASSERT_STR_EQ(r.hits[1].path, SPATIAL);
    ASSERT_STR_EQ(r.hits[3].path, "Engine/Source/ThirdParty/Box/box.h");
    ASSERT_STR_EQ(r.hits[4].path, MIRRORS);
    cbm_name_result_free(&r);
    cbm_name_index_close(ix);
    th_cleanup(test_dir);
    PASS();
}

/* The marks of a file that was not scanned again are those of the new listing. */
TEST(name_index_takes_marks_from_the_listing) {
    static const row_t rows[] = {{"A/a.h", 0, "FOne", "Run", CBM_SYM_METHOD, DEF, 1, 1},
                                 {"B/b.h", 0, "FTwo", "Run", CBM_SYM_METHOD, DEF, 1, 1}};
    static const char *const first[] = {"FOne", "FTwo", "FTwo", "FOne"};
    ASSERT_TRUE(make_dir());
    ASSERT_TRUE(write_rows(index_path, rows, 2, 1, 1));
    for (int step = 0; step < 4; step++) { /* as before; A is a plugin; the project is in B; nothing again */
        cbm_name_index_t *old = cbm_name_index_open(index_path);
        cbm_name_builder_t *b = cbm_name_builder_new(1, "K:/UE6");
        for (int i = 0; i < 2; i++) {
            cbm_listed_file_t file = listed(&rows[i], 1);
            file.flags = step == 1 && i == 0 ? CBM_FILEF_PLUGIN : 0;
            ASSERT_TRUE(cbm_name_builder_reuse(b, 0, old, &file));
        }
        ASSERT_TRUE(cbm_name_builder_set_project(b, step == 2 ? "B" : NULL));
        ASSERT_EQ(cbm_name_builder_is_same(b, old), step == 0);
        ASSERT_TRUE(cbm_name_builder_finish(b, index_path));
        cbm_name_builder_free(b);
        cbm_name_index_close(old);
        cbm_name_index_t *ix = cbm_name_index_open(index_path);
        cbm_name_result_t r = find(ix, "run");
        ASSERT_EQ(r.count, 2);
        ASSERT_STR_EQ(r.hits[0].scope, first[step]);
        cbm_name_result_free(&r);
        cbm_name_index_close(ix);
    }
    th_cleanup(test_dir);
    PASS();
}

/* How often a type is declared forward tells how central it is. */
TEST(name_index_puts_famous_types_first) {
    static char paths[20][16];
    static row_t rows[22];
    for (int i = 0; i < 20; i++) {
        snprintf(paths[i], sizeof(paths[i]), "c/%02d.h", i);
        rows[i] = (row_t){paths[i], 0, NULL, "UKnown", CBM_SYM_CLASS, FWD, 1, 1};
    }
    rows[20] = (row_t){"a.cpp", 0, "UObscure", "Run", CBM_SYM_METHOD, DEF, 1, 1};
    rows[21] = (row_t){"b.cpp", 0, "UKnown", "Run", CBM_SYM_METHOD, DEF, 1, 1};
    ASSERT_TRUE(make_dir());
    ASSERT_TRUE(write_rows(index_path, rows, 22, 2, 1));
    cbm_name_index_t *ix = cbm_name_index_open(index_path);
    ASSERT_NOT_NULL(ix);
    cbm_name_result_t r = find(ix, "run");
    ASSERT_EQ(r.count, 2);
    ASSERT_STR_EQ(r.hits[0].scope, "UKnown");
    cbm_name_result_free(&r);
    cbm_name_index_close(ix);
    th_cleanup(test_dir);
    PASS();
}

TEST(name_index_filters) {
    cbm_name_index_t *ix = open_unreal();
    ASSERT_NOT_NULL(ix);
    cbm_name_result_t r;
    cbm_name_query_t q = {.text = "UWorld", .limit = 10, .kinds = 1u << CBM_SYM_CLASS};
    ASSERT_TRUE(cbm_name_index_search(ix, &q, &r));
    ASSERT_EQ(r.total, 2); /* UWorld and UWorldProxy, no forward declaration */
    cbm_name_result_free(&r);
    q.include_forward = true;
    ASSERT_TRUE(cbm_name_index_search(ix, &q, &r));
    ASSERT_EQ(r.total, 3);
    ASSERT_EQ(r.hits[0].flags, DEF);
    cbm_name_result_free(&r);

    q = (cbm_name_query_t){.text = "tick", .limit = 10, .path_prefix = "K:\\UE6\\engine\\Plugins"};
    ASSERT_TRUE(cbm_name_index_search(ix, &q, &r));
    ASSERT_EQ(r.total, 1);
    ASSERT_STR_EQ(r.hits[0].scope, "FTestHelper");
    cbm_name_result_free(&r);
    q.path_prefix = ".";
    ASSERT_TRUE(cbm_name_index_search(ix, &q, &r));
    ASSERT_EQ(r.total, 3);
    cbm_name_result_free(&r);
    q.path_prefix = "Engine/Nowhere";
    ASSERT_TRUE(cbm_name_index_search(ix, &q, &r));
    ASSERT_EQ(r.total, 0);
    cbm_name_result_free(&r);

    q = (cbm_name_query_t){.text = "array", .limit = 1};
    ASSERT_TRUE(cbm_name_index_search(ix, &q, &r));
    ASSERT_STR_EQ(r.hits[0].name, "array"); /* third-party code is only behind when asked */
    ASSERT_EQ(r.count, 1);
    ASSERT_EQ(r.total, 8);
    cbm_name_result_free(&r);
    q.lang = "c#";
    ASSERT_TRUE(cbm_name_index_search(ix, &q, &r));
    ASSERT_EQ(r.total, 0);
    cbm_name_result_free(&r);
    cbm_name_index_close(ix);
    th_cleanup(test_dir);
    PASS();
}

TEST(name_index_odd_queries) {
    cbm_name_index_t *ix = open_unreal();
    ASSERT_NOT_NULL(ix);
    ASSERT_EQ(cbm_name_index_symbol_count(ix), UNREAL_ROWS);
    static const char *const everything[] = {"", "  ", "*", "::", NULL};
    for (int i = 0; everything[i]; i++) {
        cbm_name_result_t r = find(ix, everything[i]);
        ASSERT_EQ(r.total, UNREAL_ROWS - 2); /* without the forward declarations */
        ASSERT_EQ(r.count, 20);
        cbm_name_result_free(&r);
    }
    char *nonsense = malloc(100001);
    ASSERT_NOT_NULL(nonsense);
    memset(nonsense, 'x', 100000);
    nonsense[100000] = 0;
    const char *const nothing[] = {nonsense, "qzxvkj", "\xC3\xA9t\xC3\xA9", "a b c d e f g h i j k l m n o p q r s t",
                                   NULL};
    for (int i = 0; nothing[i]; i++) {
        cbm_name_result_t r = find(ix, nothing[i]);
        ASSERT_EQ(r.count, 0);
        ASSERT_EQ(r.total, 0);
        cbm_name_result_free(&r);
    }
    free(nonsense);
    static const char *const strange[] = {"(",     "<",   ">",         "()", "a::", "::a",
                                          "a:::b", "<<<", "operator<", "~",  "a->", NULL};
    for (int i = 0; strange[i]; i++) {
        cbm_name_result_t r = find(ix, strange[i]);
        ASSERT_GTE(r.count, 0);
        cbm_name_result_free(&r);
    }
    cbm_name_result_t r = find(ix, "UWorld::");
    ASSERT_EQ(r.total, 4); /* the members */
    cbm_name_result_free(&r);
    cbm_name_query_t q = {.text = "tick", .limit = -5};
    ASSERT_TRUE(cbm_name_index_search(ix, &q, &r));
    ASSERT_EQ(r.count, 0);
    ASSERT_EQ(r.total, 3);
    cbm_name_result_free(&r);
    cbm_name_index_close(ix);
    th_cleanup(test_dir);
    PASS();
}

TEST(name_index_keeps_one_name_from_filling_the_list) {
    static char paths[64][32];
    static row_t rows[65];
    for (int i = 0; i < 64; i++) {
        snprintf(paths[i], sizeof(paths[i]), "a/%02d.cpp", i);
        rows[i] = (row_t){paths[i], 0, NULL, "GetWorld", CBM_SYM_FUNCTION, DEF, 1, 1};
    }
    rows[64] = (row_t){"b.cpp", 0, NULL, "GetWorldTimerManager", CBM_SYM_FUNCTION, DEF, 1, 1};
    ASSERT_TRUE(make_dir());
    ASSERT_TRUE(write_rows(index_path, rows, 65, 2, 1));
    cbm_name_index_t *ix = cbm_name_index_open(index_path);
    ASSERT_NOT_NULL(ix);
    cbm_name_result_t r = find(ix, "getwor");
    ASSERT_EQ(r.total, 65);
    ASSERT_EQ(r.count, 20);
    ASSERT_STR_EQ(r.hits[2].path, "a/02.cpp");
    ASSERT_STR_EQ(r.hits[3].name, "GetWorldTimerManager");
    ASSERT_STR_EQ(r.hits[4].path, "a/03.cpp");
    cbm_name_result_free(&r);
    r = find(ix, "getworld"); /* asked for by its whole name: every place counts */
    ASSERT_STR_EQ(r.hits[19].name, "GetWorld");
    cbm_name_result_free(&r);
    cbm_name_index_close(ix);
    th_cleanup(test_dir);
    PASS();
}

/* ---- totals against a plain count, over generated names that need more than one block ---- */

enum { MANY = 30000, WORDS = 10 };

static void make_many(row_t *rows, char (*text)[3][48]) {
    static const char *const words[WORDS] = {"Get",  "Set",   "World", "Task", "Graph",
                                             "Tick", "Actor", "Mesh",  "_",    "Is"};
    uint32_t state = 7;
    for (int i = 0; i < MANY; i++) {
        const char *w[5];
        for (int k = 0; k < 5; k++) {
            w[k] = words[next_random(&state) % WORDS];
        }
        snprintf(text[i][0], 48, "dir%d/f%05d.h", i / 6000, i / 50);
        snprintf(text[i][1], 48, "%s%s%s%u", w[0], w[1], w[2], next_random(&state) % 40);
        snprintf(text[i][2], 48, "F%s%s", w[3], w[4]);
        rows[i] = (row_t){text[i][0], 0, text[i][2], text[i][1], 1 + i % 16, i % 3 ? DEF : 0, 1 + i % 50, 1};
    }
}

/* A shorter list is the start of a longer one, whatever the threads do. */
static bool is_stable(const cbm_name_index_t *ix) {
    cbm_name_query_t q = {.text = "ta", .limit = 200};
    cbm_name_result_t longer;
    cbm_name_result_t shorter;
    bool same = cbm_name_index_search(ix, &q, &longer);
    q.limit = 30;
    same = cbm_name_index_search(ix, &q, &shorter) && same && shorter.count == 30;
    for (int i = 0; same && i < 30; i++) {
        const cbm_name_hit_t *a = &shorter.hits[i];
        const cbm_name_hit_t *b = &longer.hits[i];
        same = strcmp(a->path, b->path) == 0 && strcmp(a->name, b->name) == 0 && a->line == b->line;
    }
    cbm_name_result_free(&longer);
    cbm_name_result_free(&shorter);
    return same;
}

TEST(name_index_totals_are_exact) {
    static const char *const queries[][3] = {{"gw", "gw", NULL},
                                             {"tick", "tick", NULL},
                                             {"t", "t", NULL},
                                             {"mesh3", "mesh3", NULL},
                                             {"gtgr", "gtgr", NULL},
                                             {"world_", "world_", NULL},
                                             {"actor::get", "get", "actor"},
                                             {"FTask::tk", "tk", "FTask"}};
    row_t *rows = calloc(MANY, sizeof(*rows));
    char (*text)[3][48] = calloc(MANY, sizeof(*text));
    ASSERT_TRUE(rows && text && make_dir());
    make_many(rows, text);
    ASSERT_TRUE(write_rows(index_path, rows, MANY, 8, 3));
    cbm_name_index_t *ix = cbm_name_index_open(index_path);
    ASSERT_NOT_NULL(ix);
    for (size_t i = 0; i < 2 * sizeof(queries) / sizeof(queries[0]); i++) {
        const char *const *query = queries[i / 2];
        bool filter = i & 1;
        uint32_t kinds = 1u << CBM_SYM_METHOD | 1u << CBM_SYM_FIELD;
        uint64_t expected = 0;
        for (int k = 0; k < MANY; k++) {
            bool wanted = !filter || ((kinds >> rows[k].kind & 1) && strncmp(rows[k].path, "dir2/", 5) == 0);
            expected += wanted && match(query[1], rows[k].name, true) != CBM_NM_NONE &&
                        (!query[2] || match(query[2], rows[k].scope, true) != CBM_NM_NONE);
        }
        cbm_name_query_t q = {.text = query[0], .limit = 50};
        q.kinds = filter ? kinds : 0;
        q.path_prefix = filter ? "dir2/" : NULL;
        cbm_name_result_t r;
        ASSERT_TRUE(cbm_name_index_search(ix, &q, &r));
        ASSERT_EQ(r.total, expected);
        ASSERT_EQ(r.count, expected < 50 ? expected : 50);
        cbm_name_result_free(&r);
    }
    for (int round = 0; round < 20; round++) {
        ASSERT_TRUE(is_stable(ix));
    }
    cbm_name_index_close(ix);
    free(rows);
    free(text);
    th_cleanup(test_dir);
    PASS();
}

/* ---- scopes ---- */

static cbm_symbol_t symbol(const char *name, const char *qualifier, int parent, uint8_t kind) {
    row_t row = {NULL, 0, qualifier, name, kind, DEF, 1, 1};
    cbm_symbol_t s = to_symbol(&row);
    s.parent = parent;
    return s;
}

static bool has_scope(const cbm_name_index_t *ix, const char *name, const char *scope) {
    cbm_name_result_t r = find(ix, name);
    bool same = r.count > 0 && strcmp(r.hits[0].name, name) == 0 && strcmp(r.hits[0].scope, scope) == 0;
    if (!same) {
        printf("%s: scope \"%s\" ", name, r.count > 0 ? r.hits[0].scope : "(none)");
    }
    cbm_name_result_free(&r);
    return same;
}

static bool write_scopes(void) {
    const cbm_symbol_t in_cpp[] = {
        symbol("UE::Tasks", NULL, -1, CBM_SYM_NAMESPACE),
        symbol("FTask", NULL, 0, CBM_SYM_CLASS),
        symbol("Launch", NULL, 1, CBM_SYM_METHOD),
        symbol("", NULL, 0, CBM_SYM_NAMESPACE),
        symbol("Hidden", NULL, 3, CBM_SYM_FUNCTION),
        symbol("Wait", "FTask", 0, CBM_SYM_METHOD),
        symbol("Add", "TMap< K, A::B<C> > :: Inner", -1, CBM_SYM_METHOD),
        symbol("Later", NULL, 8, CBM_SYM_METHOD), /* its parent comes behind it */
        symbol("Outer", NULL, -1, CBM_SYM_CLASS),
        symbol("LoopA", NULL, 10, CBM_SYM_CLASS),
        symbol("LoopB", NULL, 9, CBM_SYM_CLASS),
        symbol("Lost", NULL, 999, CBM_SYM_CLASS),
        symbol("Field", NULL, 13, CBM_SYM_FIELD),
        symbol("Part", "Whole", -1, CBM_SYM_STRUCT),
    };
    const cbm_symbol_t in_csharp[] = {symbol("Epic.Tools", NULL, -1, CBM_SYM_NAMESPACE),
                                      symbol("Builder", NULL, 0, CBM_SYM_CLASS),
                                      symbol("Run", NULL, 1, CBM_SYM_METHOD)};
    cbm_name_builder_t *b = cbm_name_builder_new(2, NULL);
    cbm_listed_file_t file = {.path = "a.cpp", .size = 1, .mtime = 1};
    bool done = cbm_name_builder_add(b, 0, &file, &cpp, in_cpp, sizeof(in_cpp) / sizeof(in_cpp[0]), NULL);
    file.path = "b.cs";
    done = done && cbm_name_builder_add(b, 1, &file, &csharp, in_csharp, 3, NULL);
    file.path = "empty.h";
    done = done && cbm_name_builder_add(b, 1, &file, &cpp, NULL, 0, NULL);
    done = done && !cbm_name_builder_add(b, 2, &file, &cpp, NULL, 0, NULL); /* no such shard */
    done = done && cbm_name_builder_finish(b, index_path);
    cbm_name_builder_free(b);
    return done;
}

TEST(name_index_scopes) {
    ASSERT_TRUE(make_dir());
    ASSERT_TRUE(write_scopes());
    cbm_name_index_t *ix = cbm_name_index_open(index_path);
    ASSERT_NOT_NULL(ix);
    ASSERT_EQ(cbm_name_index_file_count(ix), 3);
    ASSERT_EQ(cbm_name_index_symbol_count(ix), 16); /* all but the unnamed namespace */
    ASSERT_TRUE(has_scope(ix, "Tasks", "UE"));
    ASSERT_TRUE(has_scope(ix, "Launch", "UE::Tasks::FTask"));
    ASSERT_TRUE(has_scope(ix, "Hidden", "UE::Tasks"));
    ASSERT_TRUE(has_scope(ix, "Wait", "UE::Tasks::FTask"));
    ASSERT_TRUE(has_scope(ix, "Add", "TMap::Inner"));
    ASSERT_TRUE(has_scope(ix, "Later", "Outer"));
    ASSERT_TRUE(has_scope(ix, "Lost", ""));
    ASSERT_TRUE(has_scope(ix, "Field", "Whole::Part"));
    ASSERT_TRUE(has_scope(ix, "Run", "Epic.Tools.Builder"));
    cbm_name_result_t r = find(ix, "Epic.Run");
    ASSERT_EQ(r.total, 1);
    cbm_name_result_free(&r);
    cbm_name_index_close(ix);
    th_cleanup(test_dir);
    PASS();
}

/* ---- the file ---- */

static char *read_all(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    *size = (size_t)ftell(f);
    rewind(f);
    char *data = malloc(*size + 1);
    *size = data ? fread(data, 1, *size, f) : 0;
    fclose(f);
    return data;
}

static bool write_file(const char *path, const char *data, size_t size) {
    FILE *f = fopen(path, "wb");
    bool done = f && fwrite(data, 1, size, f) == size;
    return f && fclose(f) == 0 && done;
}

static bool same_files(const char *a, const char *b) {
    cbm_name_index_settle();
    size_t a_size = 0;
    size_t b_size = 0;
    char *a_data = read_all(a, &a_size);
    char *b_data = read_all(b, &b_size);
    bool same = a_data && b_data && a_size == b_size && memcmp(a_data, b_data, a_size) == 0;
    free(a_data);
    free(b_data);
    return same;
}

TEST(name_index_does_not_depend_on_the_shards) {
    char other[MAX_PATH + 16];
    ASSERT_TRUE(make_dir());
    snprintf(other, sizeof(other), "%s/other.names", test_dir);
    ASSERT_TRUE(write_rows(index_path, unreal, UNREAL_ROWS, 1, 1));
    ASSERT_TRUE(write_rows(other, unreal, UNREAL_ROWS, 7, 3));
    ASSERT_TRUE(same_files(index_path, other));
    th_cleanup(test_dir);
    PASS();
}

TEST(name_index_does_not_depend_on_the_order_of_languages) {
    char paths[2][MAX_PATH + 16];
    ASSERT_TRUE(make_dir());
    const cbm_symbol_t one = symbol("Name", NULL, -1, CBM_SYM_CLASS);
    const cbm_listed_file_t files[2] = {{.path = "a.h", .size = 1}, {.path = "b.cs", .size = 1}};
    for (int i = 0; i < 2; i++) {
        cbm_name_builder_t *b = cbm_name_builder_new(1, "");
        for (int k = 0; k < 2; k++) {
            int file = k ^ i;
            ASSERT_TRUE(cbm_name_builder_add(b, 0, &files[file], file ? &csharp : &cpp, &one, 1, NULL));
        }
        snprintf(paths[i], sizeof(paths[i]), "%s/%d.names", test_dir, i);
        ASSERT_TRUE(cbm_name_builder_finish(b, paths[i]));
        cbm_name_builder_free(b);
    }
    ASSERT_TRUE(same_files(paths[0], paths[1]));
    th_cleanup(test_dir);
    PASS();
}

TEST(name_index_reuses_unchanged_files) {
    char other[MAX_PATH + 16];
    cbm_name_index_t *old = open_unreal();
    ASSERT_NOT_NULL(old);
    snprintf(other, sizeof(other), "%s/other.names", test_dir);
    cbm_name_builder_t *b = cbm_name_builder_new(4, "K:/UE6");
    int file = 0;
    for (uint32_t i = 0, n; i < UNREAL_ROWS; i += n, file++) {
        n = file_rows(unreal + i, UNREAL_ROWS - i);
        const cbm_listed_file_t same = listed(unreal + i, n);
        cbm_listed_file_t other_size = same, other_time = same, other_change = same;
        other_size.size++;
        other_time.mtime++;
        other_change.changed++;
        ASSERT_TRUE(cbm_name_index_file_current(old, &same));
        ASSERT_FALSE(cbm_name_index_file_current(old, &other_size));
        ASSERT_FALSE(cbm_name_index_file_current(old, &other_time));
        ASSERT_FALSE(cbm_name_index_file_current(old, &other_change));
        ASSERT_TRUE(file % 5 ? cbm_name_builder_reuse(b, file % 4, old, &same) : add_rows(b, file % 4, unreal + i, n));
    }
    const cbm_listed_file_t unknown = {.path = "Engine/New.h", .size = 1, .mtime = 1};
    ASSERT_FALSE(cbm_name_builder_reuse(b, 0, old, &unknown));
    ASSERT_FALSE(cbm_name_index_file_current(old, &unknown));
    ASSERT_FALSE(cbm_name_builder_is_same(b, old)); /* some files were scanned again */
    ASSERT_TRUE(cbm_name_builder_finish(b, other));
    cbm_name_builder_free(b);
    cbm_name_index_close(old);
    ASSERT_TRUE(same_files(index_path, other));
    th_cleanup(test_dir);
    PASS();
}

TEST(name_index_empty) {
    ASSERT_TRUE(make_dir());
    ASSERT_NULL(cbm_name_index_open(index_path));
    ASSERT_NULL(cbm_name_index_open(NULL));
    cbm_name_builder_t *b = cbm_name_builder_new(2, "K:/UE6");
    ASSERT_TRUE(cbm_name_builder_finish(b, index_path));
    cbm_name_builder_free(b);
    cbm_name_index_t *ix = cbm_name_index_open(index_path);
    ASSERT_NOT_NULL(ix);
    ASSERT_EQ(cbm_name_index_symbol_count(ix), 0);
    static const char *const texts[] = {"", "tick", "a::b c", NULL};
    for (int i = 0; texts[i]; i++) {
        cbm_name_result_t r = find(ix, texts[i]);
        ASSERT_EQ(r.count, 0);
        ASSERT_EQ(r.total, 0);
        cbm_name_result_free(&r);
    }
    const cbm_listed_file_t unknown = {.path = "a", .size = 1, .mtime = 1};
    ASSERT_FALSE(cbm_name_index_file_current(ix, &unknown));
    cbm_name_index_close(ix);
    char nowhere[MAX_PATH + 32];
    snprintf(nowhere, sizeof(nowhere), "%s/no/such/folder/x.names", test_dir);
    b = cbm_name_builder_new(1, "");
    ASSERT_FALSE(cbm_name_builder_finish(b, nowhere));
    cbm_name_builder_free(b);
    ASSERT_NULL(cbm_name_builder_new(0, ""));
    th_cleanup(test_dir);
    PASS();
}

/* Whatever is in the file, opening refuses it or everything stays inside of it. */
static void use_damaged(const char *path) {
    static const char *const texts[] = {"", "tick", "world tick", "UWorld::Tick", "FTaskGraph::", NULL};
    cbm_name_index_t *ix = cbm_name_index_open(path);
    for (int i = 0; ix && texts[i]; i++) {
        cbm_name_query_t q = {.text = texts[i], .limit = 100, .include_forward = true, .lang = i % 2 ? "c++" : NULL};
        cbm_name_result_t r;
        if (cbm_name_index_search(ix, &q, &r)) {
            cbm_name_result_free(&r);
        }
    }
    cbm_name_builder_t *b = ix ? cbm_name_builder_new(1, "") : NULL;
    for (int i = 0; b && i < UNREAL_ROWS; i += 3) {
        const cbm_listed_file_t file = {.path = unreal[i].path};
        cbm_name_builder_reuse(b, 0, ix, &file);
    }
    cbm_name_builder_free(b);
    cbm_name_index_close(ix);
}

enum { SETTLED_AT = offsetof(ni_header_t, settled) };

/* What the stage does before it copies from an old index. */
static bool passes_check(const char *path) {
    cbm_name_index_t *ix = cbm_name_index_open(path);
    bool sound = cbm_name_index_verify(ix);
    cbm_name_index_close(ix);
    return sound;
}

TEST(name_index_survives_damage) {
    ASSERT_TRUE(make_dir());
    ASSERT_TRUE(write_rows(index_path, unreal, UNREAL_ROWS, 2, 1));
    size_t size = 0;
    char *data = read_all(index_path, &size);
    ASSERT_NOT_NULL(data);
    for (size_t cut = 0; cut < size; cut += cut < 700 ? 13 : 97) {
        ASSERT_TRUE(write_file(index_path, data, cut));
        ASSERT_NULL(cbm_name_index_open(index_path));
    }
    static const int in_header[] = {0, 8, 16, 24, 32, 60}; /* magic, version, size ... */
    for (int i = 0; i < 6; i++) {
        data[in_header[i]] ^= 1;
        ASSERT_TRUE(write_file(index_path, data, size));
        ASSERT_NULL(cbm_name_index_open(index_path));
        data[in_header[i]] ^= 1;
    }
    uint32_t state = 3;
    for (int i = 0; i < 1500; i++) {
        size_t at = (next_random(&state) << 16 | next_random(&state)) % size;
        size_t len = 1 + next_random(&state) % (i % 2 ? 4 : 200);
        char saved[200];
        len = at + len > size ? size - at : len;
        if (at < SETTLED_AT + sizeof(uint64_t) && at + len > SETTLED_AT) {
            continue; /* not part of the checksum, see the next test */
        }
        memcpy(saved, data + at, len);
        for (size_t k = 0; k < len; k++) {
            data[at + k] = i % 3 ? (char)next_random(&state) : (char)0xFF;
        }
        ASSERT_TRUE(write_file(index_path, data, size));
        bool changed = memcmp(saved, data + at, len) != 0;
        ASSERT_EQ(passes_check(index_path), !changed);
        use_damaged(index_path);
        memcpy(data + at, saved, len);
    }
    free(data);
    th_cleanup(test_dir);
    PASS();
}

/* A power failure can leave holes in a file that was not on the disk yet. The next start of the system looks for them. */
TEST(name_index_looks_for_holes_after_a_restart) {
    ASSERT_TRUE(make_dir());
    ASSERT_TRUE(write_rows(index_path, unreal, UNREAL_ROWS, 2, 1));
    cbm_name_index_settle();
    size_t size = 0;
    char *data = read_all(index_path, &size);
    ASSERT_NOT_NULL(data);
    uint64_t *settled = (uint64_t *)(void *)(data + SETTLED_AT);
    ASSERT_EQ(*settled, NI_SETTLED);
    const struct {
        uint64_t settled;
        bool hole, opens;
    } cases[] = {{NI_SETTLED, true, true}, /* searches bear it, and the rest checks for itself */
                 {ni_system_start(), true, true},
                 {ni_system_start() - 86400, true, false},
                 {ni_system_start() - 86400, false, true}};
    memset(data + size - 400, 0xAB, 4); /* so that there is something to lose */
    for (int i = 0; i < 4; i++) {
        char *copy = malloc(size);
        ASSERT_NOT_NULL(copy);
        memcpy(copy, data, size);
        ni_header_t *head = (ni_header_t *)(void *)copy;
        head->body = ni_body_checksum(head, copy);
        head->checksum = ni_checksum(head, copy);
        head->settled = cases[i].settled;
        memset(copy + size - 400, cases[i].hole ? 0 : 0xAB, 4);
        ASSERT_TRUE(write_file(index_path, copy, size));
        free(copy);
        cbm_name_index_t *ix = cbm_name_index_open(index_path);
        ASSERT_EQ(ix != NULL, cases[i].opens);
        cbm_name_index_close(ix);
    }
    free(data);
    th_cleanup(test_dir);
    PASS();
}

/* ---- replacing the file while another process reads it ---- */

static const row_t generation[2] = {{"a.h", 0, NULL, "OldName", CBM_SYM_CLASS, DEF, 1, 1},
                                    {"a.h", 0, NULL, "NewName", CBM_SYM_CLASS, DEF, 2, 1}};

static bool has_name(const cbm_name_index_t *ix, const char *name) {
    cbm_name_result_t r = find(ix, name);
    bool found = r.count == 1 && strcmp(r.hits[0].name, name) == 0;
    cbm_name_result_free(&r);
    return found;
}

enum { WAIT_MS = 20000 };

/* argv: index, event "I am ready", event "it was replaced", event "stop". */
TEST_ROLE(name_index_reader) {
    if (argc < 6) {
        return 9;
    }
    HANDLE ready = OpenEventA(EVENT_MODIFY_STATE, FALSE, argv[3]);
    HANDLE replaced = OpenEventA(SYNCHRONIZE, FALSE, argv[4]);
    HANDLE stop = OpenEventA(SYNCHRONIZE, FALSE, argv[5]);
    cbm_name_index_t *old = cbm_name_index_open(argv[2]);
    if (!ready || !replaced || !stop || !old || !has_name(old, "OldName")) {
        return 10;
    }
    SetEvent(ready);
    if (WaitForSingleObject(replaced, WAIT_MS) != WAIT_OBJECT_0) {
        return 11;
    }
    if (!has_name(old, "OldName") || has_name(old, "NewName")) {
        return 12; /* the mapped data changed */
    }
    cbm_name_index_t *now = cbm_name_index_open(argv[2]);
    if (!now || !has_name(now, "NewName")) {
        return 13;
    }
    cbm_name_index_close(now);
    SetEvent(ready);
    while (WaitForSingleObject(stop, 0) != WAIT_OBJECT_0) { /* never without an index */
        now = cbm_name_index_open(argv[2]);
        if (!now || cbm_name_index_symbol_count(now) != 1) {
            return 14;
        }
        cbm_name_index_close(now);
    }
    return has_name(old, "OldName") ? 0 : 15;
}

static int count_files(const char *pattern) {
    int count = 0;
    WIN32_FIND_DATAA entry;
    HANDLE list = FindFirstFileA(pattern, &entry);
    for (BOOL more = list != INVALID_HANDLE_VALUE; more; more = FindNextFileA(list, &entry)) {
        count++;
    }
    if (list != INVALID_HANDLE_VALUE) {
        FindClose(list);
    }
    return count;
}

TEST(name_index_replaced_under_another_process) {
    char names[3][64];
    HANDLE events[3];
    ASSERT_TRUE(make_dir());
    ASSERT_TRUE(write_rows(index_path, &generation[0], 1, 1, 1));
    for (int i = 0; i < 3; i++) {
        snprintf(names[i], sizeof(names[i]), "cbm-names-%lu-%d", GetCurrentProcessId(), i);
        events[i] = CreateEventA(NULL, i == 2, FALSE, names[i]);
    }
    const char *const args[] = {"tests", "name_index_reader", index_path, names[0], names[1], names[2], NULL};
    intptr_t child = _spawnv(_P_NOWAIT, cbm_test_program_path, args);
    ASSERT_NEQ(child, -1);
    ASSERT_EQ(WaitForSingleObject(events[0], WAIT_MS), WAIT_OBJECT_0);
    bool replaced = write_rows(index_path, &generation[1], 1, 1, 1);
    SetEvent(events[1]);
    bool ready = WaitForSingleObject(events[0], WAIT_MS) == WAIT_OBJECT_0;
    for (int i = 0; ready && i < 60; i++) {
        replaced = replaced && write_rows(index_path, &generation[i % 2], 1, 1, 1);
    }
    SetEvent(events[2]);
    int code = -1;
    _cwait(&code, child, 0);
    ASSERT_TRUE(replaced);
    ASSERT_EQ(code, 0);
    char pattern[MAX_PATH + 32];
    snprintf(pattern, sizeof(pattern), "%s\\ue.names*", test_dir);
    ASSERT_EQ(count_files(pattern), 1); /* no temporary files */
    for (int i = 0; i < 3; i++) {
        CloseHandle(events[i]);
    }
    th_cleanup(test_dir);
    PASS();
}

SUITE(name_index) {
    RUN_TEST(name_match_kinds);
    RUN_TEST(name_match_fast_equals_slow);
    RUN_TEST(name_index_finds_what_an_agent_types);
    RUN_TEST(name_index_orders_equal_names);
    RUN_TEST(name_index_finds_the_real_thing_among_equal_names);
    RUN_TEST(name_index_takes_marks_from_the_listing);
    RUN_TEST(name_index_puts_famous_types_first);
    RUN_TEST(name_index_filters);
    RUN_TEST(name_index_odd_queries);
    RUN_TEST(name_index_keeps_one_name_from_filling_the_list);
    RUN_TEST(name_index_totals_are_exact);
    RUN_TEST(name_index_scopes);
    RUN_TEST(name_index_does_not_depend_on_the_shards);
    RUN_TEST(name_index_does_not_depend_on_the_order_of_languages);
    RUN_TEST(name_index_reuses_unchanged_files);
    RUN_TEST(name_index_empty);
    RUN_TEST(name_index_survives_damage);
    RUN_TEST(name_index_looks_for_holes_after_a_restart);
    RUN_TEST(name_index_replaced_under_another_process);
}
