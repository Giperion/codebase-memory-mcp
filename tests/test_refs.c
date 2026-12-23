/* Who calls, uses and overrides what: refs/refs.h on small trees. */
#include "test_framework.h"
#include "test_helpers.h"

#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/constants.h"
#include "foundation/platform.h"
#include "lang/cpp_internal.h"
#include "lang/lang.h"
#include "names/name_index.h"
#include "names/name_stage.h"
#include "refs/refs.h"

/* ---- a small tree ---- */

typedef struct {
    char *base;
    char root[CBM_SZ_1K];
    char index[CBM_SZ_1K];
    cbm_refs_t *refs;
} tree_t;

static void put(const tree_t *t, const char *path, const char *text) {
    char full[CBM_SZ_2K];
    snprintf(full, sizeof(full), "%s/%s", t->root, path);
    th_write_file(full, text);
}

static bool index_tree(tree_t *t, bool reuse, int threads) {
    cbm_refs_close(t->refs);
    t->refs = NULL;
    cbm_name_stage_opts_t opts = {.root = t->root, .index_path = t->index, .reuse = reuse, .threads = threads};
    cbm_name_report_t report;
    bool done = cbm_name_stage_run(&opts, &report);
    cbm_name_report_free(&report);
    t->refs = done ? cbm_refs_open(t->index, 4, NULL) : NULL;
    return t->refs != NULL;
}

static const char world_h[] = "#pragma once\n"
                              "class UObject {\n"
                              "public:\n"
                              "    virtual void Tick(float Delta);\n"
                              "    int Id;\n"
                              "};\n"
                              "class AActor : public UObject {\n"
                              "public:\n"
                              "    void Tick(float Delta) override;\n"
                              "    AActor *Owner();\n"
                              "    int Health;\n"
                              "};\n"
                              "class APawn : public AActor {\n"
                              "public:\n"
                              "    void Tick(float Delta) override;\n"
                              "};\n"
                              "class FOther {\n"
                              "public:\n"
                              "    void Tick(float Delta);\n"
                              "};\n"
                              "enum class EMode { Walk, Swim };\n"
                              "#define TWICE(x) ((x) + (x))\n"
                              "extern int GCount;\n"
                              "int Free(int a);\n";
static const char world_cpp[] = "#include \"World.h\"\n"
                                "int GCount = 0;\n"
                                "void UObject::Tick(float Delta) { Id = 1; }\n"
                                "void AActor::Tick(float Delta) { UObject::Tick(Delta); Health = Free(2); }\n"
                                "AActor *AActor::Owner() { return this; }\n"
                                "void APawn::Tick(float Delta) { Owner()->Tick(Delta); GCount++; }\n"
                                "int Free(int a) { return TWICE(a); }\n";
static const char use_cpp[] = "#include \"World.h\"\n"
                              "void Run(AActor *Actor, FOther &Other, EMode Mode) {\n"
                              "    Actor->Tick(1);\n"
                              "    Other.Tick(1);\n"
                              "    if (Mode == EMode::Swim) { Unknown->Tick(1); }\n"
                              "    int (*p)(int) = &Free;\n"
                              "}\n"
                              "void Outer(APawn *Pawn) { Run(Pawn, *(FOther *)0, EMode::Walk); }\n"
                              "void Top() { Outer(0); }\n";

static bool open_tree(tree_t *t) {
    memset(t, 0, sizeof(*t));
    t->base = _strdup(th_mktempdir("cbm-refs"));
    char real[CBM_SZ_1K];
    if (!t->base || !cbm_canonical_path(t->base, real, sizeof(real))) {
        return false;
    }
    cbm_normalize_path_sep(real);
    snprintf(t->root, sizeof(t->root), "%s/tree", real);
    snprintf(t->index, sizeof(t->index), "%s/one.names", real);
    put(t, "World.h", world_h);
    put(t, "World.cpp", world_cpp);
    put(t, "Use.cpp", use_cpp);
    return index_tree(t, false, 4);
}

static void close_tree(tree_t *t) {
    cbm_refs_close(t->refs);
    cbm_name_index_settle();
    th_rmtree(t->base);
    free(t->base);
}

