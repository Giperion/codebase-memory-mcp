/* The rules by which refs/refs.h decides what a name, a sign or a declaration means: one small source for each. */
#include "test_framework.h"
#include "test_helpers.h"

#include "foundation/compat_fs.h"
#include "foundation/constants.h"
#include "foundation/platform.h"
#include "names/name_index.h"
#include "names/name_stage.h"
#include "refs/refs.h"

/* ---- a tree, and questions about it ---- */

typedef struct {
    const char *path, *text;
} source_t;

typedef struct {
    char *base;
    char root[CBM_SZ_1K];
    cbm_refs_t *refs;
    const char *main; /* the path of the first source, which the answers leave out */
} tree_t;

static bool open_sources(tree_t *t, const source_t *sources, int count) {
    char real[CBM_SZ_1K], index[CBM_SZ_2K], full[CBM_SZ_2K];
    *t = (tree_t){.base = _strdup(th_mktempdir("cbm-rules")), .main = sources[0].path};
    if (!t->base || !cbm_canonical_path(t->base, real, sizeof(real))) {
        return false;
    }
    cbm_normalize_path_sep(real);
    snprintf(t->root, sizeof(t->root), "%s/tree", real);
    snprintf(index, sizeof(index), "%s/one.names", real);
    for (int i = 0; i < count; i++) {
        snprintf(full, sizeof(full), "%s/%s", t->root, sources[i].path);
        th_write_file(full, sources[i].text);
    }
    cbm_name_stage_opts_t opts = {.root = t->root, .index_path = index, .threads = 2};
    cbm_name_report_t report;
    bool done = cbm_name_stage_run(&opts, &report);
    cbm_name_report_free(&report);
    t->refs = done ? cbm_refs_open(index, 2, NULL) : NULL;
    return t->refs != NULL;
}

static bool open_source(tree_t *t, const char *text) {
    source_t one = {"Main.cpp", text};
    return open_sources(t, &one, 1);
}

static void close_tree(tree_t *t) {
    cbm_refs_close(t->refs);
    cbm_name_index_settle();
    th_rmtree(t->base);
    free(t->base);
}

static size_t put_place(char *to, size_t cap, const tree_t *t, const char *path, uint32_t line) {
    bool main = strcmp(path, t->main) == 0;
    return (size_t)snprintf(to, cap, "%s%s%u", main ? "" : path, main ? "" : ":", line);
}

/* The hits as "use line>line": the place, and the declaration that is meant. '?' stands for an unresolved place, '^'
 * for one that names the function of a base class. Calls go without "call". */
static const char *print_links(const tree_t *t, const cbm_ref_result_t *r) {
    static const char *const signs[] = {">", "^>", "?"};
    static char text[CBM_SZ_16K];
    size_t len = 0;
    text[0] = '\0';
    for (int i = 0; i < r->count && len + CBM_SZ_1K < sizeof(text); i++) {
        const cbm_ref_hit_t *h = &r->hits[i];
        bool plain = h->use == CBM_REF_CALL || h->use == CBM_REF_OVERRIDE || h->use == CBM_REF_UNKNOWN;
        len += (size_t)snprintf(text + len, sizeof(text) - len, "%s%s%s", i ? ", " : "",
                                plain ? "" : cbm_ref_use_name((cbm_ref_use_t)h->use), plain ? "" : " ");
        if (h->use != CBM_REF_OVERRIDE) {
            len += put_place(text + len, sizeof(text) - len, t, h->path, h->line);
            len += (size_t)snprintf(text + len, sizeof(text) - len, "%s", signs[h->certainty]);
        }
        if (h->to) {
            len += put_place(text + len, sizeof(text) - len, t, h->to->path, h->to->line);
        }
    }
    return text;
}

typedef bool (*ask_t)(cbm_refs_t *, const cbm_ref_query_t *, cbm_ref_result_t *);

static const char *ask_with(const tree_t *t, ask_t what, cbm_ref_query_t query) {
    cbm_ref_result_t r;
    query.limit = 1000;
    if (!what(t->refs, &query, &r)) {
        return "failed";
    }
    const char *text = print_links(t, &r);
    cbm_ref_result_free(&r);
    return text;
}

static const char *callers(const tree_t *t, const char *name) {
    return ask_with(t, cbm_refs_callers, (cbm_ref_query_t){.name = name});
}

static const char *uses(const tree_t *t, const char *name) {
    return ask_with(t, cbm_refs_uses, (cbm_ref_query_t){.name = name});
}

static const char *overriders(const tree_t *t, const char *name) {
    return ask_with(t, cbm_refs_overriders, (cbm_ref_query_t){.name = name});
}

/* What the name stands for: "scope::name line, ..." */
static const char *targets(const tree_t *t, const char *name) {
    static char text[CBM_SZ_4K];
    cbm_ref_query_t query = {.name = name};
    cbm_ref_result_t r;
    size_t len = 0;
    text[0] = '\0';
    if (!cbm_refs_targets(t->refs, &query, &r)) {
        return "failed";
    }
    for (int i = 0; i < r.target_count && len + CBM_SZ_1K < sizeof(text); i++) {
        const cbm_ref_symbol_t *s = &r.targets[i].symbol;
        len += (size_t)snprintf(text + len, sizeof(text) - len, "%s%s%s%s ", i ? ", " : "", s->scope,
                                *s->scope ? "::" : "", s->name);
        len += put_place(text + len, sizeof(text) - len, t, s->path, s->line);
    }
    cbm_ref_result_free(&r);
    return text;
}

/* Why the answer may lack something, or "". */
static const char *gaps(const tree_t *t, ask_t what, cbm_ref_query_t query) {
    static char text[CBM_SZ_1K];
    cbm_ref_result_t r;
    if (!what(t->refs, &query, &r)) {
        return "failed";
    }
    snprintf(text, sizeof(text), "%s", r.incomplete ? r.incomplete_reason : "");
    cbm_ref_result_free(&r);
    return text;
}

/* ---- expressions that look like declarations ---- */

/* The line of each place where the text has the word. */
static int find_lines(const char *text, const char *word, int *lines, int most) {
    int count = 0, line = 1;
    for (const char *p = text; *p; p++) {
        line += *p == '\n';
        if (strncmp(p, word, strlen(word)) == 0 && count < most) {
            lines[count++] = line;
        }
    }
    return count;
}

/* Every line with "Probe(" calls it: whatever stands around, the answer has to have it. Asked in the way of a search
 * for text, because a call that is taken for something else is neither found nor counted as unresolved. */
static const char probe_cpp[] = "bool Probe(int a = 0);\n"
                                "extern bool Flag; extern int Mask; bool Check(bool a, bool b = false);\n"
                                "#define VERIFY(x) if (!(x)) { return; }\n"
                                "#define MAX_SIZE 4\n"
                                "struct FTwo { bool A, B; }; struct FBox { explicit FBox(bool); bool Ok; };\n"
                                "struct FHost { bool bOn; void Run(bool Go, int a, int b, int c); };\n"
                                "void FHost::Run(bool Go, int a, int b, int c) {\n"
                                "    if (Go && Probe(1)) { a++; }\n"
                                "    if (bOn && Probe(1)) { Probe(2); }\n"
                                "    if (Flag && Probe()) { a++; } else if (Go && Probe(2)) { b++; }\n"
                                "    while (Go && Probe(1)) { b++; }\n"
                                "    for (; bOn && Probe(1); Go && Probe(2)) { c++; }\n"
                                "    for (int i = 0; i < a && Probe(i); i++) { c++; }\n"
                                "    switch (Mask & Probe(1)) { case 1: Go && Probe(3); break; default: Probe(4); }\n"
                                "    do { a--; } while (Unknown && Probe(a));\n"
                                "    Go && Probe(1);\n"
                                "    bOn && Probe(1);\n"
                                "    a * Probe(1);\n"
                                "    Mask & Probe(1);\n"
                                "    MAX_SIZE && Probe(1);\n"
                                "    Go = a < b && c > (Probe(1));\n"
                                "    Check(a < b, c > (Probe(1)));\n"
                                "    Check(Go && Probe(1), Go & Probe(2));\n"
                                "    VERIFY(Go && Probe(1));\n"
                                "    VERIFY(Mask * Probe(1));\n"
                                "    FTwo Two = {Go && Probe(1), Mask & Probe(2)};\n"
                                "    FBox Box{Go && Probe(1)};\n"
                                "    auto Later = [&] { return Go && Probe(1); };\n"
                                "    auto Now = [&](bool Own) { if (Own && Probe(1)) { Own && Probe(2); } };\n"
                                "    Go = a ? Go && Probe(1) : Flag && Probe(2);\n"
                                "    if (int d = a; d && Probe(d)) { d++; }\n"
                                "    if (bool e = Probe(1)) { e && Probe(2); }\n"
                                "    (Probe)(1);\n"
                                "    Go = !Go && Probe(1) || (Go) && Probe(2);\n"
                                "    if constexpr (sizeof(a) > 2 && Probe(1)) { a++; }\n"
                                "    if (Go) Go && Probe(1); else Flag && Probe(2);\n"
                                "Label: Go && Probe(1);\n"
                                "    return void(Go && Probe(1));\n"
                                "}\n";