/* ---- questions: the hits as "path:line:column use function,certainty;" ---- */

typedef bool (*ask_t)(cbm_refs_t *, const cbm_ref_query_t *, cbm_ref_result_t *);

static const char *print_hits(const cbm_ref_result_t *r) {
    static const char *const certainties[] = {"", ",base", ",?"};
    static char text[CBM_SZ_64K];
    size_t len = 0;
    text[0] = '\0';
    for (int i = 0; i < r->count && len < sizeof(text); i++) {
        const cbm_ref_hit_t *h = &r->hits[i];
        const cbm_ref_symbol_t *in = h->around;
        len += (size_t)snprintf(text + len, sizeof(text) - len, "%s:%u:%u %s %s%s%s%s;", h->path, h->line, h->column,
                                cbm_ref_use_name((cbm_ref_use_t)h->use), in ? in->scope : "",
                                in && *in->scope ? "::" : "", in ? in->name : "-", certainties[h->certainty]);
    }
    return text;
}

static const char *ask(const tree_t *t, ask_t what, const char *name) {
    cbm_ref_query_t query = {.name = name, .source = true, .limit = 1000};
    cbm_ref_result_t r;
    if (!what(t->refs, &query, &r)) {
        return "failed";
    }
    const char *text = print_hits(&r);
    cbm_ref_result_free(&r);
    return text;
}

/* Everything the interface can say about the tree, asked in this order or the other way round. */
static char *ask_all(const tree_t *t, bool backwards) {
    static const char *const names[] = {"UObject::Tick", "AActor::Tick", "APawn::Tick", "FOther::Tick", "Tick",
                                        "Free",          "GCount",       "TWICE",       "EMode",        "EMode::Swim",
                                        "Health",        "AActor",       "Owner",       "Run",          "Shared"};
    static const ask_t asks[] = {cbm_refs_uses,       cbm_refs_callers,    cbm_refs_callees,
                                 cbm_refs_overriders, cbm_refs_overridden, cbm_refs_targets};
    enum { NAMES = sizeof(names) / sizeof(*names), ASKS = sizeof(asks) / sizeof(*asks), ALL = NAMES * ASKS };
    char *answers[ALL];
    size_t size = 1;
    for (int i = 0; i < ALL; i++) {
        int k = backwards ? ALL - 1 - i : i;
        answers[k] = _strdup(ask(t, asks[k % ASKS], names[k / ASKS]));
        size += strlen(answers[k]) + 1;
    }
    char *all = calloc(1, size);
    for (int i = 0; i < ALL; i++) {
        strcat(strcat(all, answers[i]), "\n");
        free(answers[i]);
    }
    return all;
}

TEST(refs_callers_are_told_apart_by_class) {
    tree_t t;
    ASSERT_TRUE(open_tree(&t));
    ASSERT_STR_EQ(ask(&t, cbm_refs_callers, "FOther::Tick"), "Use.cpp:4:11 call Run;Use.cpp:5:41 unknown Run,?;");
    ASSERT_STR_EQ(ask(&t, cbm_refs_callers, "AActor::Tick"),
                  "Use.cpp:3:12 call Run;World.cpp:6:42 call APawn::Tick;Use.cpp:5:41 unknown Run,?;");
    /* UObject::Tick(Delta) names the function of the base class, and that is no virtual call */
    ASSERT_STR_EQ(ask(&t, cbm_refs_callers, "UObject::Tick"),
                  "World.cpp:4:43 call AActor::Tick;Use.cpp:5:41 unknown Run,?;");
    /* a call of AActor::Tick may arrive at APawn::Tick */
    ASSERT_STR_EQ(ask(&t, cbm_refs_callers, "APawn::Tick"),
                  "Use.cpp:3:12 call Run,base;World.cpp:6:42 call APawn::Tick,base;Use.cpp:5:41 unknown Run,?;");
    close_tree(&t);
    PASS();
}