TEST(rules_every_line_with_the_name_is_in_the_answer) {
    enum { MOST = 100 };
    tree_t t;
    int lines[MOST];
    ASSERT_TRUE(open_source(&t, probe_cpp));
    int count = find_lines(probe_cpp, "Probe(", lines, MOST);
    count += find_lines(probe_cpp, "(Probe)(", lines + count, MOST - count);
    cbm_ref_query_t query = {.name = "Probe", .limit = 1000};
    cbm_ref_result_t r;
    ASSERT_TRUE(cbm_refs_callers(t.refs, &query, &r));
    ASSERT_EQ(r.by_certainty[CBM_REF_UNRESOLVED], 0);
    ASSERT_EQ(r.total, count - 1);
    for (int i = 1; i < count; i++) { /* the first one is the declaration */
        bool found = false;
        for (int k = 0; k < r.count; k++) {
            found |= r.hits[k].line == (uint32_t)lines[i];
        }
        if (!found) {
            printf("  line %d is not in the answer\n", lines[i]);
        }
        ASSERT_TRUE(found);
    }
    cbm_ref_result_free(&r);
    close_tree(&t);
    PASS();
}

TEST(rules_what_is_declared_still_counts) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "struct FBox { FBox(int); FBox(FBox &&); operator bool(); int Size(); };\n"
                                "struct FWide { int Size(); };\n"
                                "FBox Make(int); int Size(); extern FBox Old;\n"
                                "void Run(int a) {\n"
                                "    FBox &&Box(Make(1)); Box.Size();\n"
                                "    FBox &Ref(Old); Ref.Size();\n"
                                "    FBox *Ptr(&Old), *More = 0; Ptr->Size(); More->Size();\n"
                                "    if (FBox Got = Make(2)) { Got.Size(); }\n"
                                "    if (FBox Two(3); Two) { Two.Size(); }\n"
                                "    for (FBox It(1); It; ) { It.Size(); }\n"
                                "    while (FBox Now{a}) { Now.Size(); }\n"
                                "    switch (a) { case 1: { FBox In(1); In.Size(); } }\n"
                                "    auto f = [](FWide &Box) { FBox Own(1); Own.Size(); Box.Size(); };\n"
                                "    try { a++; } catch (FBox &Bad) { Bad.Size(); }\n"
                                "}\n"));
    ASSERT_STR_EQ(callers(&t, "FBox::Size"), "5>1, 6>1, 7>1, 7>1, 8>1, 9>1, 10>1, 11>1, 12>1, 13>1, 14>1");
    ASSERT_STR_EQ(callers(&t, "FWide::Size"), "13>2");
    close_tree(&t);
    PASS();
}

TEST(rules_calls_with_template_arguments) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "struct UObject { template <class T> bool IsA() const; };\n"
                                "struct UWorld : UObject {};\n"
                                "void Run(UObject *o, FMissing *m) {\n"
                                "    o->IsA<UWorld>();\n"
                                "    m->IsA<UWorld>();\n"
                                "    if (m->IsA<UWorld>() && m->IsA < 3) { m->IsA<UWorld>; }\n"
                                "}\n"));
    cbm_ref_query_t query = {.name = "UObject::IsA", .limit = 10};
    cbm_ref_result_t r;
    ASSERT_STR_EQ(callers(&t, "UObject::IsA"), "4>1, 5?, 6?");
    ASSERT_TRUE(cbm_refs_callers(t.refs, &query, &r));
    ASSERT_EQ(r.left_out, 2); /* named without a call */
    ASSERT_EQ(r.reason_count, 1);
    ASSERT_STR_EQ(r.reasons[0].text, "a type outside of the index");
    ASSERT_EQ(r.reasons[0].places, 2);
    cbm_ref_result_free(&r);
    close_tree(&t);
    PASS();
}

/* ---- macros ---- */

/* The argument becomes a member of what the macro writes in front of it. */
TEST(rules_an_argument_behind_a_dot) {
    static const source_t sources[] = {
        {"Main.cpp", "#include \"Check.h\"\n"
                     "bool AreEqual(int, int); bool IsTrue(bool);\n"
                     "TEST_CLASS(FMyTest) {\n"
                     "    TEST_METHOD(One) {\n"
                     "        ASSERT_THAT(AreEqual(1, 2));\n"
                     "        THROUGH(AreEqual(1, 2));\n"
                     "        Commands.Do(1).Do(2);\n"
                     "        PLAIN(AreEqual(1, 2));\n"
                     "        ASSERT_THAT(IsMissing(1));\n"
                     "        ASSERT_THAT(IsTrue(AreEqual(1, 2)));\n"
                     "    }\n"
                     "};\n"
                     "void Free() { UNKNOWN_OBJECT(IsTrue(1)); }\n"
                     "void Name() { NAME_OF(FAsserter, Count); NAME_OF(FAsserter, More); }\n"},
        {"Check.h", "struct FAsserter { bool AreEqual(int, int); int Count; };\n"
                    "struct FCommands { FCommands &Do(int); };\n"
                    "template <class T, class A> struct TTest { A Assert; FCommands Commands; };\n"
                    "#define TEST_CLASS(Name) struct Name : public TTest<Name, FAsserter>\n"
                    "#define TEST_METHOD(Name) void Name()\n"
                    "#define ASSERT_THAT(_a) if (!this->Assert._a) { return; }\n"
                    "#define THROUGH(_a) ASSERT_THAT(_a)\n"
                    "#define PLAIN(_a) (void)(_a)\n"
                    "#define UNKNOWN_OBJECT(_a) Nobody._a\n"
                    "#define NAME_OF(C, M) ((void)sizeof(((C *)0)->M), #M)\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 2));
    ASSERT_STR_EQ(callers(&t, "FAsserter::AreEqual"), "5>Check.h:1, 6>Check.h:1");
    ASSERT_STR_EQ(callers(&t, "AreEqual"), "5>Check.h:1, 6>Check.h:1, 8>2, 10>2");
    ASSERT_STR_EQ(callers(&t, "IsTrue"), "10?, 13?"); /* not the free function, though that one is visible */
    ASSERT_STR_EQ(callers(&t, "FCommands::Do"), "7>Check.h:2, 7>Check.h:2");
    ASSERT_STR_EQ(uses(&t, "FAsserter::Count"), "value 14>Check.h:1");
    close_tree(&t);
    PASS();
}

TEST(rules_a_macro_counts_only_where_it_is_defined) {
    static const source_t sources[] = {
        {"Main.cpp", "#include \"Platform.h\"\n"
                     "TCHAR Letter; bool Run(int *p) { check(p); return p == nullptr; }\n"},
        {"Platform.h", "typedef wchar_t TCHAR;\n"
                       "#include \"Hide.h\"\n"},
        {"Hide.h", "#define IS_UTF8 0\n"
                   "#if IS_UTF8\n"
                   "#define TCHAR SYSTEM_TCHAR\n"
                   "#endif\n"},
        {"Engine/Source/Runtime/Core/Public/Misc/Assert.h", "#define check(x) if (!(x)) { __debugbreak(); }\n"},
        {"ThirdParty/Parser.cpp", "struct FParser { bool check(int); bool Go() { return check(1); } };\n"
                                  "template <class T> struct TList {}; namespace check { struct FOne {}; }\n"
                                  "TList<check::FOne> List;\n"},
        {"ThirdParty/Old.h", "#define nullptr 0\n#define bool int\n"},
        {"Lonely.cpp", "int B = LIMIT;\n"},
        {"Limit.h", "#define LIMIT 1\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 8));
    ASSERT_STR_EQ(uses(&t, "TCHAR"), "type 2>Platform.h:1");
    ASSERT_STR_EQ(callers(&t, "check"), "macro 2>Engine/Source/Runtime/Core/Public/Misc/Assert.h:1, "
                                        "ThirdParty/Parser.cpp:1>ThirdParty/Parser.cpp:1");
    ASSERT_STR_EQ(uses(&t, "check::FOne"), "type ThirdParty/Parser.cpp:3>ThirdParty/Parser.cpp:2");
    ASSERT_STR_EQ(uses(&t, "nullptr"), "");
    ASSERT_STR_EQ(uses(&t, "bool"), "");
    ASSERT_NOT_NULL(strstr(gaps(&t, cbm_refs_uses, (cbm_ref_query_t){.name = "bool"}), "the language has a word"));
    cbm_ref_query_t query = {.name = "LIMIT", .limit = 10};
    cbm_ref_result_t r;
    ASSERT_TRUE(cbm_refs_uses(t.refs, &query, &r)); /* no #include leads to it */
    ASSERT_EQ(r.count, 1);
    ASSERT_TRUE(r.hits[0].likely);
    ASSERT_EQ(r.likely, 1);
    cbm_ref_result_free(&r);
    close_tree(&t);
    PASS();
}

/* ---- several symbols of one name ---- */

TEST(rules_each_definition_is_a_symbol_of_its_own) {
    static const source_t sources[] = {{"Main.cpp", "#include \"Platform.h\"\n#include \"Hash.h\"\n"
                                                    "int32 A; int32 B; unsigned C = GetHash(A) + GetHash(1.5f);\n"
                                                    "struct FKey; void Use(FKey *k);\n"},
                                       {"Platform.h", "typedef int int32;\nstruct FKey { int32 Id; };\n"},
                                       {"Lib/Types.h", "typedef long int32;\ntypedef void *FKey;\n"},
                                       {"Lib/Lib.cpp", "#include \"Types.h\"\nint32 D; FKey E;\n"},
                                       {"Hash.h", "unsigned GetHash(int);\nunsigned GetHash(float);\n"},
                                       {"Hash.cpp", "#include \"Hash.h\"\nunsigned GetHash(int Value) { return 1; }\n"},
                                       {"Name.h", "struct FName {};\nunsigned GetHash(const FName &Name);\n"},
                                       {"Name.cpp", "#include \"Name.h\"\n#include \"Hash.h\"\n"
                                                    "unsigned GetHash(const FName &) { return GetHash(1); }\n"
                                                    "unsigned F(FName a) { return GetHash(a); }\n"}};
    tree_t t;
    cbm_ref_query_t query = {.name = "int32", .limit = 100};
    cbm_ref_result_t r;
    ASSERT_TRUE(open_sources(&t, sources, 8));
    ASSERT_TRUE(cbm_refs_uses(t.refs, &query, &r));
    ASSERT_EQ(r.target_count, 2);
    ASSERT_STR_EQ(r.targets[0].symbol.path, "Lib/Types.h");
    ASSERT_EQ(r.targets[0].places, 1);
    ASSERT_STR_EQ(r.targets[1].symbol.path, "Platform.h");
    ASSERT_EQ(r.targets[1].places, 3);
    for (int i = 0; i < r.count; i++) { /* the declaration that is shown is the one that is meant */
        ASSERT_STR_EQ(r.hits[i].to->path, r.targets[r.hits[i].target].symbol.path);
    }
    cbm_ref_result_free(&r);
    query.only_target = 2;
    ASSERT_TRUE(cbm_refs_uses(t.refs, &query, &r));
    ASSERT_EQ(r.target_count, 1);
    ASSERT_EQ(r.total, 3);
    ASSERT_EQ(r.other, 3); /* two of them are the declarations */
    cbm_ref_result_free(&r);
    query.only_target = 0;
    query.declared_in = "Platform.h";
    ASSERT_TRUE(cbm_refs_uses(t.refs, &query, &r));
    ASSERT_EQ(r.target_count, 1);
    ASSERT_EQ(r.total, 3);
    cbm_ref_result_free(&r);
    /* A forward declaration belongs to the definition that its file means. */
    ASSERT_STR_EQ(targets(&t, "FKey"), "FKey Lib/Types.h:2, FKey Platform.h:2");
    ASSERT_STR_EQ(uses(&t, "FKey"), "type Lib/Lib.cpp:2>Lib/Types.h:2, type 4>Platform.h:2");
    /* Overloads of one header, with their definitions; those of another header are another symbol. */
    query = (cbm_ref_query_t){.name = "GetHash", .limit = 100};
    ASSERT_TRUE(cbm_refs_callers(t.refs, &query, &r));
    ASSERT_EQ(r.target_count, 2);
    ASSERT_EQ(r.targets[0].places, 3);
    ASSERT_EQ(r.targets[0].declarations, 3);
    ASSERT_EQ(r.targets[1].places, 1);
    ASSERT_EQ(r.targets[1].declarations, 2);
    cbm_ref_result_free(&r);
    close_tree(&t);
    PASS();
}

/* Two programs have an FString; that of the engine has its name from a macro. */
TEST(rules_constructors_of_the_class_that_is_visible) {
    static const source_t sources[] = {{"Main.cpp", "#include \"Wide.h\"\n"
                                                    "void A() { FString(1); FString b(2); new FString(3); }\n"},
                                       {"Wide.h", "#define STRING_CLASS FString\n"
                                                  "#include \"Text.inl\"\n"
                                                  "#undef STRING_CLASS\n"},
                                       {"Text.inl", "class STRING_CLASS {\n"
                                                    "public:\n"
                                                    "    STRING_CLASS(int a);\n"
                                                    "};\n"},
                                       {"Tool/Tool.cpp", "struct FString { FString(int); };\n"
                                                         "void B() { FString(4); }\n"},
                                       {"Copy/Copy.h", "struct FString { FString(int); FString(); };\n"},
                                       {"Optional.h", "template <class T> struct TOptional { TOptional(); };\n"},
                                       {"Special.h",
                                        "#include \"Optional.h\"\n"
                                        "template <class T> struct TBox {};\n"
                                        "template <class T> struct TOptional<TBox<T>> { TOptional(); };\n"
                                        "void C() { TOptional<int>(); TOptional<int> a; TOptional<TBox<int>>(); }\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 7));
    ASSERT_STR_EQ(callers(&t, "FString::FString"),
                  "construct 2>Text.inl:3, construct 2>Text.inl:3, construct 2>Text.inl:3, "
                  "construct Tool/Tool.cpp:2>Tool/Tool.cpp:1");
    cbm_ref_query_t query = {.name = "FString::FString", .declared_in = "Tool/"};
    ASSERT_STR_EQ(ask_with(&t, cbm_refs_callers, query), "construct Tool/Tool.cpp:2>Tool/Tool.cpp:1");
    ASSERT_STR_EQ(callers(&t, "TOptional::TOptional"), "construct Special.h:4>Optional.h:1, "
                                                       "construct Special.h:4>Optional.h:1, "
                                                       "construct Special.h:4>Special.h:3");
    close_tree(&t);
    PASS();
}

/* ---- limits ---- */

/* The time, the memory and the wish to stop are looked at between places, not only between files. */
TEST(rules_limits_within_one_file) {
    enum { CALLS = 40000, LINE = 32 };
    char *text = malloc((size_t)CALLS * LINE + CBM_SZ_1K);
    ASSERT_NOT_NULL(text);
    size_t len =
        (size_t)sprintf(text, "struct V { bool operator==(V) const; int f(int); }; V Make(int);\nvoid Run(V a) {\n");
    for (int i = 0; i < CALLS; i++) {
        len += (size_t)sprintf(text + len, "a.f(%d); a == Make(%d);\n", i, i);
    }
    snprintf(text + len, CBM_SZ_1K, "}\n");
    static const char *const names[] = {"V::f", "V::operator=="};
    static const char *const reasons[] = {"stopped before the end: it took too much memory",
                                          "stopped before the end: the time is up", ""};
    volatile long cancelled = 1;
    for (int n = 0; n < 2; n++) { /* each with new threads, that have no memory yet */
        tree_t t;
        ASSERT_TRUE(open_source(&t, text));
        for (int k = 0; k < 4; k++) { /* memory, time, cancelled, no limit */
            cbm_ref_query_t query = {.name = names[n],
                                     .limit = 1,
                                     .memory_limit_mb = k == 0 ? -1 : 0,
                                     .time_limit_ms = k == 1,
                                     .cancelled = k == 2 ? &cancelled : NULL};
            cbm_ref_result_t r;
            ASSERT_TRUE(cbm_refs_callers(t.refs, &query, &r));
            if (k < 3) {
                ASSERT_LT(r.total, CALLS);
                ASSERT_TRUE(r.incomplete);
                ASSERT_NOT_NULL(strstr(r.incomplete_reason, reasons[k > 1 ? 1 : k]));
            } else { /* what was cut short before does no harm */
                ASSERT_EQ(r.total, CALLS);
            }
            cbm_ref_result_free(&r);
        }
        close_tree(&t);
    }
    free(text);
    PASS();
}

/* An operator after another question gives what it gives alone. */
TEST(rules_an_answer_does_not_depend_on_the_one_before) {
    static const char text[] =
        "struct A { int Get(); int Get(int) const; int &operator[](int); int &operator[](char) const; };\n"
        "struct B { A x; A &Pick(); const A &Pick(int); };\n"
        "void Run(B b, const B &c) { b.Pick()[1]; b.Pick(1)['a']; c.x['b']; b.x[2]; b.Pick(1).Get(3); }\n";
    static const char *const names[] = {"A::operator[]", "B::Pick", "A::Get", "A::operator[]", "A::Get"};
    char first[CBM_SZ_1K];
    tree_t t;
    ASSERT_TRUE(open_source(&t, text));
    snprintf(first, sizeof(first), "%s", callers(&t, "A::operator[]"));
    ASSERT_STR_EQ(first, "3>1, 3>1, 3>1, 3>1");
    ASSERT_STR_EQ(callers(&t, "B::Pick"), "3>2, 3>2, 3>2");
    for (int i = 0; i < 5; i++) {
        callers(&t, names[i]);
    }
    ASSERT_STR_EQ(callers(&t, "A::operator[]"), first);
    close_tree(&t);
    PASS();
}

/* ---- macros by their includes ---- */

TEST(rules_a_macro_is_the_one_of_the_includes) {
    static const source_t sources[] = {{"Main.cpp", "#include \"Near.h\"\n"
                                                    "int A = VALUE;\n"},
                                       {"Other.cpp", "#include \"Far.h\"\n"
                                                     "int B = VALUE;\n"},
                                       {"Near.h", "#define VALUE 1\n"},
                                       {"Far.h", "\n#define VALUE 2\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 4));
    ASSERT_STR_EQ(uses(&t, "VALUE"), "macro 2>Near.h:1, macro Other.cpp:2>Far.h:2");
    cbm_ref_query_t query = {.name = "VALUE", .declared_in = "Far.h"};
    ASSERT_STR_EQ(ask_with(&t, cbm_refs_uses, query), "macro Other.cpp:2>Far.h:2");
    close_tree(&t);
    PASS();
}

TEST(rules_a_default_and_a_dead_branch_give_way) {
    static const source_t sources[] = {{"Main.cpp", "#include \"Real.h\"\n"
                                                    "#include \"Default.h\"\n"
                                                    "int A = VALUE + OTHER;\n"},
                                       {"Default.h", "#ifndef VALUE\n"
                                                     "#define VALUE 0\n"
                                                     "#endif\n"
                                                     "#if 0\n"
                                                     "#define OTHER 1\n"
                                                     "#else\n"
                                                     "#define OTHER 2\n"
                                                     "#endif\n"},
                                       {"Real.h", "#define VALUE 1\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 3));
    ASSERT_STR_EQ(uses(&t, "VALUE"), "macro Default.h:1>Default.h:2, macro 3>Real.h:1");
    ASSERT_STR_EQ(uses(&t, "OTHER"), "macro 3>Default.h:7");
    close_tree(&t);
    PASS();
}

/* A #define somewhere does not turn every function of its name into a macro: they are two targets. */
TEST(rules_a_macro_and_a_function_of_one_name) {
    static const source_t sources[] = {{"Main.cpp", "int Probe(int a);\n"
                                                    "int A() { return Probe(1); }\n"},
                                       {"Macro.cpp", "#define Probe(x) (x)\n"
                                                     "int B() { return Probe(1); }\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 2));
    ASSERT_STR_EQ(targets(&t, "Probe"), "Probe Macro.cpp:1, Probe 1");
    ASSERT_STR_EQ(callers(&t, "Probe"), "macro Macro.cpp:2>Macro.cpp:1, 2>1");
    cbm_ref_query_t query = {.name = "Probe", .kinds = 1u << CBM_SYM_FUNCTION};
    ASSERT_STR_EQ(ask_with(&t, cbm_refs_callers, query), "2>1");
    query.kinds = 1u << CBM_SYM_MACRO;
    ASSERT_STR_EQ(ask_with(&t, cbm_refs_callers, query), "macro Macro.cpp:2>Macro.cpp:1");
    close_tree(&t);
    PASS();
}

TEST(rules_a_macro_behind_a_dot) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "struct FEvent { void Internal(void *o, void (*f)()); };\n"
                                "#define BindTo(o, f) Internal(o, f)\n"
                                "struct A { FEvent Event; void Go(); void Run(); };\n"
                                "void A::Run() { Event.BindTo(this, &A::Go); }\n"));
    ASSERT_STR_EQ(uses(&t, "BindTo"), "macro 4>2");
    ASSERT_STR_EQ(uses(&t, "A::Go"), "named 4>3");
    close_tree(&t);
    PASS();
}

/* The scanner takes these words for keywords, so they are no names in the index. */
TEST(rules_macros_that_the_scanner_takes_for_keywords) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "#define FORCEINLINE __forceinline\n"
                                "#define FORCENOINLINE __declspec(noinline)\n"
                                "FORCEINLINE int A() { return 1; }\n"
                                "FORCENOINLINE int B() { return 1; }\n"));
    ASSERT_STR_EQ(uses(&t, "FORCEINLINE"), "macro 3>1");
    ASSERT_STR_EQ(uses(&t, "FORCENOINLINE"), "macro 4>2");
    close_tree(&t);
    PASS();
}

/* ---- overrides ---- */

TEST(rules_only_virtual_functions_with_the_same_parameters_override) {
    tree_t t;
    ASSERT_TRUE(open_source(&t,
                            "struct A { virtual void f(int a); void g(); virtual void h(); virtual int c() const; };\n"
                            "struct B : A { void f(int b) override; void g(); };\n"
                            "struct C : B {\n"
                            "    void f(float a);\n"
                            "    static void h();\n"
                            "    int c();\n"
                            "};\n"
                            "struct D : B {\n"
                            "    void f(int);\n"
                            "    void h();\n"
                            "    int c() const;\n"
                            "};\n"
                            "struct E { void f(int a); };\n"));
    ASSERT_STR_EQ(overriders(&t, "A::f"), "2, 9");
    ASSERT_STR_EQ(overriders(&t, "A::g"), "");
    ASSERT_STR_EQ(overriders(&t, "A::h"), "10");
    ASSERT_STR_EQ(overriders(&t, "A::c"), "11");
    ASSERT_STR_EQ(ask_with(&t, cbm_refs_overridden, (cbm_ref_query_t){.name = "D::f"}), "2, 1");
    ASSERT_STR_EQ(ask_with(&t, cbm_refs_overridden, (cbm_ref_query_t){.name = "C::f"}), "");
    close_tree(&t);
    PASS();
}

TEST(rules_overrides_of_destructors_and_overloads) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "struct A { virtual ~A(); virtual void f(int); virtual void f(float); };\n"
                                "struct B : A { ~B(); void f(float) override; };\n"
                                "struct C { ~C(); };\n"
                                "struct D : C { ~D(); };\n"));
    ASSERT_STR_EQ(overriders(&t, "A::~A"), "2");
    ASSERT_STR_EQ(overriders(&t, "C::~C"), "");
    ASSERT_STR_EQ(overriders(&t, "A::f"), "2");
    close_tree(&t);
    PASS();
}

TEST(rules_overrides_through_templates_and_aliases) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "struct A { virtual void f(int); };\n"
                                "template <class T> struct TMid : T { virtual void g(T *); };\n"
                                "typedef TMid<A> FMid;\n"
                                "struct B : FMid {\n"
                                "    void f(int) override;\n"
                                "    void g(A *) override;\n"
                                "};\n"
                                "struct X {};\n"
                                "struct C : TMid<X> {\n"
                                "    void f(int);\n"
                                "    void g(A *);\n"
                                "};\n"));
    ASSERT_STR_EQ(overriders(&t, "A::f"), "5");
    ASSERT_STR_EQ(gaps(&t, cbm_refs_overriders, (cbm_ref_query_t){.name = "A::f"}), "");
    close_tree(&t);
    PASS();
}