TEST(refs_uses_of_every_kind) {
    tree_t t;
    ASSERT_TRUE(open_tree(&t));
    ASSERT_STR_EQ(ask(&t, cbm_refs_uses, "AActor::Health"), "World.cpp:4:56 value AActor::Tick;");
    ASSERT_STR_EQ(ask(&t, cbm_refs_uses, "EMode::Swim"), "Use.cpp:5:24 value Run;");
    ASSERT_STR_EQ(ask(&t, cbm_refs_uses, "GCount"), "World.cpp:6:55 value APawn::Tick;");
    ASSERT_STR_EQ(ask(&t, cbm_refs_uses, "TWICE"), "World.cpp:7:26 macro Free;");
    ASSERT_STR_EQ(ask(&t, cbm_refs_uses, "Free"), "Use.cpp:6:22 named Run;World.cpp:4:65 call AActor::Tick;");
    ASSERT_STR_EQ(ask(&t, cbm_refs_callers, "Free"), "World.cpp:4:65 call AActor::Tick;");
    ASSERT_STR_EQ(ask(&t, cbm_refs_uses, "UObject"),
                  "World.cpp:3:6 type UObject::Tick;World.cpp:4:34 type AActor::Tick;World.h:7:23 type AActor;");
    ASSERT_STR_EQ(ask(&t, cbm_refs_uses, "NoSuchThing"), "");
    close_tree(&t);
    PASS();
}

TEST(refs_callees_and_overrides) {
    tree_t t;
    ASSERT_TRUE(open_tree(&t));
    ASSERT_STR_EQ(ask(&t, cbm_refs_callees, "AActor::Tick"),
                  "World.cpp:4:43 call AActor::Tick;World.cpp:4:65 call AActor::Tick;");
    ASSERT_STR_EQ(ask(&t, cbm_refs_overriders, "UObject::Tick"),
                  "World.h:9:10 override AActor;World.h:15:10 override APawn;");
    ASSERT_STR_EQ(ask(&t, cbm_refs_overriders, "APawn::Tick"), "");
    ASSERT_STR_EQ(ask(&t, cbm_refs_overriders, "FOther::Tick"), "");
    ASSERT_STR_EQ(ask(&t, cbm_refs_overridden, "APawn::Tick"),
                  "World.h:9:10 override AActor;World.h:4:18 override UObject;");
    close_tree(&t);
    PASS();
}

TEST(refs_hits_have_numbers_text_and_reasons) {
    tree_t t;
    ASSERT_TRUE(open_tree(&t));
    cbm_ref_query_t query = {.name = "AActor::Tick", .source = true, .limit = 1};
    cbm_ref_result_t r;
    ASSERT_TRUE(cbm_refs_callers(t.refs, &query, &r));
    ASSERT_EQ(r.target_count, 1);
    ASSERT_TRUE(r.targets[0].is_virtual);
    ASSERT_EQ(r.targets[0].declarations, 2);
    ASSERT_STR_EQ(r.targets[0].symbol.path, "World.cpp");
    ASSERT_EQ(r.targets[0].symbol.line, 4);
    ASSERT_EQ(r.count, 1);
    ASSERT_EQ(r.total, 3);
    ASSERT_EQ(r.by_certainty[CBM_REF_EXACT], 2);
    ASSERT_EQ(r.by_certainty[CBM_REF_UNRESOLVED], 1);
    ASSERT_GT(r.other, 0);
    ASSERT_STR_EQ(r.hits[0].text, "Actor->Tick(1);");
    ASSERT_STR_EQ(r.hits[0].to->path, "World.h");
    ASSERT_EQ(r.hits[0].to->line, 9);
    ASSERT_NULL(r.hits[0].reason);
    cbm_ref_result_free(&r);

    query.offset = 2;
    ASSERT_TRUE(cbm_refs_callers(t.refs, &query, &r));
    ASSERT_EQ(r.count, 1);
    ASSERT_EQ(r.hits[0].certainty, CBM_REF_UNRESOLVED);
    ASSERT_NOT_NULL(r.hits[0].reason);
    ASSERT_NULL(r.hits[0].to);
    cbm_ref_result_free(&r);

    query = (cbm_ref_query_t){.name = "Tick", .limit = 100, .path_prefix = "World", .no_unresolved = true};
    ASSERT_TRUE(cbm_refs_callers(t.refs, &query, &r));
    ASSERT_EQ(r.target_count, 4);
    ASSERT_EQ(r.count, 2);
    ASSERT_EQ(r.hits[0].column, 0); /* the sources were not read */
    cbm_ref_result_free(&r);

    query = (cbm_ref_query_t){.name = "Free", .limit = 100, .uses = 1u << CBM_REF_NAMED};
    ASSERT_TRUE(cbm_refs_uses(t.refs, &query, &r));
    ASSERT_EQ(r.total, 1);
    ASSERT_EQ(r.left_out, 1);
    cbm_ref_result_free(&r);

    /* the source has changed since: no wrong column */
    put(&t, "Use.cpp", "// moved\n\n");
    query = (cbm_ref_query_t){.name = "AActor::Tick", .source = true, .limit = 1};
    ASSERT_TRUE(cbm_refs_callers(t.refs, &query, &r));
    ASSERT_EQ(r.hits[0].line, 3);
    ASSERT_EQ(r.hits[0].column, 0);
    ASSERT_NULL(r.hits[0].text);
    cbm_ref_result_free(&r);
    close_tree(&t);
    PASS();
}