/* ---- operators ---- */

static const char operators_cpp[] =
    "struct V { bool operator==(const V &) const; V operator+(const V &) const; V operator-() const;\n"
    "    V &operator+=(const V &);\n"
    "    int &operator[](int);\n"
    "    bool operator!() const; };\n"
    "bool operator!=(const V &, const V &);\n"
    "struct FArchive {};\n"
    "FArchive &operator<<(FArchive &, V &);\n"
    "FArchive &operator<<(FArchive &, int &);\n"
    "struct P { V *operator->() const; V &operator*() const; };\n"
    "void Run(V a, V b, P p, FArchive &Ar, int i) {\n"
    "    a == b;\n"
    "    a != b;\n"
    "    Ar << a << i;\n"
    "    a[1] = -i;\n"
    "    b = -a;\n"
    "    (*p)[2];\n"
    "    p->operator!();\n"
    "    i == 1;\n"
    "    a += b + a;\n"
    "    if (!a) { i = 2 * i; }\n"
    "    Unknown == b;\n"
    "}\n";

TEST(rules_calls_of_operators) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, operators_cpp));
    ASSERT_STR_EQ(callers(&t, "V::operator=="), "11>1");
    ASSERT_STR_EQ(callers(&t, "operator!="), "12>5");
    ASSERT_STR_EQ(callers(&t, "operator<<"), "13>7, 13>8");
    ASSERT_STR_EQ(callers(&t, "operator<<(V)"), "13>7");
    ASSERT_STR_EQ(callers(&t, "operator << (FArchive &, int &)"), "13>8");
    ASSERT_STR_EQ(callers(&t, "V::operator[]"), "14>3, 16>3");
    ASSERT_STR_EQ(callers(&t, "V::operator-"), "15>1");
    ASSERT_STR_EQ(callers(&t, "V::operator+"), "19>1");
    ASSERT_STR_EQ(callers(&t, "V::operator+="), "19>2");
    ASSERT_STR_EQ(callers(&t, "P::operator*"), "16>9");
    ASSERT_STR_EQ(callers(&t, "P::operator->"), "17>9");
    ASSERT_NOT_NULL(strstr(gaps(&t, cbm_refs_callers, (cbm_ref_query_t){.name = "V::operator=="}),
                           "1 places with this operator sign have operands of unknown type"));
    close_tree(&t);
    PASS();
}

/* Of a function they are counted, and listed on demand. */
/* Signs that look like one of these operators, but belong to a declaration or to the language itself. */
TEST(rules_signs_that_call_nothing) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "struct V { V() = default; V(const V &) = delete; V &operator=(const V &);\n"
                                "    virtual V Get() = 0; };\n"
                                "template <typename L, typename R> bool operator==(const L &, const R &);\n"
                                "template <typename L, typename R> bool operator>(const L &, const R &);\n"
                                "template <typename T> void Pass(T Value);\n"
                                "enum class EA { Type, B }; namespace NA { enum Type { X }; } namespace NB { enum Type { Y }; }\n"
                                "V operator|(NA::Type, NA::Type);\n"
                                "struct W {};\n"
                                "void Run(V &v, EA a, NA::Type x, NB::Type y, W w, int n, W *p) {\n"
                                "    v = v; bool b = a == EA::B; b = n > 1; b = p == nullptr;\n"
                                "    x | x;\n"
                                "    y | y;\n"
                                "    b = w == w;\n"
                                "    b = w > n;\n"
                                "}\n"));
    ASSERT_STR_EQ(callers(&t, "V::operator="), "10>1");
    ASSERT_STR_EQ(callers(&t, "operator=="), "13>3");
    ASSERT_STR_EQ(callers(&t, "operator>"), "14>4");
    ASSERT_STR_EQ(callers(&t, "operator|"), "11>7");
    close_tree(&t);
    PASS();
}

/* A header of ours can have the name of one of the system: a library that includes that one gets nothing from us. */
TEST(rules_headers_of_the_system) {
    tree_t t;
    source_t sources[] = {{"Main.cpp", "#include \"Regex.h\"\nvoid Run() { check(1); }\n"},
                          {"Engine/Source/Runtime/Core/Public/Regex.h", "#define check(expr) { (expr); }\n"},
                          {"ThirdParty/lib/own.cpp", "#include <regex.h>\nvoid Own() { check(1); }\n"},
                          {"ThirdParty/lib/ours.cpp", "#include \"Regex.h\"\nvoid Ours() { check(1); }\n"}};
    ASSERT_TRUE(open_sources(&t, sources, 4));
    cbm_ref_query_t query = {.name = "check", .limit = 100};
    cbm_ref_result_t r;
    ASSERT_TRUE(cbm_refs_uses(t.refs, &query, &r));
    int exact = 0;
    for (int i = 0; i < r.count; i++) {
        bool sure = r.hits[i].certainty == CBM_REF_EXACT && !r.hits[i].likely;
        ASSERT_FALSE(sure && strstr(r.hits[i].path, "own.cpp"));
        exact += sure;
    }
    ASSERT_EQ(exact, 2);
    cbm_ref_result_free(&r);
    close_tree(&t);
    PASS();
}

/* '(' behind the name of a function is the usual call, and nothing that has to be reported. */
TEST(rules_calls_of_objects) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "struct F { int operator()(int) const; };\n"
                                "struct A { F Go; }; struct B { int Go(int); }; int Plain(int);\n"
                                "void Run(A a, B b, F f) {\n"
                                "    a.Go(1);\n"
                                "    b.Go(1);\n"
                                "    f(Plain(1));\n"
                                "    F Plain; Plain(1);\n"
                                "}\n"));
    ASSERT_STR_EQ(callers(&t, "F::operator()"), "4>1, 6>1, 7>1");
    ASSERT_NULL(strstr(gaps(&t, cbm_refs_callers, (cbm_ref_query_t){.name = "F::operator()"}), "unknown type"));
    close_tree(&t);
    PASS();
}

TEST(rules_operators_among_the_callees) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "struct V { bool operator==(const V &) const; };\n"
                                "void Go();\n"
                                "void Run(V a, V b) { a == b; Go(); }\n"));
    cbm_ref_query_t query = {.name = "Run"};
    ASSERT_STR_EQ(ask_with(&t, cbm_refs_callees, query), "3>2");
    ASSERT_NOT_NULL(strstr(gaps(&t, cbm_refs_callees, query), "1 calls of operators are left out"));
    query.operators = true;
    ASSERT_STR_EQ(ask_with(&t, cbm_refs_callees, query), "3>1, 3>2");
    close_tree(&t);
    PASS();
}

TEST(rules_operators_in_chains) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "struct V { bool operator==(const V &) const; };\n"
                                "void Leaf();\n"
                                "bool V::operator==(const V &) const { Leaf(); return true; }\n"
                                "void Run(V a, V b) { a == b; }\n"
                                "void Top() { Run(V(), V()); }\n"));
    cbm_ref_query_t query = {.name = "V::operator==", .limit = 100};
    cbm_ref_result_t r;
    ASSERT_TRUE(cbm_refs_chain(t.refs, &query, 3, false, &r));
    ASSERT_EQ(r.count, 2);
    cbm_ref_result_free(&r);
    query.name = "Leaf"; /* each operator takes a look at all files, so on the way it is only counted */
    ASSERT_TRUE(cbm_refs_chain(t.refs, &query, 3, false, &r));
    ASSERT_EQ(r.count, 1);
    ASSERT_NOT_NULL(strstr(r.incomplete_reason, "who calls 1 operators on the way was not looked for"));
    cbm_ref_result_free(&r);
    close_tree(&t);
    PASS();
}

/* "==" and "!=" are one token: the source tells them apart, so it has to be as it was. */
TEST(rules_operators_need_the_source) {
    tree_t t;
    char path[CBM_SZ_2K];
    ASSERT_TRUE(open_source(&t, "struct V { bool operator==(const V &) const; bool operator!=(const V &) const; };\n"
                                "void Run(V a, V b) { a == b; }\n"));
    snprintf(path, sizeof(path), "%s/Main.cpp", t.root);
    th_write_file(path, "// changed\n");
    ASSERT_STR_EQ(callers(&t, "V::operator=="), "");
    ASSERT_NOT_NULL(strstr(gaps(&t, cbm_refs_callers, (cbm_ref_query_t){.name = "V::operator=="}),
                           "1 places are in files that have changed"));
    close_tree(&t);
    PASS();
}

/* ---- which overload ---- */