TEST(refs_chain_goes_up_and_down) {
    tree_t t;
    ASSERT_TRUE(open_tree(&t));
    cbm_ref_query_t query = {.name = "FOther::Tick", .limit = 100};
    cbm_ref_result_t r;
    ASSERT_TRUE(cbm_refs_chain(t.refs, &query, 5, false, &r));
    ASSERT_EQ(r.count, 3);
    ASSERT_STR_EQ(r.hits[0].around->name, "Run");
    ASSERT_EQ(r.hits[0].next, -1);
    ASSERT_STR_EQ(r.hits[1].around->name, "Outer");
    ASSERT_EQ(r.hits[1].level, 2);
    ASSERT_EQ(r.hits[1].next, 0);
    ASSERT_STR_EQ(r.hits[2].around->name, "Top");
    ASSERT_EQ(r.hits[2].next, 1);
    ASSERT_FALSE(r.incomplete);
    cbm_ref_result_free(&r);

    query.name = "Outer";
    ASSERT_TRUE(cbm_refs_chain(t.refs, &query, 2, true, &r));
    ASSERT_EQ(r.count, 4); /* Run, then both Tick and Free */
    ASSERT_STR_EQ(r.hits[0].to->name, "Run");
    ASSERT_EQ(r.hits[3].level, 2);
    ASSERT_EQ(r.hits[3].next, 0);
    cbm_ref_result_free(&r);

    query.most_per_level = 1;
    query.name = "Run";
    ASSERT_TRUE(cbm_refs_chain(t.refs, &query, 2, true, &r));
    ASSERT_TRUE(r.incomplete);
    ASSERT_NOT_NULL(strstr(r.incomplete_reason, "only 1 of the 3 functions"));
    cbm_ref_result_free(&r);
    close_tree(&t);
    PASS();
}

TEST(refs_say_when_they_were_stopped) {
    tree_t t;
    ASSERT_TRUE(open_tree(&t));
    volatile long cancelled = 1;
    cbm_ref_query_t query = {.name = "AActor::Tick", .limit = 100, .cancelled = &cancelled};
    cbm_ref_result_t r;
    static const ask_t asks[] = {cbm_refs_uses, cbm_refs_callers, cbm_refs_callees, cbm_refs_overriders};
    for (int i = 0; i < 4; i++) {
        ASSERT_TRUE(asks[i](t.refs, &query, &r));
        ASSERT_TRUE(r.incomplete);
        cbm_ref_result_free(&r);
    }
    query.cancelled = NULL;
    ASSERT_TRUE(cbm_refs_callers(t.refs, &query, &r)); /* and nothing wrong was kept */
    ASSERT_FALSE(r.incomplete);
    ASSERT_EQ(r.total, 3);
    cbm_ref_result_free(&r);
    close_tree(&t);
    PASS();
}

/* ---- limits ---- */

/* Long rows of classes, and every base is an alias. Working out the last one needs more than is allowed for one place:
 * a class whose bases are not known yet must not count as one without. */