TEST(rules_overloads_by_type) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "struct FName { FName(const wchar_t *); };\n"
                                "struct FBase {}; struct FMore : FBase {};\n"
                                "enum EPlain { One }; enum class EStrong { Two };\n"
                                "void f(int); void f(float);\n"
                                "void f(const FName &);\n"
                                "void f(FBase *);\n"
                                "void f(EStrong);\n"
                                "void Run(FMore *m, EPlain e) {\n"
                                "    f(1);\n"
                                "    f(L\"x\");\n"
                                "    f(m);\n"
                                "    f(e);\n"
                                "    f(EStrong::Two);\n"
                                "}\n"));
    ASSERT_STR_EQ(callers(&t, "f"), "9>4, 10>5, 11>6, 12>4, 13>7");
    close_tree(&t);
    PASS();
}

TEST(rules_overloads_by_const_and_by_place) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "struct T {\n"
                                "    int *Get();\n"
                                "    const int *Get() const;\n"
                                "};\n"
                                "T Make();\n"
                                "void f(const T &);\n"
                                "void f(T &&);\n"
                                "struct U {\n"
                                "    T Own; mutable T Loose;\n"
                                "    void Go() const { Own.Get(); Loose.Get(); }\n"
                                "    void Went() { Own.Get(); }\n"
                                "};\n"
                                "void Run(const T &a, T b) { a.Get(); f(b);\n"
                                "    f(Make());\n"
                                "}\n"));
    ASSERT_STR_EQ(callers(&t, "T::Get"), "10>3, 10>2, 11>2, 13>3");
    ASSERT_STR_EQ(callers(&t, "f"), "13>6, 14>7");
    close_tree(&t);
    PASS();
}

TEST(rules_specializations_by_type_and_number) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "template <class T, int N> struct TVec { void Any(); };\n"
                                "template <> struct TVec<float, 3> { void Three(); };\n"
                                "template <> struct TVec<float, 4> { void Four(); };\n"
                                "template <class T> struct TVec<T, 2> { void Two(); };\n"
                                "typedef TVec<float, 3> FVec3;\n"
                                "void Run(FVec3 a, TVec<float, 4> b, TVec<int, 2> c, TVec<int, 5> d) {\n"
                                "    a.Three();\n"
                                "    b.Four();\n"
                                "    c.Two();\n"
                                "    d.Any();\n"
                                "}\n"));
    ASSERT_STR_EQ(callers(&t, "TVec::Three"), "7>2");
    ASSERT_STR_EQ(callers(&t, "TVec::Four"), "8>3");
    ASSERT_STR_EQ(callers(&t, "TVec::Two"), "9>4");
    ASSERT_STR_EQ(callers(&t, "TVec::Any"), "10>1");
    close_tree(&t);
    PASS();
}

TEST(rules_results_of_lambdas_and_own_aliases) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "typedef struct A A;\n"
                                "struct A { void Go(); };\n"
                                "void Run() {\n"
                                "    auto Make = [](int i) { return A(); };\n"
                                "    Make(1).Go();\n"
                                "}\n"
                                "void More(A *a) { a->Go(); }\n"));
    ASSERT_STR_EQ(callers(&t, "A::Go"), "5>2, 7>2");
    close_tree(&t);
    PASS();
}

/* ---- constructors and destructors ---- */

TEST(rules_constructors_behind_declarations) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "struct FLock {\n"
                                "    FLock(int *p);\n"
                                "    FLock();\n"
                                "};\n"
                                "typedef FLock FOther;\n"
                                "FLock Global(0);\n"
                                "void Run(int *p) {\n"
                                "    FLock Lock(p);\n"
                                "    FLock Same{p};\n"
                                "    FLock Plain;\n"
                                "    FOther Alias(p);\n"
                                "    FLock Function();\n"
                                "    FLock *Pointer; FLock &Ref = Lock;\n"
                                "    new FLock; new FLock(p);\n"
                                "    static const FLock Kept(p);\n"
                                "}\n"));
    ASSERT_STR_EQ(callers(&t, "FLock::FLock"), "construct 6>2, construct 8>2, construct 9>2, construct 10>3, "
                                               "construct 11>2, construct 14>3, construct 14>2, construct 15>2");
    ASSERT_NOT_NULL(strstr(gaps(&t, cbm_refs_callers, (cbm_ref_query_t){.name = "FLock::FLock"}), "implicit"));
    close_tree(&t);
    PASS();
}

TEST(rules_constructors_of_members_and_bases) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "struct FPart {\n"
                                "    FPart(int a);\n"
                                "    FPart(int a, int b);\n"
                                "};\n"
                                "struct UBase { UBase(int a); };\n"
                                "struct UThing : UBase {\n"
                                "    typedef UBase Super;\n"
                                "    UThing();\n"
                                "    UThing(int a) : UBase(a), Part(a) {}\n"
                                "    FPart Part; FPart More{1};\n"
                                "};\n"
                                "UThing::UThing()\n"
                                "    : Super(1)\n"
                                "    , Part(1, 2) {}\n"));
    ASSERT_STR_EQ(callers(&t, "FPart::FPart"), "construct 9>2, construct 10>2, construct 14>3");
    ASSERT_STR_EQ(callers(&t, "UBase::UBase"), "construct 9>5, construct 13>5");
    close_tree(&t);
    PASS();
}

TEST(rules_functions_that_make_an_object) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "template <class T> T *MakeShared(int a);\n"
                                "template <class T> T *Lookup(int a);\n"
                                "struct FThing { FThing(int a); };\n"
                                "struct FNone { int a; };\n"
                                "void Run() { MakeShared<FThing>(1); }\n"
                                "void Find() { Lookup<FThing>(1); }\n"
                                "void Bare() { FNone n{}; }\n"));
    ASSERT_STR_EQ(callers(&t, "FThing::FThing"), "construct 5>3");
    ASSERT_STR_EQ(callers(&t, "FNone"), "construct 7>4"); /* no constructor is written: the class stands for it */
    ASSERT_STR_EQ(uses(&t, "FThing"), "type 5>3, type 6>3");
    close_tree(&t);
    PASS();
}

TEST(rules_a_destructor_is_no_constructor) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "struct A { A(); ~A(); };\n"
                                "A::~A() {}\n"
                                "void Run(A *p) { p->~A(); }\n"
                                "int Flip(int A) { return ~A; }\n"));
    ASSERT_STR_EQ(callers(&t, "A::A"), "");
    ASSERT_STR_EQ(callers(&t, "A::~A"), "3>1");
    close_tree(&t);
    PASS();
}

/* ---- names that a class has from somewhere else ---- */

TEST(rules_names_of_base_classes_and_aliases) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "struct A { int Get(); A(); };\n"
                                "struct B : A {};\n"
                                "struct C : B {};\n"
                                "typedef C D;\n"
                                "struct E : A { int Get(); };\n"
                                "void Run(C *c, E *e) { c->Get(); e->Get(); }\n"));
    ASSERT_STR_EQ(targets(&t, "C::Get"), "A::Get 1");
    ASSERT_STR_EQ(targets(&t, "D::Get"), "A::Get 1");
    ASSERT_STR_EQ(targets(&t, "E::Get"), "E::Get 5");
    ASSERT_STR_EQ(targets(&t, "C::Nothing"), "");
    ASSERT_STR_EQ(callers(&t, "D::Get"), "6>1");
    close_tree(&t);
    PASS();
}