TEST(refs_overriders_do_not_depend_on_what_was_asked_before) {
    enum { ROWS = 5, LONG = 300 };
    static const char *const names[] = {"C4_299::Go", "C0_150::Go", "C2_0::Go"};
    static const int above_them[] = {300, 151, 1};
    tree_t t;
    ASSERT_TRUE(open_tree(&t));
    char *text = malloc((size_t)ROWS * LONG * 160);
    ASSERT_NOT_NULL(text);
    size_t len = (size_t)sprintf(text, "class B { public: virtual void Go(); };\n");
    for (int row = 0; row < ROWS; row++) {
        for (int i = 0; i < LONG; i++) {
            char above[32] = "B";
            if (i) {
                snprintf(above, sizeof(above), "C%d_%d", row, i - 1);
            }
            len += (size_t)sprintf(text + len,
                                   "typedef %s T%d_%d;\nclass C%d_%d : public T%d_%d { void Go() override; };\n", above,
                                   row, i, row, i, row, i);
        }
    }
    put(&t, "Deep.h", text);
    free(text);
    for (int first = 0; first < 3; first++) {
        ASSERT_TRUE(index_tree(&t, true, 4)); /* nothing is known */
        cbm_ref_query_t query = {.name = names[first]};
        cbm_ref_result_t r;
        ASSERT_TRUE(cbm_refs_overridden(t.refs, &query, &r));
        ASSERT_EQ(r.total, above_them[first]);
        ASSERT_FALSE(r.incomplete);
        cbm_ref_result_free(&r);
        query.name = "B::Go";
        ASSERT_TRUE(cbm_refs_overriders(t.refs, &query, &r));
        ASSERT_EQ(r.total, ROWS * LONG);
        ASSERT_FALSE(r.incomplete);
        cbm_ref_result_free(&r);
    }
    close_tree(&t);
    PASS();
}

/* More than the resolver is willing to follow: then the answer says so, each time. */
TEST(refs_say_when_a_limit_was_hit) {
    enum { LONG = 1000 };
    tree_t t;
    ASSERT_TRUE(open_tree(&t));
    char *text = malloc((size_t)LONG * 100);
    ASSERT_NOT_NULL(text);
    size_t len = (size_t)sprintf(text, "class C0 { public: virtual void Go(); };\n");
    for (int i = 1; i <= LONG; i++) {
        len += (size_t)sprintf(text + len, "class C%d : public C%d { void Go() override; };\n", i, i - 1);
    }
    put(&t, "Deep.h", text);
    free(text);
    ASSERT_TRUE(index_tree(&t, true, 4));
    for (int i = 0; i < 2; i++) {
        cbm_ref_query_t query = {.name = "C1000::Go"};
        cbm_ref_result_t r;
        ASSERT_TRUE(cbm_refs_overridden(t.refs, &query, &r));
        ASSERT_LT(r.total, LONG);
        ASSERT_TRUE(r.incomplete);
        cbm_ref_result_free(&r);
        query.name = "C0::Go";
        ASSERT_TRUE(cbm_refs_overriders(t.refs, &query, &r));
        ASSERT_LT(r.total, LONG);
        ASSERT_TRUE(r.incomplete);
        cbm_ref_result_free(&r);
    }
    close_tree(&t);
    PASS();
}

TEST(refs_answers_do_not_depend_on_the_order) {
    tree_t t;
    ASSERT_TRUE(open_tree(&t));
    put(&t, "Circle.h",
        "class X; class Y;\nclass X : public Y { public: virtual void Shared(); };\n"
        "class Y : public X { public: virtual void Shared(); };\n"
        "auto Ping() { return Pong(); }\nauto Pong() { return Ping(); }\n"
        "typedef P Q; typedef Q P;\nstruct S { P p; void Shared() { p.Shared(); Ping().Shared(); } };\n");
    ASSERT_TRUE(index_tree(&t, true, 4));
    char *forwards = ask_all(&t, false);
    char *again = ask_all(&t, false);
    ASSERT_TRUE(index_tree(&t, true, 4));
    char *backwards = ask_all(&t, true);
    ASSERT_STR_EQ(forwards, again);
    ASSERT_STR_EQ(forwards, backwards);
    ASSERT_GT(strlen(forwards), 1000);
    free(forwards);
    free(again);
    free(backwards);
    close_tree(&t);
    PASS();
}

/* ---- the index below ---- */

static char *read_index(const char *path, size_t *size) {
    cbm_name_index_settle();
    FILE *file = cbm_fopen(path, "rb");
    if (!file) {
        return NULL;
    }
    fseek(file, 0, SEEK_END);
    *size = (size_t)ftell(file);
    fseek(file, 0, SEEK_SET);
    char *data = malloc(*size);
    *size = data ? fread(data, 1, *size, file) : 0;
    fclose(file);
    return data;
}

TEST(refs_an_update_gives_the_file_of_a_fresh_index) {
    tree_t t;
    ASSERT_TRUE(open_tree(&t));
    char updated_path[CBM_SZ_1K], fresh_path[CBM_SZ_1K], source[CBM_SZ_2K];
    snprintf(updated_path, sizeof(updated_path), "%s", t.index);
    snprintf(fresh_path, sizeof(fresh_path), "%.1000s.fresh", t.index);
    snprintf(source, sizeof(source), "%s/World.cpp", t.root);
    for (int step = 0; step < 4; step++) {
        if (step == 0) { /* new names in a new file, and an #include whose file is missing */
            put(&t, "Late.cpp", "#include \"Late.h\"\nvoid BrandNew(APawn *P) { P->Tick(2); }\n");
        } else if (step == 1) {
            put(&t, "Late.h", "#include \"World.h\"\nvoid BrandNew(APawn *P);\n");
        } else if (step == 2) {
            put(&t, "Use.cpp", "#include \"World.h\"\nvoid Renamed(AActor *A) { A->Tick(3); BrandNew(0); }\n");
        } else {
            ASSERT_EQ(remove(source), 0);
        }
        ASSERT_TRUE(index_tree(&t, true, 3));
        char *updated = ask_all(&t, false);
        ASSERT_STR_EQ(ask(&t, cbm_refs_callers, "BrandNew"), step < 2 ? "" : "Use.cpp:2:39 call Renamed;");
        strcpy(t.index, fresh_path);
        ASSERT_TRUE(index_tree(&t, false, 7));
        char *fresh = ask_all(&t, false);
        ASSERT_STR_EQ(updated, fresh);
        cbm_refs_close(t.refs);
        t.refs = NULL;
        strcpy(t.index, updated_path);
        size_t sizes[2] = {0, 0};
        char *data[2] = {read_index(updated_path, &sizes[0]), read_index(fresh_path, &sizes[1])};
        ASSERT_EQ(sizes[0], sizes[1]);
        ASSERT_GT(sizes[0], 0);
        ASSERT_TRUE(memcmp(data[0], data[1], sizes[0]) == 0);
        free(data[0]);
        free(data[1]);
        free(updated);
        free(fresh);
    }
    close_tree(&t);
    PASS();
}

TEST(refs_do_not_open_a_damaged_index) {
    tree_t t;
    const char *why = NULL;
    ASSERT_TRUE(open_tree(&t));
    cbm_refs_close(t.refs);
    t.refs = NULL;
    size_t size = 0;
    char *data = read_index(t.index, &size);
    ASSERT_NOT_NULL(data);
    size_t names = 0; /* where they are stored, and a place in each third of the file */
    while (names + 6 < size && memcmp(data + names, "AActor", 6) != 0) {
        names++;
    }
    const size_t places[] = {names, size - 1, 0, 8};
    for (int i = 0; i < 4; i++) {
        data[places[i]] ^= 0x55;
        FILE *file = cbm_fopen(t.index, "wb");
        ASSERT_NOT_NULL(file);
        fwrite(data, 1, size, file);
        fclose(file);
        why = NULL;
        ASSERT_NULL(cbm_refs_open(t.index, 1, &why));
        ASSERT_NOT_NULL(why);
        data[places[i]] ^= 0x55;
    }
    free(data);
    ASSERT_NULL(cbm_refs_open("K:/no/such/file.names", 1, &why));
    ASSERT_TRUE(index_tree(&t, true, 4)); /* builds it again */
    ASSERT_STR_EQ(ask(&t, cbm_refs_callers, "Free"), "World.cpp:4:65 call AActor::Tick;");
    close_tree(&t);
    PASS();
}