/* FString and FAnsiString are one text that is included twice, with the name of the class as a macro. */
TEST(rules_classes_that_share_their_text) {
    static const source_t sources[] = {{"Main.cpp", "#include \"Wide.h\"\n"
                                                    "#include \"Thin.h\"\n"
                                                    "int A(FWide &w) { return w.Len(); }\n"
                                                    "int B(FThin &w) { return w.Len(); }\n"
                                                    "void C() { FWide w(1); }\n"
                                                    "void D() { FThin w(1); }\n"},
                                       {"Wide.h", "#define STRING_CLASS FWide\n"
                                                  "#include \"Text.inl\"\n"
                                                  "#undef STRING_CLASS\n"},
                                       {"Thin.h", "#define STRING_CLASS FThin\n"
                                                  "#include \"Text.inl\"\n"
                                                  "#undef STRING_CLASS\n"},
                                       {"Text.inl", "class STRING_CLASS {\n"
                                                    "public:\n"
                                                    "    STRING_CLASS(int a);\n"
                                                    "    int Len();\n"
                                                    "};\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 4));
    ASSERT_STR_EQ(targets(&t, "FWide::Len"), "FWide::Len Text.inl:4");
    ASSERT_STR_EQ(callers(&t, "FWide::Len"), "3>Text.inl:4");
    ASSERT_STR_EQ(callers(&t, "FThin::Len"), "4>Text.inl:4");
    ASSERT_STR_EQ(callers(&t, "FWide::FWide"), "construct 5>Text.inl:3");
    ASSERT_STR_EQ(callers(&t, "FThin::FThin"), "construct 6>Text.inl:3");
    close_tree(&t);
    PASS();
}

/* ---- what Unreal's header tool writes ---- */

TEST(rules_functions_whose_body_is_generated) {
    static const source_t sources[] = {{"Main.cpp", "#include \"Thing.h\"\n"
                                                    "bool AThing::ServerGo_Validate(int a) { return true; }\n"
                                                    "void AThing::ServerGo_Implementation(int a) { Last(); }\n"
                                                    "void AMore::Event_Implementation() {}\n"
                                                    "void Run(AThing *t) {\n"
                                                    "    t->ServerGo(1);\n"
                                                    "    t->Event();\n"
                                                    "}\n"},
                                       {"Thing.h", "void Last();\n"
                                                   "UCLASS()\n"
                                                   "class AThing {\n"
                                                   "    GENERATED_BODY()\n"
                                                   "public:\n"
                                                   "    UFUNCTION(Server, Reliable, WithValidation)\n"
                                                   "    void ServerGo(int a);\n"
                                                   "    UFUNCTION(BlueprintNativeEvent)\n"
                                                   "    void Event();\n"
                                                   "    virtual void Event_Implementation();\n"
                                                   "};\n"
                                                   "UCLASS()\n"
                                                   "class AMore : public AThing {\n"
                                                   "    GENERATED_BODY()\n"
                                                   "    virtual void Event_Implementation() override;\n"
                                                   "};\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 2));
    ASSERT_STR_EQ(callers(&t, "AThing::ServerGo"), "6>Thing.h:7");
    ASSERT_STR_EQ(callers(&t, "AThing::ServerGo_Implementation"), "Thing.h:7>3");
    ASSERT_STR_EQ(callers(&t, "AMore::Event_Implementation"), "Thing.h:9^>4");
    ASSERT_STR_EQ(ask_with(&t, cbm_refs_callees, (cbm_ref_query_t){.name = "AThing::ServerGo"}),
                  "Thing.h:7>3, Thing.h:7>2");
    cbm_ref_query_t query = {.name = "Last", .limit = 100};
    cbm_ref_result_t r;
    ASSERT_TRUE(cbm_refs_chain(t.refs, &query, 5, false, &r));
    ASSERT_EQ(r.count, 3);
    ASSERT_STR_EQ(r.hits[0].around->name, "ServerGo_Implementation");
    ASSERT_STR_EQ(r.hits[1].around->name, "ServerGo");
    ASSERT_STR_EQ(r.hits[2].around->name, "Run");
    cbm_ref_result_free(&r);
    query.name = "Run";
    ASSERT_TRUE(cbm_refs_chain(t.refs, &query, 5, true, &r));
    ASSERT_EQ(r.count, 6); /* ServerGo, Event, what they run, Last */
    cbm_ref_result_free(&r);
    close_tree(&t);
    PASS();
}

TEST(rules_functions_that_are_generated) {
    static const source_t sources[] = {{"Main.cpp", "#include \"Look.h\"\n"
                                                    "void Run(UObject *o) {\n"
                                                    "    ILook::Execute_OnLook(o, 1);\n"
                                                    "    ULook::StaticClass();\n"
                                                    "}\n"},
                                       {"Look.h", "UINTERFACE()\n"
                                                  "class ULook : public UInterface { GENERATED_BODY() };\n"
                                                  "class ILook {\n"
                                                  "    GENERATED_BODY()\n"
                                                  "public:\n"
                                                  "    UFUNCTION(BlueprintImplementableEvent)\n"
                                                  "    void OnLook(int a);\n"
                                                  "};\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 2));
    ASSERT_STR_EQ(callers(&t, "ILook::OnLook"), "3>Look.h:3");
    ASSERT_STR_EQ(callers(&t, "ILook::Execute_OnLook"), "3>Look.h:3");
    ASSERT_STR_EQ(targets(&t, "ULook::StaticClass"), "ULook::StaticClass Look.h:2");
    ASSERT_STR_EQ(callers(&t, "ULook::StaticClass"), "4>Look.h:2");
    close_tree(&t);
    PASS();
}

TEST(rules_includes_without_a_name_and_by_a_macro) {
    static const source_t sources[] = {{"Main.cpp", "#include \"\"\n"
                                                    "#include <>\n"
                                                    "#include\n"
                                                    "#include BY_NAME(Look)\n"
                                                    "#include PLAIN\n"
                                                    "#if NEWER(5, 1)\n"
                                                    "#endif\n"
                                                    "#include \"Look.h\"\n"
                                                    "void Run() { Look(); }\n"},
                                       {"Look.h", "#define BY_NAME(a) #a\n"
                                                  "#define PLAIN \"x.h\"\n"
                                                  "#define NEWER(a, b) 1\n"
                                                  "void Look();\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 2));
    ASSERT_STR_EQ(callers(&t, "Look"), "9>Look.h:4");
    ASSERT_STR_EQ(callers(&t, "BY_NAME"), "macro 4>Look.h:1");
    ASSERT_STR_EQ(callers(&t, "NEWER"), "macro 6>Look.h:3");
    ASSERT_STR_EQ(uses(&t, "PLAIN"), "macro 5>Look.h:2");
    close_tree(&t);
    PASS();
}

TEST(rules_constructors_in_lambdas_labels_and_macros) {
    static const source_t sources[] = {{"Main.cpp", "struct FLock { FLock(int); };\n"
                                                    "struct FCommand { FCommand(void (*)()); };\n"
                                                    "static FCommand Dump([]() {\n"
                                                    "    FLock Lock(1);\n"
                                                    "});\n"
                                                    "void Run(int a) {\n"
                                                    "    if (a) { goto Done; }\n"
                                                    "Done:\n"
                                                    "    FLock Lock(2);\n"
                                                    "}\n"
                                                    "#define WITH_LOCK(a) FLock Lock(a); static FLock Other(a)\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 1));
    ASSERT_STR_EQ(callers(&t, "FLock::FLock"), "construct 4>1, construct 9>1, construct 11>1, construct 11>1");
    ASSERT_STR_EQ(callers(&t, "FCommand::FCommand"), "construct 3>2");
    close_tree(&t);
    PASS();
}

TEST(rules_one_name_in_several_programs) {
    static const source_t sources[] = {{"Main.cpp", "#include \"Core.h\"\n"
                                                    "void Run() { FMath::Min(1); Load(); }\n"},
                                       {"Core.h", "struct FBaseMath { static int Min(int); };\n"
                                                  "struct FMath : FBaseMath {};\n"
                                                  "void Load();\n"},
                                       {"Tool/Tool.cpp", "struct FMath { static int Min(int); };\n"
                                                         "struct Load {};\n"
                                                         "void Work() { FMath::Min(2); Load Now; }\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 3));
    ASSERT_STR_EQ(targets(&t, "FMath::Min"), "FMath::Min Tool/Tool.cpp:1, FBaseMath::Min Core.h:1");
    ASSERT_STR_EQ(callers(&t, "FBaseMath::Min"), "2>Core.h:1");
    cbm_ref_query_t query = {.name = "Load", .limit = 10};
    cbm_ref_result_t r;
    ASSERT_TRUE(cbm_refs_uses(t.refs, &query, &r)); /* a function and a type */
    ASSERT_EQ(r.target_count, 2);
    ASSERT_EQ(r.targets[0].places, 1);
    ASSERT_EQ(r.targets[1].places, 1);
    cbm_ref_result_free(&r);
    close_tree(&t);
    PASS();
}

TEST(rules_writes_of_a_value) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "struct A {\n"
                                "    int x = 0, y[4];\n"
                                "    A() : x(1) { x = 2; }\n"
                                "    void Run(A *a, int b) {\n"
                                "        a->x += 3;\n"
                                "        ++a->x;\n"
                                "        x++;\n"
                                "        b = x;\n"
                                "        if (x == b) { Take(x); }\n"
                                "        this->x = b;\n"
                                "        y[x] = 5;\n"
                                "    }\n"
                                "    void Take(int);\n"
                                "};\n"));
    cbm_ref_query_t query = {.name = "A::x", .limit = 100, .writes = true};
    cbm_ref_result_t r;
    ASSERT_TRUE(cbm_refs_uses(t.refs, &query, &r));
    ASSERT_STR_EQ(print_links(&t, &r), "value 3>2, value 3>2, value 5>2, value 6>2, value 7>2, value 10>2");
    ASSERT_EQ(r.left_out, 4); /* the reads */
    ASSERT_TRUE(r.incomplete);
    cbm_ref_result_free(&r);
    query.name = "A::y";
    ASSERT_TRUE(cbm_refs_uses(t.refs, &query, &r));
    ASSERT_STR_EQ(print_links(&t, &r), "value 11>2");
    ASSERT_TRUE(r.hits[0].written);
    cbm_ref_result_free(&r);
    close_tree(&t);
    PASS();
}

TEST(rules_friends_are_found_by_the_class) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "struct A { friend bool operator==(const A &, const A &); };\n"
                                "struct B {};\n"
                                "bool operator==(const B &, const B &);\n"
                                "bool f(A &a, A &b) { return a == b; }\n"
                                "bool g(B &a, B &b) { return a == b; }\n"));
    ASSERT_STR_EQ(callers(&t, "A::operator=="), "4>1");
    ASSERT_STR_EQ(callers(&t, "B::operator=="), "5>3");
    ASSERT_STR_EQ(targets(&t, "f::operator=="), "");
    close_tree(&t);
    PASS();
}

/* "if consteval { }" is a block; and macros that lead to each other come to an end. */
TEST(rules_consteval_and_macros_in_a_circle) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "struct A { int f(); };\n"
                                "#define ONE(X) TWO(X) TWO(X) TWO(X) TWO(X)\n"
                                "#define TWO(X) ONE(X) ONE(X) ONE(X) ONE(X) X\n"
                                "void Run() {\n"
                                "  if consteval { A Local; Local.f(); }\n"
                                "  A Other;\n"
                                "  ONE(Other.f());\n"
                                "}\n"));
    ASSERT_STR_EQ(callers(&t, "A::f"), "5>1, 7>1");
    close_tree(&t);
    PASS();
}

/* Their members, bases and overrides; a class of the same name elsewhere is another one. */
TEST(rules_classes_inside_functions) {
    static const source_t sources[] = {{"Main.cpp", "struct IVisitor { virtual bool Visit(int); };\n"
                                                    "void Walk(IVisitor &);\n"
                                                    "void First() {\n"
                                                    "  struct FFind : IVisitor {\n"
                                                    "    int Count = 0;\n"
                                                    "    FFind(int);\n"
                                                    "    bool Visit(int A) override { Count++; return Help(A); }\n"
                                                    "    bool Help(int);\n"
                                                    "  };\n"
                                                    "  FFind Find(1);\n"
                                                    "  Walk(Find);\n"
                                                    "  Find.Help(Find.Count);\n"
                                                    "}\n"
                                                    "void Second() {\n"
                                                    "  class FFind { public: bool Help(int); };\n"
                                                    "  FFind Other; Other.Help(2);\n"
                                                    "}\n"},
                                       {"Far.cpp", "struct FFind { bool Help(int); };\n"
                                                   "void Third(FFind &F) { F.Help(3); }\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 2));
    ASSERT_STR_EQ(callers(&t, "First::FFind::Help"), "7>8, 12>8");
    ASSERT_STR_EQ(callers(&t, "Second::FFind::Help"), "16>15");
    ASSERT_STR_EQ(callers(&t, "FFind::Help"), "Far.cpp:2>Far.cpp:1, 7>8, 12>8, 16>15");
    ASSERT_STR_EQ(uses(&t, "First::FFind::Count"), "value 7>5, value 12>5");
    ASSERT_STR_EQ(uses(&t, "First::FFind"), "type 10>4");
    ASSERT_STR_EQ(uses(&t, "Second::FFind"), "type 16>15");
    ASSERT_STR_EQ(overriders(&t, "IVisitor::Visit"), "7");
    ASSERT_STR_EQ(callers(&t, "Walk"), "11>2");
    cbm_ref_query_t query = {.name = "Walk", .limit = 10};
    cbm_ref_result_t r;
    ASSERT_TRUE(cbm_refs_callers(t.refs, &query, &r));
    ASSERT_STR_EQ(r.hits[0].around->name, "First"); /* behind the class it is the function again */
    cbm_ref_result_free(&r);
    close_tree(&t);
    PASS();
}

/* Two files with a static function of one name, and a header with an overload that the caller does not include. */
TEST(rules_chains_leave_out_what_only_shares_the_name) {
    static const source_t sources[] = {{"Main.cpp", "#include \"Cast.h\"\n"
                                                    "void Deep();\n"
                                                    "static void Help() { Deep(); }\n"
                                                    "void Run() { Help(); Cast(1); }\n"},
                                       {"Cast.h", "void InCast();\n"
                                                  "inline void Cast(int) { InCast(); }\n"},
                                       {"Other.h", "#include \"Cast.h\"\n"
                                                   "void InOther();\n"
                                                   "inline void Cast(char *) { InOther(); }\n"},
                                       {"Second.cpp", "void Elsewhere();\n"
                                                      "static void Help() { Elsewhere(); }\n"
                                                      "void Second() { Help(); }\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 4));
    cbm_ref_query_t query = {.name = "Run", .limit = 100};
    cbm_ref_result_t r;
    ASSERT_TRUE(cbm_refs_chain(t.refs, &query, 2, true, &r));
    ASSERT_EQ(r.count, 4); /* Help, Cast; Deep, InCast */
    ASSERT_STR_EQ(r.hits[2].to->name, "Deep");
    ASSERT_STR_EQ(r.hits[3].to->name, "InCast");
    cbm_ref_result_free(&r);
    query.name = "Elsewhere";
    ASSERT_TRUE(cbm_refs_chain(t.refs, &query, 2, false, &r));
    ASSERT_EQ(r.count, 2);
    ASSERT_STR_EQ(r.hits[1].around->name, "Second");
    cbm_ref_result_free(&r);
    close_tree(&t);
    PASS();
}

SUITE(refs_rules) {
    RUN_TEST(rules_every_line_with_the_name_is_in_the_answer);
    RUN_TEST(rules_what_is_declared_still_counts);
    RUN_TEST(rules_calls_with_template_arguments);
    RUN_TEST(rules_an_argument_behind_a_dot);
    RUN_TEST(rules_a_macro_counts_only_where_it_is_defined);
    RUN_TEST(rules_each_definition_is_a_symbol_of_its_own);
    RUN_TEST(rules_constructors_of_the_class_that_is_visible);
    RUN_TEST(rules_limits_within_one_file);
    RUN_TEST(rules_an_answer_does_not_depend_on_the_one_before);
    RUN_TEST(rules_a_macro_is_the_one_of_the_includes);
    RUN_TEST(rules_a_default_and_a_dead_branch_give_way);
    RUN_TEST(rules_a_macro_and_a_function_of_one_name);
    RUN_TEST(rules_a_macro_behind_a_dot);
    RUN_TEST(rules_macros_that_the_scanner_takes_for_keywords);
    RUN_TEST(rules_only_virtual_functions_with_the_same_parameters_override);
    RUN_TEST(rules_overrides_of_destructors_and_overloads);
    RUN_TEST(rules_overrides_through_templates_and_aliases);
    RUN_TEST(rules_calls_of_operators);
    RUN_TEST(rules_signs_that_call_nothing);
    RUN_TEST(rules_headers_of_the_system);
    RUN_TEST(rules_calls_of_objects);
    RUN_TEST(rules_operators_among_the_callees);
    RUN_TEST(rules_operators_in_chains);
    RUN_TEST(rules_operators_need_the_source);
    RUN_TEST(rules_overloads_by_type);
    RUN_TEST(rules_overloads_by_const_and_by_place);
    RUN_TEST(rules_specializations_by_type_and_number);
    RUN_TEST(rules_results_of_lambdas_and_own_aliases);
    RUN_TEST(rules_constructors_behind_declarations);
    RUN_TEST(rules_constructors_of_members_and_bases);
    RUN_TEST(rules_functions_that_make_an_object);
    RUN_TEST(rules_a_destructor_is_no_constructor);
    RUN_TEST(rules_names_of_base_classes_and_aliases);
    RUN_TEST(rules_classes_that_share_their_text);
    RUN_TEST(rules_functions_whose_body_is_generated);
    RUN_TEST(rules_functions_that_are_generated);
    RUN_TEST(rules_includes_without_a_name_and_by_a_macro);
    RUN_TEST(rules_constructors_in_lambdas_labels_and_macros);
    RUN_TEST(rules_one_name_in_several_programs);
    RUN_TEST(rules_writes_of_a_value);
    RUN_TEST(rules_friends_are_found_by_the_class);
    RUN_TEST(rules_classes_inside_functions);
    RUN_TEST(rules_consteval_and_macros_in_a_circle);
    RUN_TEST(rules_chains_leave_out_what_only_shares_the_name);
}