/* Whatever a source does to the resolver: the question fails and the program goes on. */
TEST(refs_survive_a_crash_in_the_resolver) {
    static const char *const faults[] = {"refs:crash:Use.cpp", "refs:overflow:Use.cpp"};
    tree_t t;
    ASSERT_TRUE(open_tree(&t));
    for (int i = 0; i < 2; i++) {
        ASSERT_TRUE(index_tree(&t, true, 4));
        cbm_setenv("CBM_TEST_FAULT", faults[i], 1);
        const char *broken = ask(&t, cbm_refs_callers, "AActor::Tick");
        cbm_unsetenv("CBM_TEST_FAULT");
        ASSERT_STR_EQ(broken, "failed");
        ASSERT_STR_EQ(ask(&t, cbm_refs_callers, "Free"), "failed"); /* until it is opened again */
    }
    ASSERT_TRUE(index_tree(&t, true, 4));
    ASSERT_STR_EQ(ask(&t, cbm_refs_callers, "Free"), "World.cpp:4:65 call AActor::Tick;");
    close_tree(&t);
    PASS();
}

TEST(refs_broken_source_breaks_nothing) {
    static const char source[] =
        "#include \"World.h\"\n#define CAT(a, b) a##b(__VA_OPT__(,) a)\n#if A\nclass X : public AActor, X {\n#else\n"
        "class X {\n#endif\n int m = R\"(x)\"; TMap<A, B<C>> c; void Tick(float) override; };\n"
        "template <class T> struct V : V<V<T>> { typename V<T>::Tick Tick; auto f() { return f(); } };\n"
        "void X::Tick(float) { [this](auto &&a) { a.Tick(1); Tick(CAT(Ti, ck)); }(*this); V<int>().Tick->Tick(1); "
        "for (auto [a, b] : c) { b.Tick(a); } ((((Tick)))) ? &X::Tick : nullptr; }\n";
    static const char *const names[] = {"Tick", "X::Tick", "X", "V", "CAT", "c", "f", "m", "AActor", "a"};
    static const char *const odd[] = {"", "::", "::Tick", "Tick()", "V<int>::f", "operator", "~", "a b", "AActor::"};
    static const ask_t asks[] = {cbm_refs_uses, cbm_refs_callers, cbm_refs_callees, cbm_refs_overriders,
                                 cbm_refs_overridden};
    enum { STEP = 7, START = 60 };
    tree_t t;
    ASSERT_TRUE(open_tree(&t));
    int files = 0;
    for (size_t len = 1; len < sizeof(source); len += STEP, files++) {
        char text[sizeof(source)], name[32];
        memcpy(text, source, len);
        text[len] = '\0';
        if (files % 3 && len > START) {
            text[START + len * 7 % (len - START)] = "({\"<"[files % 4];
        }
        snprintf(name, sizeof(name), "Bad%d.cpp", files);
        put(&t, name, text);
    }
    ASSERT_TRUE(index_tree(&t, true, 4));
    for (int k = 0; k < 5; k++) {
        for (int i = 0; i < 10; i++) {
            ASSERT_STR_NEQ(ask(&t, asks[k], names[i]), "failed");
        }
        for (int i = 0; i < 9; i++) {
            ASSERT_STR_NEQ(ask(&t, asks[k], odd[i]), "failed");
        }
    }
    close_tree(&t);
    PASS();
}

/* More different names than a file can have: the answer says that something is missing. */
TEST(refs_say_that_a_file_has_too_many_names) {
    enum { NAMES = 70000 };
    tree_t t;
    ASSERT_TRUE(open_tree(&t));
    char *text = malloc((size_t)NAMES * 24);
    ASSERT_NOT_NULL(text);
    size_t len = 0;
    for (int i = 0; i < NAMES; i++) {
        len += (size_t)sprintf(text + len, "int Var%d;\n", i);
    }
    put(&t, "Huge.cpp", text);
    free(text);
    ASSERT_TRUE(index_tree(&t, true, 4));
    cbm_ref_query_t query = {.name = "Free", .limit = 10};
    cbm_ref_result_t r;
    ASSERT_TRUE(cbm_refs_callers(t.refs, &query, &r));
    ASSERT_EQ(r.total, 1);
    ASSERT_TRUE(r.incomplete);
    cbm_ref_result_free(&r);
    close_tree(&t);
    PASS();
}

/* ---- tokens ---- */

static bool same_tokens(const cbm_token_sink_t *a, const cbm_token_sink_t *b) {
    if (a->count != b->count || a->name_count != b->name_count || a->line_count != b->line_count ||
        a->link_count != b->link_count || memcmp(a->tokens, b->tokens, a->count * sizeof(*a->tokens)) != 0 ||
        memcmp(a->positions, b->positions, a->count * sizeof(*a->positions)) != 0 ||
        memcmp(a->lines, b->lines, a->line_count) != 0) {
        return false;
    }
    for (uint32_t i = 0; i < a->name_count; i++) {
        if (a->names[i].len != b->names[i].len || a->names[i].hash != b->names[i].hash) {
            return false;
        }
    }
    return true;
}

TEST(refs_tokens_are_the_same_with_and_without_avx2) {
    static const char source[] =
        "#include \"a/b.h\"\n#include <new>\n#if defined(A) && B\nclass X : Y {\n#endif\n int m = R\"q(x\n)\")q\"; "
        "TMap<A, B> c; }; // comment \\\n more\n#define F(x, ...) \\\n x ## y #x\nvoid f() { '\\''; \"\\\"\"; "
        "1'000.5e+3f; "
        "0x1Fp-2; a->*b <=> c; u8\"s\"; L'x'; x\\\ny; } /* c\n */ auto _a1$ = 1_km;\n";
    cbm_token_sink_t sinks[2];
    cbm_token_sink_init(&sinks[0]);
    cbm_token_sink_init(&sinks[1]);
    cpp_tables_init();
    for (size_t len = 0; len < sizeof(source); len++) {
        for (int damage = 0; damage < 5; damage++) {
            char *copy = calloc(1, len + 64);
            ASSERT_NOT_NULL(copy);
            memcpy(copy, source, len);
            if (damage && len) {
                copy[(len * 7 + (size_t)damage * 131) % len] = "({\"#\\"[damage];
            }
            for (int isa = 0; isa < 2; isa++) {
                cbm_token_sink_reset(&sinks[isa]);
                (isa ? cpp_tokenize_avx2 : cpp_tokenize_sse2)(copy, len, false, &sinks[isa]);
                ASSERT_FALSE(sinks[isa].failed);
            }
            ASSERT_TRUE(same_tokens(&sinks[0], &sinks[1]));
            for (uint32_t i = 0; i < sinks[0].count; i++) {
                ASSERT(sinks[0].positions[i] <= len && (!i || sinks[0].positions[i] >= sinks[0].positions[i - 1]));
                ASSERT(sinks[0].tokens[i] < CBM_FIRST_NAME + sinks[0].name_count);
            }
            free(copy);
        }
    }
    cbm_token_sink_free(&sinks[0]);
    cbm_token_sink_free(&sinks[1]);
    PASS();
}

SUITE(refs) {
    RUN_TEST(refs_callers_are_told_apart_by_class);
    RUN_TEST(refs_uses_of_every_kind);
    RUN_TEST(refs_callees_and_overrides);
    RUN_TEST(refs_hits_have_numbers_text_and_reasons);
    RUN_TEST(refs_chain_goes_up_and_down);
    RUN_TEST(refs_say_when_they_were_stopped);
    RUN_TEST(refs_overriders_do_not_depend_on_what_was_asked_before);
    RUN_TEST(refs_say_when_a_limit_was_hit);
    RUN_TEST(refs_answers_do_not_depend_on_the_order);
    RUN_TEST(refs_an_update_gives_the_file_of_a_fresh_index);
    RUN_TEST(refs_do_not_open_a_damaged_index);
    RUN_TEST(refs_survive_a_crash_in_the_resolver);
    RUN_TEST(refs_broken_source_breaks_nothing);
    RUN_TEST(refs_say_that_a_file_has_too_many_names);
    RUN_TEST(refs_tokens_are_the_same_with_and_without_avx2);
}
