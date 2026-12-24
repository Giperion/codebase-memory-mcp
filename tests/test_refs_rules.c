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
    ASSERT_STR_EQ(print_links(&t, &r), "Lonely.cpp:1?");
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
    ASSERT_TRUE(open_source(
        &t, "struct V { V() = default; V(const V &) = delete; V &operator=(const V &);\n"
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

/* ---- what a file can see ---- */

/* Two things have the name. The one that no #include leads to is never meant, not even if it is the only one. */
TEST(rules_only_what_is_visible_is_meant) {
    static const source_t sources[] = {{"Main.cpp", "#include \"Near.h\"\n"
                                                    "void Run() { Help(1); Lost(2); int A = Size; Chaos::Step(); }\n"
                                                    "FFar *P; Chaos::FBody B;\n"},
                                       {"Near.h", "void Help(int);\n"
                                                  "namespace Chaos { void Step(); struct FBody {}; }\n"},
                                       {"Far.h", "void Help(int); void Lost(int);\n"
                                                 "enum EFar { Size, Chaos };\n"
                                                 "struct FFar {};\n"},
                                       {"Other.cpp", "#include \"Far.h\"\nvoid Go() { Help(1); Lost(2); }\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 4));
    ASSERT_STR_EQ(callers(&t, "Help"), "2>Near.h:1, Other.cpp:2>Far.h:1");
    ASSERT_STR_EQ(callers(&t, "Lost"), "Other.cpp:2>Far.h:1, 2?");
    ASSERT_STR_EQ(uses(&t, "Size"), "2?");
    ASSERT_STR_EQ(uses(&t, "FFar"), "3?");
    ASSERT_STR_EQ(uses(&t, "Chaos::Step"), "2>Near.h:2");
    /* In front of "::" only a namespace or a type can stand. */
    ASSERT_STR_EQ(uses(&t, "EFar::Chaos"), "");
    ASSERT_NOT_NULL(strstr(uses(&t, "Chaos"), "namespace 2>Near.h:2, namespace 3>Near.h:2"));
    close_tree(&t);
    PASS();
}

TEST(rules_a_forward_declaration_makes_visible) {
    static const source_t sources[] = {{"Main.cpp", "class FOne; void Take(struct FTwo *);\n"
                                                    "FOne *A; FTwo *B; FThree *C;\n"},
                                       {"All.h", "class FOne {}; struct FTwo {}; struct FThree {};\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 2));
    ASSERT_NOT_NULL(strstr(uses(&t, "FOne"), "type 2>All.h:1"));
    ASSERT_NOT_NULL(strstr(uses(&t, "FTwo"), "type 2>All.h:1"));
    ASSERT_STR_EQ(uses(&t, "FThree"), "2?");
    close_tree(&t);
    PASS();
}

/* An #include in a branch for another platform, and a file that needs what stands in front of it: likely. */
TEST(rules_what_may_be_visible_is_likely) {
    static const source_t sources[] = {{"Main.cpp", "#if PLATFORM_MAC\n#include \"Mac.h\"\n#endif\n"
                                                    "#include \"Host.h\"\n"
                                                    "FMac *M;\n"},
                                       {"Mac.h", "struct FMac {};\n"},
                                       {"Host.h", "#include \"Base.h\"\n#include \"Part.inl\"\n"},
                                       {"Base.h", "struct FBase {};\n"},
                                       {"Part.inl", "FBase *P;\n"}};
    tree_t t;
    cbm_ref_result_t r;
    ASSERT_TRUE(open_sources(&t, sources, 5));
    for (int i = 0; i < 2; i++) {
        cbm_ref_query_t query = {.name = i ? "FMac" : "FBase", .limit = 10};
        ASSERT_TRUE(cbm_refs_uses(t.refs, &query, &r));
        ASSERT_EQ(r.count, 1);
        ASSERT_EQ(r.hits[0].certainty, CBM_REF_EXACT);
        ASSERT_TRUE(r.hits[0].likely);
        cbm_ref_result_free(&r);
    }
    close_tree(&t);
    PASS();
}

/* What the compiler knows by itself is not meant to be the macro of a header that only may be visible. */
TEST(rules_words_of_the_compiler) {
    static const source_t sources[] = {{"Main.cpp",
                                        "#if PLATFORM_MAC\n#include \"Mac.h\"\n#endif\n"
                                        "const char *A = __FUNCTION__; int B = MAC_ONLY;\n"
                                        "namespace noinline {} [[clang::noinline]] void Run();\n"
                                        "void Take(size_t); void Take(const char *); void Go(size_t N) { Take(N); }\n"},
                                       {"Mac.h", "#define __FUNCTION__ \"?\"\n#define MAC_ONLY 1\n"},
                                       {"ThirdParty/One/stdint.h", "typedef unsigned size_t;\n"},
                                       {"ThirdParty/Two/stdint.h", "typedef unsigned size_t;\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 4));
    ASSERT_STR_EQ(uses(&t, "__FUNCTION__"), "");
    ASSERT_STR_EQ(uses(&t, "MAC_ONLY"), "macro 4>Mac.h:2");
    ASSERT_STR_EQ(uses(&t, "noinline"), "");
    ASSERT_STR_EQ(callers(&t, "Take"), "6>6");
    close_tree(&t);
    PASS();
}

/* Two versions of a library: nothing tells which one is meant. */
TEST(rules_an_include_that_fits_two_libraries) {
    static const source_t sources[] = {
        {"Engine/Source/Runtime/Main.cpp", "#include \"zip.h\"\nzip_t *Z;\n"},
        {"Engine/Source/ThirdParty/One/zip.h", "struct zip_t {};\n"},
        {"Engine/Source/ThirdParty/Two/zip.h", "struct zip_t { int a; };\n"},
        {"Engine/Source/ThirdParty/Two/use.c", "#include \"zip.h\"\nstruct zip_t *Y;\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 4));
    const char *all = uses(&t, "zip_t");
    ASSERT_NOT_NULL(strstr(all, "type Engine/Source/ThirdParty/Two/use.c:2>Engine/Source/ThirdParty/Two/zip.h:1"));
    ASSERT_NOT_NULL(strstr(all, "2?"));
    close_tree(&t);
    PASS();
}

TEST(rules_using_directives_of_a_header) {
    static const source_t sources[] = {{"Main.cpp", "#include \"Colors.h\"\n#include \"Inner.h\"\n"
                                                    "int A = Red; int B = Deep;\n"},
                                       {"Colors.h", "namespace Colors { extern int Red; }\nusing namespace Colors;\n"},
                                       {"Inner.h", "namespace Low { extern int Deep; }\n"
                                                   "inline void f() { using namespace Low; }\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 3));
    ASSERT_STR_EQ(uses(&t, "Colors::Red"), "value 3>Colors.h:1");
    ASSERT_STR_EQ(uses(&t, "Low::Deep"), "3?");
    close_tree(&t);
    PASS();
}

/* ---- arguments of macros ---- */

/* What an argument means is decided where the macro puts it, not by what else has the name. */
TEST(rules_an_argument_means_what_the_macro_makes_of_it) {
    static const source_t sources[] = {
        {"Main.cpp", "#include \"Log.h\"\n#include \"Tree.h\"\n"
                     "void Run() { UE_LOGF(LogX, Log, 1); UE_LOGF(LogX, Warning, 2); }\n"},
        {"Log.h", "namespace ELevel { enum Type { Log, Warning }; }\n"
                  "void Write(int, int);\n"
                  "#define UE_LOGF(Category, Level, Text) Write(ELevel::Level, Text)\n"},
        {"Tree.h", "struct FTree { int Log; }; double Log(double); extern int Warning;\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 3));
    ASSERT_STR_EQ(uses(&t, "ELevel::Log"), "value 3>Log.h:1");
    ASSERT_STR_EQ(uses(&t, "ELevel::Warning"), "value 3>Log.h:1");
    ASSERT_STR_EQ(uses(&t, "FTree::Log"), "");
    close_tree(&t);
    PASS();
}

TEST(rules_an_argument_that_only_becomes_a_string) {
    static const char text[] = "void Trace(const char *); struct FTask { void Run(); static int Id; };\n"
                               "#define SCOPE_TEXT(Name) Trace(Name)\n"
                               "#define SCOPE(Name) SCOPE_TEXT(#Name)\n"
                               "#define OUTER(Name) SCOPE(Name)\n"
                               "#define CHECK(x) if (!(x)) { Trace(#x); }\n"
                               "void FTask::Run() { SCOPE(FTask::Run); OUTER(FTask::Run); CHECK(FTask::Id); }\n";
    tree_t t;
    cbm_ref_result_t r;
    ASSERT_TRUE(open_source(&t, text));
    cbm_ref_query_t query = {.name = "FTask::Run", .limit = 10};
    ASSERT_TRUE(cbm_refs_uses(t.refs, &query, &r));
    ASSERT_EQ(r.count, 0);
    ASSERT_EQ(r.in_text, 2);
    ASSERT_EQ(r.own, 2);
    cbm_ref_result_free(&r);
    ASSERT_STR_EQ(uses(&t, "FTask::Id"), "value 6>1");
    close_tree(&t);
    PASS();
}

/* What is left out: declarations of the target, other symbols, local names, and what is no symbol of the index. */
TEST(rules_other_meanings_are_told_apart) {
    static const source_t sources[] = {
        {"Main.cpp", "#include \"Tank.h\"\n#include \"Mill.h\"\n"
                     "FTank::FTank() {}\nFTank::~FTank() {}\n"
                     "int Fill(FTank &t, FMill &m, FLid &l) { return t.Level + m.Level + l.Level; }\n"
                     "int Local(int Level) { return Level; }\n"
                     "#if PLATFORM_MAC\n#include \"Mac.h\"\n#endif\nint Far(FMac &c) { return c.Level; }\n"},
        {"Tank.h", "struct FTank { FTank(); ~FTank(); int Level; };\nstruct FLid { int Level; };\n"
                   "struct FNote { UPROPERTY(Level = 1) int A; [[clang::Level]] int B; };\n"},
        {"Mill.h", "#define OWN(Name) int Name;\nstruct FMill { OWN(Level) };\n"},
        {"Mac.h", "struct FMac { int Level; };\nnamespace Mac { struct FTank { FTank(); ~FTank(); }; }\n"}};
    tree_t t;
    cbm_ref_result_t r;
    ASSERT_TRUE(open_sources(&t, sources, 4));
    cbm_ref_query_t query = {.name = "FTank::Level", .limit = 10};
    ASSERT_TRUE(cbm_refs_uses(t.refs, &query, &r));
    ASSERT_EQ(r.total, 1);
    ASSERT_EQ(r.own, 1);
    ASSERT_EQ(r.local, 2);
    ASSERT_EQ(r.made, 2); /* with OWN(Level) */
    ASSERT_EQ(r.annotation, 2);
    ASSERT_EQ(r.other - r.own - r.local - r.annotation - r.made, 4); /* FLid, FMac: two declarations, two uses */
    cbm_ref_result_free(&r);
    query.name = "FTank"; /* its constructors and destructors declare it, too */
    query.declared_in = "Tank.h";
    ASSERT_TRUE(cbm_refs_uses(t.refs, &query, &r));
    ASSERT_EQ(r.own, 5);
    ASSERT_EQ(r.other, 8);
    ASSERT_EQ(r.local, 0);
    query.declared_in = NULL;
    cbm_ref_result_free(&r);
    query.name = "Level"; /* each has its own number of places that are only likely */
    ASSERT_TRUE(cbm_refs_uses(t.refs, &query, &r));
    ASSERT_EQ(r.target_count, 3);
    for (int i = 0; i < r.target_count; i++) {
        ASSERT_EQ(r.targets[i].places, 1);
        ASSERT_EQ(r.targets[i].likely, strcmp(r.targets[i].symbol.scope, "FMac") == 0);
    }
    ASSERT_EQ(r.likely, 1);
    ASSERT_EQ(r.likely_through_base, 0);
    cbm_ref_result_free(&r);
    close_tree(&t);
    PASS();
}

/* A visible definition counts even if the file takes it back or has it in a branch that is switched off. */
TEST(rules_a_visible_macro_beats_one_from_elsewhere) {
    static const source_t sources[] = {{"Main.cpp",
                                        "#include \"Mine.h\"\n#undef PI\nfloat A = PI;\n"
                                        "#if WITH_PARTS\nint B;\n#endif\n#if WITH_NOTHING\nint C;\n#endif\n"},
                                       {"Mine.h", "#define PI 3\n#if PLATFORM_MAC\n#define WITH_PARTS 1\n#endif\n"},
                                       {"Elsewhere.h", "#define PI 4\n#define WITH_PARTS 0\n#define WITH_NOTHING 0\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 3));
    ASSERT_NOT_NULL(strstr(uses(&t, "PI"), "macro 3>Mine.h:1"));
    ASSERT_NULL(strstr(uses(&t, "PI"), "Elsewhere"));
    ASSERT_STR_EQ(uses(&t, "WITH_PARTS"), "macro 4>Mine.h:3");
    ASSERT_STR_EQ(uses(&t, "WITH_NOTHING"), "7?");
    close_tree(&t);
    PASS();
}

/* ---- names that a macro makes of its argument ---- */

static const char slate_cpp[] =
    "#define SLATE_PRIVATE_ATTRIBUTE_VARIABLE(T, N) T _##N\n"
    "#define SLATE_PRIVATE_ATTRIBUTE_FUNCTION(T, N) \\\n"
    "    WidgetArgsType &N(T A) { _##N = A; return *this; } \\\n"
    "    WidgetArgsType &N##_Lambda(int F) { _##N = F; return *this; }\n"
    "#define SLATE_ATTRIBUTE(T, N) SLATE_PRIVATE_ATTRIBUTE_VARIABLE(T, N); SLATE_PRIVATE_ATTRIBUTE_FUNCTION(T, N)\n"
    "#define SLATE_BEGIN_ARGS(W) struct FArguments : public FBaseArgs { typedef FArguments WidgetArgsType; "
    "FArguments()\n"
    "#define SLATE_END_ARGS() };\n"
    "struct FBaseArgs { typedef FBaseArgs WidgetArgsType;\n"
    "    SLATE_PRIVATE_ATTRIBUTE_VARIABLE(int, Tip);\n"
    "    SLATE_PRIVATE_ATTRIBUTE_FUNCTION(int, Tip)\n"
    "};\n"
    "struct SBox {\n"
    "    SLATE_BEGIN_ARGS(SBox) : _Text(1) {}\n"
    "        SLATE_ATTRIBUTE(int, Text)\n"
    "    SLATE_END_ARGS()\n"
    "    void Construct(const FArguments &InArgs);\n"
    "    int Text;\n"
    "};\n"
    "void SBox::Construct(const FArguments &InArgs) { Text = InArgs._Text; int B = InArgs._Tip; }\n"
    "void Run() {\n"
    "    SBox::FArguments().Text(1);\n"
    "    SBox::FArguments().Text_Lambda(2);\n"
    "    SBox::FArguments().Tip_Lambda(3);\n"
    "}\n"
    "extern int _Text;\n";

TEST(rules_names_that_a_macro_makes_belong_to_the_member) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, slate_cpp));
    ASSERT_STR_EQ(uses(&t, "SBox::FArguments::Text"), "value 13>14, value 19>14, 21>14, 22>14");
    ASSERT_STR_EQ(uses(&t, "SBox::Text"), "value 19>17");
    /* The made name leads to the member. */
    ASSERT_STR_EQ(targets(&t, "Text_Lambda"), "SBox::FArguments::Text 14");
    ASSERT_STR_EQ(targets(&t, "SBox::FArguments::_Text"), "SBox::FArguments::Text 14");
    ASSERT_STR_EQ(targets(&t, "Text_Other"), "");
    ASSERT_STR_EQ(targets(&t, "_Text"), "_Text 25, SBox::FArguments::Text 14"); /* both have the name */
    ASSERT_STR_EQ(uses(&t, "_Text"), "value 13>14, value 19>14, 21>14, 22>14");
    const char *tip = uses(&t, "Tip_Lambda");
    ASSERT_NOT_NULL(strstr(tip, "19>"));
    ASSERT_NOT_NULL(strstr(tip, "23>"));
    close_tree(&t);
    PASS();
}

/* ---- who writes a value ---- */

static const char *writers(const tree_t *t, const char *name) {
    return ask_with(t, cbm_refs_uses, (cbm_ref_query_t){.name = name, .writes = true});
}

/* In front of a constructor's body the member is meant, whatever the parameters are called. */
TEST(rules_a_parameter_does_not_hide_the_member) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "#define X(a, b) a\n"
                                "#define QUIET\n"
                                "struct FBase { FBase(int); int Below; };\n"
                                "struct FHost : FBase {\n"
                                "    int Count, Next; int X;\n"
                                "    FHost(int FBase, int Count, int Next, int X) noexcept(sizeof(Count) > 1)\n"
                                "        : FBase(FBase),\n"
                                "          Count(Count)\n"
                                "#if WITH_EDITOR\n"
                                "        QUIET\n"
                                "        , Next{Next}\n"
                                "#endif\n"
                                "        , X(X)\n"
                                "    {\n"
                                "        Count = 1;\n"
                                "    }\n"
                                "    int Read(int Step) const {\n"
                                "        auto Late = [Count = Count, Step] { return Count + Step; };\n"
                                "        auto Other = [&Next(Next)] { return Next; };\n"
                                "        for (int Next : Next) { Step += Next; }\n"
                                "        return X + Late() + Other();\n"
                                "    }\n"
                                "};\n"));
    ASSERT_STR_EQ(uses(&t, "FHost::Count"), "value 8>5, value 18>5");
    ASSERT_STR_EQ(writers(&t, "FHost::Count"), "value 8>5");
    ASSERT_STR_EQ(uses(&t, "FHost::Next"), "value 11>5, value 19>5, value 20>5");
    ASSERT_STR_EQ(uses(&t, "FHost::X"), "value 13>5, value 21>5"); /* and not the macro of this name */
    ASSERT_STR_EQ(callers(&t, "FBase::FBase"), "construct 7>3");
    close_tree(&t);
    PASS();
}

/* A reference is bound to an object that is there already. */
TEST(rules_a_reference_is_no_object) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "struct FCache { FCache(); FCache(const FCache &); };\n"
                                "struct FUser {\n"
                                "    FCache &One; const FCache &Two; FCache &&Three; FCache Own;\n"
                                "    FUser(FCache &In) : One(In),\n"
                                "        Two(In),\n"
                                "        Three(In),\n"
                                "        Own(In) {}\n"
                                "};\n"));
    ASSERT_STR_EQ(callers(&t, "FCache::FCache"), "construct 7>1");
    ASSERT_STR_EQ(callers(&t, "FCache"), "construct 7>1");
    close_tree(&t);
    PASS();
}

TEST(rules_what_an_assignment_changes) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "struct FIn { int Deep; }; struct A {\n"
                                "    unsigned x; int *p; FIn in; FIn list[2]; A *next;\n"
                                "    void Run(A *a, int b) {\n"
                                "        x >>= 1;\n"
                                "        x <<= 1;\n"
                                "        a->x >>= b;\n"
                                "        (x) = 3;\n"
                                "        if (x) ++b;\n"
                                "        *p = 4;\n"
                                "        p = &b;\n"
                                "        ++in.Deep;\n"
                                "        --a->list[b].Deep;\n"
                                "        ++a->next->x;\n"
                                "        if (TBox<x> >= b) { b = x; }\n"
                                "    }\n"
                                "};\n"));
    ASSERT_STR_EQ(writers(&t, "A::x"), "value 4>2, value 5>2, value 6>2, value 7>2, value 13>2");
    ASSERT_STR_EQ(writers(&t, "A::p"), "value 10>2");
    ASSERT_STR_EQ(writers(&t, "A::in"), "");
    ASSERT_STR_EQ(writers(&t, "A::next"), "");
    ASSERT_STR_EQ(writers(&t, "FIn::Deep"), "value 11>1, value 12>1");
    close_tree(&t);
    PASS();
}

/* What a macro does with its argument stands in its text. */
TEST(rules_a_macro_that_assigns_to_its_argument) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "#define MARK(c, name) Mark(#c, name)\n"
                                "#define SET_AND_MARK(c, name, value) \\\n"
                                "    do { if (name != value) { name = value; MARK(c, name); } } while (0)\n"
                                "#define SET_THIS(name, value) SET_AND_MARK(A, this->name, value)\n"
                                "#define GROW(name) ++name\n"
                                "#define DECLARE(name) int name = 0\n"
                                "#define POINT(name) *name = 0\n"
                                "#define PASTE(name) Own##name = 0\n"
                                "struct A { int x, *p; bool OwnX; int Own; };\n"
                                "struct B : A { void Run(A *a, int b) {\n"
                                "    SET_AND_MARK(A, x, b);\n"
                                "    SET_AND_MARK(A, a->x, b);\n"
                                "    SET_THIS(x, 1);\n"
                                "    GROW(x);\n"
                                "    MARK(A, x);\n"
                                "    SET_AND_MARK(A, b, x);\n"
                                "    POINT(p);\n"
                                "    SET_AND_MARK(A, b, Take(x));\n"
                                "} void Other() { DECLARE(x); } };\n"));
    ASSERT_STR_EQ(writers(&t, "A::x"), "value 11>9, value 12>9, value 13>9, value 14>9");
    ASSERT_STR_EQ(writers(&t, "A::p"), "");
    close_tree(&t);
    PASS();
}

/* The places that may let somebody else change the value are counted. */
TEST(rules_what_may_change_a_value_out_of_sight) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "struct FList { int Num() const; void Add(int); int Size; };\n"
                                "struct FArchive {}; FArchive &operator<<(FArchive &, FList &);\n"
                                "void Read(const FList &); void Fill(FList &); void Point(FList *); void Copy(FList);\n"
                                "struct A { FList List;\n"
                                "    FList &Get() { return List; }\n" /* handed */
                                "    const FList &See() { return List; }\n"
                                "    void Run(FArchive &Ar) {\n"
                                "        Read(List); Copy(List);\n"
                                "        Fill(List);\n"   /* handed */
                                "        Point(&List);\n" /* handed */
                                "        const FList &One = List;\n"
                                "        FList &Two = List;\n" /* handed */
                                "        Ar << List;\n"        /* handed */
                                "        int N = List.Num() + List.Size;\n"
                                "        List.Add(1);\n"   /* inside */
                                "        List.Size = 2;\n" /* inside */
                                "        List = FList();\n"
                                "    }\n"
                                "};\n"));
    cbm_ref_query_t query = {.name = "A::List", .limit = 10, .writes = true};
    ASSERT_STR_EQ(writers(&t, "A::List"), "value 17>4");
    const char *why = gaps(&t, cbm_refs_uses, query);
    ASSERT_NOT_NULL(strstr(why, "5 places hand it to a reference, a pointer or a function that may change it, 2 change "
                                "a member of it"));
    query.name = "FList::Size";
    ASSERT_NULL(strstr(gaps(&t, cbm_refs_uses, query), "places hand it"));
    close_tree(&t);
    PASS();
}

/* ---- macros that make an object ---- */

static const char widgets_cpp[] = "template <class T> class TSharedRef { public: T *operator->(); };\n"
                                  "class SBase { public: struct FArguments {}; void Construct(const FArguments &); };\n"
                                  "class SBox : public SBase { public: void Construct(const FArguments &);\n"
                                  "    void Construct(const FArguments &, int); };\n"
                                  "class SPlain : public SBox {};\n"
                                  "class SOther : public SBase { public: void Construct(const FArguments &); };\n"
                                  "#define SNew(T, ...) Make<T>(__VA_ARGS__) <<= T::FArguments()\n"
                                  "#define SAssignNew(To, T, ...) Make<T>(__VA_ARGS__).Expose(To) <<= T::FArguments()\n"
                                  "#define SArgumentNew(In, T, ...) Make<T>(__VA_ARGS__) <<= In\n"
                                  "struct FHost { SBox *Field; void Build() {\n"
                                  "    SNew(SBox);\n"
                                  "    SNew(SPlain).Text(1);\n"
                                  "    SAssignNew(Field, SBox, 5);\n"
                                  "    SArgumentNew(Field, ::SBox);\n"
                                  "    SNew(SOther);\n"
                                  "    SNew(SUnknown);\n"
                                  "#if ONE\n    if (Field) {\n#else\n    if (SNew(SOther)) {\n#endif\n    }\n"
                                  "    Other(SBox);\n"
                                  "} };\n"
                                  "void SBox::Construct(const FArguments &) { Prepare(); }\n"
                                  "void Prepare() {}\n"
                                  "void Open(FHost &Host) { Host.Build(); }\n";

TEST(rules_a_macro_calls_a_method_of_what_it_makes) {
    tree_t t;
    cbm_ref_result_t r;
    ASSERT_TRUE(open_source(&t, widgets_cpp));
    /* Also for a class that inherits the method, and the overload with the arguments that follow. */
    ASSERT_STR_EQ(callers(&t, "SBox::Construct"), "11>3, 12>3, 13>4, 14>3");
    ASSERT_STR_EQ(callers(&t, "SOther::Construct"), "15>6");
    ASSERT_STR_EQ(callers(&t, "SBase::Construct"), "");
    cbm_ref_query_t query = {.name = "SOther::Construct", .limit = 10};
    ASSERT_NOT_NULL(
        strstr(gaps(&t, cbm_refs_callers, query), "2 places of SNew, SAssignNew, SArgumentNew may call it"));
    /* The object is written to the first argument. */
    ASSERT_STR_EQ(writers(&t, "FHost::Field"), "value 13>10");
    /* Chains go through them, up and down. */
    query.name = "Prepare";
    ASSERT_TRUE(cbm_refs_chain(t.refs, &query, 3, false, &r));
    ASSERT_EQ(r.count, 3);
    ASSERT_STR_EQ(r.hits[0].around->name, "Construct");
    ASSERT_STR_EQ(r.hits[1].around->name, "Build");
    ASSERT_STR_EQ(r.hits[2].around->name, "Open");
    cbm_ref_result_free(&r);
    query.name = "Open";
    ASSERT_TRUE(cbm_refs_chain(t.refs, &query, 3, true, &r));
    bool prepared = false;
    for (int i = 0; i < r.count; i++) {
        prepared |= r.hits[i].level == 3 && strcmp(r.hits[i].to->name, "Prepare") == 0;
    }
    ASSERT_TRUE(prepared);
    cbm_ref_result_free(&r);
    close_tree(&t);
    PASS();
}

/* ---- classes that are only declared ---- */

static const char *certainty_of(const tree_t *t, const char *name, const char *path) {
    static char text[CBM_SZ_1K];
    cbm_ref_query_t query = {.name = name, .path_prefix = path, .limit = 100};
    cbm_ref_result_t r;
    size_t len = 0;
    text[0] = '\0';
    if (!cbm_refs_uses(t->refs, &query, &r)) {
        return "failed";
    }
    for (int i = 0; i < r.count && r.hits[i].to; i++) {
        len += (size_t)snprintf(text + len, sizeof(text) - len, "%s%u%s>%s", i ? ", " : "", r.hits[i].line,
                                r.hits[i].likely ? "~" : "", r.hits[i].to->path);
    }
    cbm_ref_result_free(&r);
    return text;
}

/* "class FThing;" with two definitions: not the nearest one, but the one that the files see. */
TEST(rules_a_declared_class_is_the_one_that_is_seen) {
    static const source_t sources[] = {
        {"Core/Thing.h", "class FThing { public: void Work(); };\n"},
        {"Plugin/Test/Stub.h", "class FThing { public: void Work(); };\n"},
        {"Plugin/Test/Stub.cpp", "#include \"Stub.h\"\nFThing *Fake;\n"},
        {"Plugin/Code/User.h", "class FThing;\nstruct FUser {\nFThing *Thing;\n};\n"},
        {"Plugin/Code/User.cpp", "#include \"User.h\"\n#include \"../../Core/Thing.h\"\n"
                                 "void Go(FUser &U) { U.Thing->Work(); }\n"},
        {"Plugin/Code/Loose.h", "class FThing;\nextern\nFThing *Loose;\n"},
        {"Plugin/Code/Loose.cpp", "#include \"Loose.h\"\nint None;\n"},
        {"Core/A.cpp", "#include \"Thing.h\"\n"},
        {"Core/B.cpp", "#include \"Thing.h\"\n"},
    };
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, sizeof(sources) / sizeof(sources[0])));
    /* All that include User.h see Core/Thing.h: that is certain. */
    ASSERT_STR_EQ(certainty_of(&t, "FThing", "Plugin/Code/User.h"), "3>Core/Thing.h");
    /* Nobody who sees Loose.h sees a definition: a guess, the nearer one. */
    ASSERT_STR_EQ(certainty_of(&t, "FThing", "Plugin/Code/Loose.h"), "3~>Plugin/Test/Stub.h");
    ASSERT_STR_EQ(certainty_of(&t, "FThing", "Plugin/Test/Stub.cpp"), "2>Plugin/Test/Stub.h");
    /* The file with the call knows the class, whatever the declaration of the field sees. */
    ASSERT_STR_EQ(certainty_of(&t, "FThing::Work", "Plugin/Code"), "3>Core/Thing.h");
    close_tree(&t);
    PASS();
}

/* A stub that one file sees is no rival for a class that very many files see, though it is nearer. */
TEST(rules_a_famous_class_beats_a_stub_near_by) {
    enum { STUB = 4, FILES = STUB + 40 };
    static source_t sources[FILES] = {
        {"Plugin/Code/Loose.h", "class FThing;\nextern\nFThing *Loose;\n"},
        {"Plugin/Test/Stub.h", "class FThing { public: void Work(); };\n"},
        {"Plugin/Test/Stub.cpp", "#include \"Stub.h\"\n"},
        {"Core/Thing.h", "class FThing { public: void Work(); };\n"},
    };
    static char paths[FILES][CBM_SZ_32];
    for (int i = STUB; i < FILES; i++) {
        snprintf(paths[i], sizeof(paths[i]), "Core/Use%d.cpp", i);
        sources[i] = (source_t){paths[i], "#include \"Thing.h\"\n"};
    }
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, FILES));
    ASSERT_STR_EQ(certainty_of(&t, "FThing", "Plugin/Code/Loose.h"), "3~>Core/Thing.h");
    close_tree(&t);
    PASS();
}

/* A header specializes a class of the standard library, and some test has a copy of that class. */
TEST(rules_a_class_that_is_only_specialized) {
    static const source_t sources[] = {
        {"Names.h", "struct FName { int Id; }; namespace std { template <class T> struct atomic; }\n"
                    "template <> struct std::atomic<FName> { FName load() const; };\n"},
        {"Lib/test.h", "namespace std { template <class T> struct atomic { T load(); }; }\n"},
        {"Use.cpp", "#include \"Names.h\"\nstd::atomic<int> Number;\nstd::atomic<FName> Name;\n"
                    "void Run() {\nNumber.load();\nName.load();\n}\n"},
        {"Lib/test.cpp", "#include \"test.h\"\nstd::atomic<int> Own;\n"},
    };
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 4));
    ASSERT_STR_EQ(certainty_of(&t, "std::atomic", "Use.cpp"), "2~>Names.h, 3~>Names.h");
    ASSERT_STR_EQ(certainty_of(&t, "std::atomic", "Lib/test.cpp"), "2>Lib/test.h");
    ASSERT_NOT_NULL(strstr(certainty_of(&t, "std::atomic::load", "Use.cpp"), "6"));
    ASSERT_NULL(strstr(certainty_of(&t, "std::atomic::load", "Use.cpp"), "5"));
    close_tree(&t);
    PASS();
}

/* The constructors of two classes of one name belong each to its own. */
TEST(rules_constructors_know_their_class) {
    static const source_t sources[] = {{"Main.cpp", "struct FName { FName(int); }; FName One(1);\n"},
                                       {"Trace.h", "struct FName { FName(int); };\n"}};
    tree_t t;
    cbm_ref_result_t r;
    ASSERT_TRUE(open_sources(&t, sources, 2));
    cbm_ref_query_t query = {.name = "FName", .limit = 0};
    ASSERT_TRUE(cbm_refs_targets(t.refs, &query, &r));
    ASSERT_EQ(r.target_count, 4);
    for (int i = 0; i < r.target_count; i++) {
        int cls = r.targets[i].class_target;
        ASSERT_EQ(cls >= 0, r.targets[i].symbol.kind == CBM_SYM_METHOD);
        ASSERT_TRUE(cls < 0 || strcmp(r.targets[i].symbol.path, r.targets[cls].symbol.path) == 0);
    }
    cbm_ref_result_free(&r);
    close_tree(&t);
    PASS();
}

/* ---- arrays, and values that have the name of a function ---- */

TEST(rules_a_type_that_is_named_with_its_kind) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "struct FItem { int Key; }; template <class T> struct TPtr { T *operator->(); };\n"
                                "void Run(TList &All) {\n"
                                "    for (TPtr<struct FItem> One : All) { One->Key = 1; }\n"
                                "    TPtr<FItem> Two(new FItem());\n"
                                "    Two->Key = 2;\n"
                                "}\n"));
    ASSERT_STR_EQ(writers(&t, "FItem::Key"), "value 3>1, value 5>1");
    close_tree(&t);
    PASS();
}

TEST(rules_references_to_arrays) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "struct FCell { void Touch(); };\n"
                                "void R();\n"
                                "void Run(const double (&R)[3][3], FCell (*Cells)[4], FCell Grid[2][5]) {\n"
                                "    double A = R[1][2] + R[0][0];\n"
                                "    Cells[0][1].Touch();\n"
                                "    Grid[1][1].Touch();\n"
                                "    FCell Own[2][2];\n"
                                "    Own[0][1].Touch();\n"
                                "}\n"));
    ASSERT_STR_EQ(uses(&t, "R"), "");
    ASSERT_STR_EQ(callers(&t, "FCell::Touch"), "5>1, 6>1, 8>1");
    close_tree(&t);
    PASS();
}

/* "x.Transition.Before": what is no call can be no function. */
TEST(rules_a_member_without_a_call_is_no_function) {
    tree_t t;
    cbm_ref_result_t r;
    ASSERT_TRUE(open_source(&t, "struct FList { void Transition(int); };\n"
                                "#define CALL(f) (f)(1)\n"
                                "void Run(FOutside &x) {\n"
                                "    x.Transition.Before = 1;\n"
                                "    Take(x.Transition);\n"
                                "    x.Transition(1);\n"
                                "    CALL(x.Transition);\n"
                                "}\n"));
    ASSERT_STR_EQ(uses(&t, "FList::Transition"), "6?, 7?");
    cbm_ref_query_t query = {.name = "FList::Transition", .limit = 10};
    ASSERT_TRUE(cbm_refs_uses(t.refs, &query, &r));
    ASSERT_EQ(r.unlikely, 2);
    cbm_ref_result_free(&r);
    close_tree(&t);
    PASS();
}

/* ---- chains ---- */

/* A call outside of functions is where a chain ends, not a caller that is left out. */
TEST(rules_chains_end_at_variables) {
    static const char text[] = "int Deep(); int Mid() { return Deep(); }\n"
                               "static int Value = Mid();\n"
                               "struct FHost { int Field = Mid(); };\n"
                               "#define REGISTER(f) static FEntry Entry_##f(&f);\n"
                               "struct FEntry { FEntry(int (*)()); };\n"
                               "REGISTER(Mid)\n"
                               "int Top() { return Value; }\n";
    tree_t t;
    cbm_ref_result_t r;
    ASSERT_TRUE(open_source(&t, text));
    cbm_ref_query_t query = {.name = "Deep", .limit = 10};
    ASSERT_TRUE(cbm_refs_chain(t.refs, &query, 4, false, &r));
    ASSERT_EQ(r.count, 4);
    ASSERT_STR_EQ(r.hits[0].around->name, "Mid");
    bool value = false, field = false, plain = false;
    for (int i = 1; i < r.count; i++) {
        ASSERT_EQ(r.hits[i].level, 2);
        ASSERT_EQ(r.hits[i].next, 0);
        value |= r.hits[i].line == 2 && strcmp(r.hits[i].around->name, "Value") == 0;
        field |= r.hits[i].line == 3 && strcmp(r.hits[i].around->name, "Field") == 0;
        plain |= r.hits[i].line == 6;
    }
    ASSERT_TRUE(value && field && plain); /* and Top(), which reads the variable, calls nothing */
    cbm_ref_result_free(&r);
    close_tree(&t);
    PASS();
}

/* ---- braces ---- */

TEST(rules_names_in_braced_lists) {
    static const char text[] = "struct FIn { int Z; }; struct FOut { int A; FIn In; FIn Two[2]; };\n"
                               "template <class T> struct TArray { void Add(const T &); T &operator[](int); };\n"
                               "struct FOther { int A; int Z; };\n"
                               "void Take(int, const FOut &); FOut Make(int);\n"
                               "FOut One = {.A = 1};\n"
                               "FOut Give() { return {.A = 2}; }\n"
                               "void Run(TArray<FOut> &L) {\n"
                               "    FOut V{.A = 3, .In = {.Z = 1}, .Two = {{.Z = 2}, {.Z = 3}}};\n"
                               "    Take(1, {.A = 4});\n"
                               "    Take(1, FOut{.A = 5});\n"
                               "    L.Add({.A = 6});\n"
                               "    V = {.A = 7};\n"
                               "    TArray<FOut> M = {{.A = 8}, {.A = 9}};\n"
                               "    auto F = [](int) -> FOut { return {.A = 10}; };\n"
                               "}\n";
    tree_t t;
    ASSERT_TRUE(open_source(&t, text));
    ASSERT_STR_EQ(uses(&t, "FOut::A"), "value 5>1, value 6>1, value 8>1, value 9>1, value 10>1, value 11>1, "
                                       "value 12>1, value 13>1, value 13>1, value 14>1");
    ASSERT_STR_EQ(uses(&t, "FIn::Z"), "value 8>1, value 8>1, value 8>1");
    ASSERT_STR_EQ(uses(&t, "FOther::A"), "");
    ASSERT_STR_EQ(uses(&t, "FOther::Z"), "");
    close_tree(&t);
    PASS();
}

TEST(rules_members_of_types_without_a_name) {
    static const char text[] = "struct FPath { int Brush; };\n"
                               "struct FCmd {\n"
                               "    union { struct { FPath path; int Kind; } fill; struct { int Kind; } stroke; } u;\n"
                               "    struct { bool bFirst; } Flags[2];\n"
                               "};\n"
                               "static struct { int Count; } State;\n"
                               "void Run(FCmd &C) {\n"
                               "    C.u.fill.path.Brush = 1;\n"
                               "    C.u.stroke.Kind = 2;\n"
                               "    C.Flags[1].bFirst = true;\n"
                               "    State.Count++;\n"
                               "}\n";
    tree_t t;
    ASSERT_TRUE(open_source(&t, text));
    ASSERT_STR_EQ(uses(&t, "FPath::Brush"), "value 8>1");
    ASSERT_STR_EQ(uses(&t, "FCmd::bFirst"), "value 10>4");
    ASSERT_NOT_NULL(strstr(uses(&t, "Kind"), "value 9>3"));
    ASSERT_NOT_NULL(strstr(uses(&t, "Count"), "value 11>6"));
    close_tree(&t);
    PASS();
}

TEST(rules_a_member_in_offsetof) {
    static const char text[] = "struct FOne { int Size; }; struct FTwo { int Size; };\n"
                               "#define STRUCT_OFFSET(s, m) __builtin_offsetof(s, m)\n"
                               "static_assert(STRUCT_OFFSET(FOne, Size) == 0);\n"
                               "int A = offsetof(FTwo, Size);\n";
    tree_t t;
    ASSERT_TRUE(open_source(&t, text));
    ASSERT_STR_EQ(uses(&t, "FOne::Size"), "value 3>1");
    ASSERT_STR_EQ(uses(&t, "FTwo::Size"), "value 4>1");
    close_tree(&t);
    PASS();
}

/* "-> FType" behind parameters is no member of anything. */
TEST(rules_trailing_result_types) {
    static const char text[] = "namespace UE { struct FJob { int Id; }; }\n"
                               "auto Make(int) -> UE::FJob;\n"
                               "template <class T> struct TBox { TBox(T); };\n"
                               "template <class T> TBox(T *) -> TBox<UE::FJob>;\n"
                               "void Run() { auto F = [](int A) mutable -> UE::FJob { return {}; }; F(1).Id; }\n"
                               "template <class T> concept CJob = requires(T A) { { A.Get() } -> UE::FJob; };\n";
    tree_t t;
    ASSERT_TRUE(open_source(&t, text));
    ASSERT_STR_EQ(uses(&t, "UE::FJob"), "type 2>1, type 4>1, type 5>1, type 6>1");
    close_tree(&t);
    PASS();
}

/* ---- code for the header tool ---- */

TEST(rules_specifiers_are_no_names) {
    static const char text[] =
        "enum EWhat { Category, EditAnywhere, BlueprintReadOnly };\n"
        "namespace Tool { int Category; }\n"
        "UCLASS(Config = Game)\n"
        "class UThing { GENERATED_BODY()\n"
        "    UPROPERTY(EditAnywhere, Category = \"A\", ReplicatedUsing = OnRep_Size, meta = (Size = 1))\n"
        "    int Size;\n"
        "    UFUNCTION(BlueprintCallable, Category = Tool)\n"
        "    void OnRep_Size();\n"
        "};\n";
    tree_t t;
    ASSERT_TRUE(open_source(&t, text));
    ASSERT_STR_EQ(uses(&t, "Category"), "");
    ASSERT_STR_EQ(uses(&t, "EditAnywhere"), "");
    ASSERT_STR_EQ(uses(&t, "UThing::Size"), "");
    ASSERT_STR_EQ(uses(&t, "UThing::OnRep_Size"), "named 5>8");
    close_tree(&t);
    PASS();
}

/* StaticClass() of a class whose name two programs have. */
TEST(rules_generated_functions_of_two_classes) {
    static const source_t sources[] = {{"Main.cpp", "#include \"A.h\"\nvoid Run() { UThing::StaticClass(); }\n"},
                                       {"A.h", "UCLASS()\nclass UThing : public UObject { GENERATED_BODY() };\n"},
                                       {"B.h", "UCLASS()\nclass UThing : public UObject { GENERATED_BODY() };\n"},
                                       {"Two.cpp", "#include \"B.h\"\nvoid Go() { UThing::StaticClass(); }\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 4));
    cbm_ref_query_t query = {.name = "UThing::StaticClass", .limit = 10};
    cbm_ref_result_t r;
    ASSERT_TRUE(cbm_refs_callers(t.refs, &query, &r));
    ASSERT_EQ(r.target_count, 2);
    ASSERT_EQ(r.by_certainty[CBM_REF_EXACT], 2);
    for (int i = 0; i < r.count; i++) { /* each means the class that its file includes */
        const char *own = strcmp(r.hits[i].path, "Main.cpp") == 0 ? "A.h" : "B.h";
        ASSERT_STR_EQ(r.targets[r.hits[i].target].symbol.path, own);
    }
    cbm_ref_result_free(&r);
    close_tree(&t);
    PASS();
}

TEST(rules_bodies_of_fixtures_and_of_the_header_tool) {
    static const source_t sources[] = {{"Main.cpp", "#include \"Fix.h\"\n"
                                                    "TEST_CASE_METHOD(FFix, \"a\", \"[b]\") { Setup(1); }\n"
                                                    "FAdd_Execute() { Result = A; ExecuteContext.Hierarchy = 0; }\n"},
                                       {"Fix.h",
                                        "struct FFix { void Setup(int); };\n"
                                        "struct FBaseContext {}; struct FMyContext : FBaseContext { int Hierarchy; };\n"
                                        "USTRUCT(meta = (ExecuteContext = \"FMyContext\"))\n"
                                        "struct FAdd { GENERATED_BODY()\n"
                                        "    RIGVM_METHOD()\n    void Execute();\n"
                                        "    int A; int Result; };\n"},
                                       {"Far.h", "extern int A; extern int Result; void Setup(int);\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 3));
    ASSERT_STR_EQ(callers(&t, "FFix::Setup"), "2>Fix.h:1");
    ASSERT_STR_EQ(uses(&t, "FAdd::Result"), "value 3>Fix.h:7");
    ASSERT_STR_EQ(uses(&t, "FAdd::A"), "value 3>Fix.h:7");
    ASSERT_STR_EQ(uses(&t, "FMyContext::Hierarchy"), "value 3>Fix.h:2");
    close_tree(&t);
    PASS();
}

/* What includes stand for that the index has no file for. */
TEST(rules_generated_and_platform_headers) {
    static const source_t sources[] = {
        {"Main.cpp", "#include \"HAL/Thing.h\"\n#include \"Main.generated.h\"\nFWindowsThing T; int A = CPF_Edit;\n"},
        {"HAL/Thing.h", "#include COMPILED_PLATFORM_HEADER(Thing.h)\n"},
        {"Windows/WindowsThing.h", "struct FWindowsThing {};\n"},
        {"Engine/Source/Runtime/CoreUObject/Public/UObject/ObjectMacros.h", "enum { CPF_Edit = 1 };\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 4));
    ASSERT_STR_EQ(uses(&t, "FWindowsThing"), "type 3>Windows/WindowsThing.h:1");
    ASSERT_STR_EQ(uses(&t, "CPF_Edit"), "value 3>Engine/Source/Runtime/CoreUObject/Public/UObject/ObjectMacros.h:1");
    close_tree(&t);
    PASS();
}

/* ---- values by position ---- */

/* The hits of a question about writes: "line:column", '~' in front of those that are only likely. */
static const char *filled(const tree_t *t, const char *name) {
    static char text[CBM_SZ_4K];
    cbm_ref_query_t query = {.name = name, .writes = true, .source = true, .limit = 100};
    cbm_ref_result_t r;
    size_t len = 0;
    text[0] = '\0';
    if (!cbm_refs_uses(t->refs, &query, &r)) {
        return "failed";
    }
    for (int i = 0; i < r.count; i++) {
        const cbm_ref_hit_t *h = &r.hits[i];
        len += (size_t)snprintf(text + len, sizeof(text) - len, "%s%s%u:%u", i ? ", " : "",
                                h->reason   ? "?"
                                : h->likely ? "~"
                                            : "",
                                h->line, h->column);
    }
    cbm_ref_result_free(&r);
    return text;
}

static const char lists_cpp[] =
    "struct FBase { int Root; };\n"
    "struct FIn { int A; int B; };\n"
    "struct FItem : FBase { static int Count; int Id : 3; int : 4; bool bOk; FIn In; };\n"
    "struct FOwn { FOwn(int, int); int X; int Y; };\n"
    "class FHidden { int X; int Y; };\n"
    "struct FVirtual { virtual void f(); int X; int Y; };\n"
    "template <class T> struct TArray { void Add(const T &); }; template <class K, class V> struct TMap {};\n"
    "template <class K, class V> struct TPair {};"
    "void Take(int, const FItem &);\n"
    "FItem Give() { return {{1}, 2, true}; }\n"
    "const FItem Table[] = {\n"
    "    {{1}, 2, true, {3, 4}},\n"
    "    {1, 2, true, 3, 4},\n"
    "};\n"
    "struct FHost { FItem Own{{9}, 3, false}; TArray<FItem> Items;\n"
    "    FHost() : Own{{7}, 1, true} {}\n"
    "    void Run(FItem Other) {\n"
    "        Items.Add({{1}, 2, false});\n"
    "        Take(1, {{1}, 2, false});\n"
    "        FItem Copy{Other};\n"
    "        FItem Named({1}, 4, true);\n"
    "        Other = {{1}, 8, true};\n"
    "        TArray<FItem> Rows = {{{1}, 5, true}, {{2}, 6, false}};\n"
    "        TMap<int, FIn> Pairs = {{1, {2, 3}}};\n"
    "        FIn Flat[2] = {1, 2, 3, 4};\n"
    "        FOwn O{1, 2}; FHidden H{1, 2}; FVirtual V{1, 2};\n"
    "        FItem Short{{1}, 2};\n"
    "        Unknown({1, 2, true});\n"
    "        std::pair<int, int> Far = {1, 2};\n"
    "        auto F = [](int) -> FItem { return {{1}, 2, true}; };\n"
    "        TArray<FIn> One{{.A = 1}, {.A{2}}};\n"
    "    }\n"
    "};\n";

TEST(rules_a_list_fills_the_fields_in_their_order) {
    tree_t t;
    cbm_ref_result_t r;
    ASSERT_TRUE(open_source(&t, lists_cpp));
    /* Behind the base class; static members and bit fields without a name do not count. */
    ASSERT_STR_EQ(filled(&t, "FItem::bOk"), "9:32, 11:14, 12:12, 14:34, 15:27, 17:28, 18:26, 20:29, 21:26, 22:40, "
                                            "22:56, 29:53");
    ASSERT_STR_EQ(filled(&t, "FItem::Count"), "");
    /* Inner braces may be left out: then the values go to the base class and to the members of a member. */
    ASSERT_NOT_NULL(strstr(filled(&t, "FBase::Root"), "11:7, 12:6, "));
    ASSERT_STR_EQ(filled(&t, "FIn::A"), "11:21, 12:18, 23:38, 24:24, 24:30, 30:27, 30:37");
    ASSERT_STR_EQ(filled(&t, "FIn::B"), "11:24, 12:21, 23:41, 24:27, 24:33");
    /* Who has a constructor, something private or a virtual function is not filled like that. */
    ASSERT_STR_EQ(filled(&t, "FOwn::Y"), "");
    ASSERT_STR_EQ(filled(&t, "FHidden::Y"), "");
    ASSERT_STR_EQ(filled(&t, "FVirtual::Y"), "");
    /* Every hit is a write, and the one list whose type is unknown is counted, not the one with another name. */
    cbm_ref_query_t query = {.name = "FItem::bOk", .limit = 100, .writes = true};
    ASSERT_TRUE(cbm_refs_uses(t.refs, &query, &r));
    for (int i = 0; i < r.count; i++) {
        ASSERT_TRUE(r.hits[i].written);
    }
    ASSERT_NOT_NULL(strstr(r.incomplete_reason, "1 lists as {1, 2} may give it a value by its position"));
    cbm_ref_result_free(&r);
    /* All uses do not have them, and say so; but not for a class whose constructor does it. */
    query.writes = false;
    ASSERT_NOT_NULL(strstr(gaps(&t, cbm_refs_uses, query), "only found by relation=writes"));
    query.name = "FOwn::Y";
    ASSERT_NULL(strstr(gaps(&t, cbm_refs_uses, query), "relation=writes"));
    close_tree(&t);
    PASS();
}

TEST(rules_what_stands_in_front_of_a_field) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "#define UE_NONCOPYABLE(T) T(T &&) = delete;\n"
                                "#define DECLARE_LAYOUT(T) static int LayoutOf(T *);\n"
                                "struct FOne { union { int U; float V; }; struct { int P, Q; }; int Last; };\n"
                                "struct FTwo { int A;\n"
                                "#if WITH_EDITORONLY_DATA\n"
                                "    int B;\n"
                                "#endif\n"
                                "#if PLATFORM_MAC\n"
                                "    int C;\n"
                                "#endif\n"
                                "    int D;\n"
                                "#if WITH_SOMETHING\n"
                                "    int E;\n"
                                "#endif\n"
                                "    int F; };\n"
                                "struct FFixed { UE_NONCOPYABLE(FFixed) int X, Y; };\n"
                                "struct FLaid { DECLARE_LAYOUT(FLaid) int X, Y; };\n"
                                "struct FGrid { float M[2][2]; const char *Name; void (*Call)(int); int Last; };\n"
                                "struct FHolder { FGrid Grid; int Own; };\n"
                                "union UBoth { int I; float F; };\n"
                                "void Run(FGrid In) {\n"
                                "    FOne One = {1, 2, 3, 4};\n"
                                "    FOne Two = {{1}, {2, 3}, 4};\n"
                                "    FTwo Three{1, 2, 3, 4, 5};\n"
                                "    FFixed Four{1, 2};\n"
                                "    FLaid Five{1, 2};\n"
                                "    FGrid Six{{{1, 2}, {3, 4}}, \"a\", nullptr, 5};\n"
                                "    FGrid Seven{1, 2, 3, 4, \"a\", nullptr, 5};\n"
                                "    FHolder Eight{In, 6};\n"
                                "    FHolder Nine{Strange(), 6};\n"
                                "    UBoth Ten{1};\n"
                                "}\n"));
    ASSERT_STR_EQ(filled(&t, "FOne::U"), "22:17, 23:18");
    ASSERT_STR_EQ(filled(&t, "FOne::V"), "");
    ASSERT_STR_EQ(filled(&t, "FOne::P"), "22:20, 23:23");
    ASSERT_STR_EQ(filled(&t, "FOne::Q"), "22:23, 23:26");
    ASSERT_STR_EQ(filled(&t, "FOne::Last"), "22:26, 23:30");
    /* What nobody knows about a condition makes the places behind it only likely. */
    ASSERT_STR_EQ(filled(&t, "FTwo::B"), "24:19");
    ASSERT_STR_EQ(filled(&t, "FTwo::C"), "");
    ASSERT_STR_EQ(filled(&t, "FTwo::D"), "24:22");
    ASSERT_STR_EQ(filled(&t, "FTwo::E"), "~24:25");
    ASSERT_STR_EQ(filled(&t, "FTwo::F"), "~24:28");
    /* A macro can declare a constructor, or something else that has the name of the class in it. */
    ASSERT_STR_EQ(filled(&t, "FFixed::Y"), "");
    ASSERT_STR_EQ(filled(&t, "FLaid::Y"), "26:19");
    ASSERT_STR_EQ(filled(&t, "FGrid::Name"), "27:33, 28:29");
    ASSERT_STR_EQ(filled(&t, "FGrid::Call"), "27:38, 28:34");
    ASSERT_STR_EQ(filled(&t, "FGrid::Last"), "27:47, 28:43");
    /* A value for all of a member; if its type is unknown, it may as well be the first of its parts. */
    ASSERT_STR_EQ(filled(&t, "FHolder::Own"), "29:23, ~30:29");
    ASSERT_STR_EQ(filled(&t, "UBoth::I"), "31:15");
    ASSERT_STR_EQ(filled(&t, "UBoth::F"), "");
    close_tree(&t);
    PASS();
}

/* Lists that a pointer, a stored function or a std::initializer_list takes. */
TEST(rules_a_list_for_what_something_else_names) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "template <class F> struct TFunction {};\n"
                                "struct FItem { int Id; bool bOk; };\n"
                                "void Take(int, std::initializer_list<FItem> Items);\n"
                                "struct FHost { TFunction<void(FItem, int)> OnDone; FItem *Rows;\n"
                                "    void Run(TFunction<void(int, const FItem &)> Local) {\n"
                                "        FItem *P = Rows;\n"
                                "        *P = {1, true};\n"
                                "        OnDone({2, true}, 1);\n"
                                "        Local(1, {3, true});\n"
                                "        Take(1, {{4, true}, {5, false}});\n"
                                "        int C = 2 * P[0].Id;\n"
                                "    }\n"
                                "};\n"));
    ASSERT_STR_EQ(filled(&t, "FItem::bOk"), "7:18, 8:20, 9:22, 10:22, 10:33");
    ASSERT_STR_EQ(filled(&t, "FItem::Id"), "7:15, 8:17, 9:19, 10:19, 10:30");
    close_tree(&t);
    PASS();
}

/* The file with the list need not name the class, only know it. */
TEST(rules_a_list_in_a_file_without_the_name_of_the_class) {
    static const source_t sources[] = {
        {"Main.cpp", "#include \"Queue.h\"\nvoid FQueue::Run(int Id) { Pending.Add({Id, true}); }\n"},
        {"Queue.h", "#include \"Item.h\"\nstruct FQueue { TArray<FItem> Pending; void Run(int); };\n"},
        {"Item.h", "template <class T> struct TArray { void Add(const T &); };\nstruct FItem { int Id; bool bOk; };\n"},
        {"Other.cpp",
         "struct FItem { bool bOk; int Id; };\nFItem Mine{true, 1};\nvoid Far() { Pending.Add({1, 2}); }\n"},
    };
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 4));
    cbm_ref_query_t query = {.name = "FItem::bOk", .declared_in = "Item.h", .limit = 10, .writes = true};
    ASSERT_STR_EQ(ask_with(&t, cbm_refs_uses, query), "value 2>Item.h:2");
    ASSERT_NULL(strstr(gaps(&t, cbm_refs_uses, query), "lists as"));
    close_tree(&t);
    PASS();
}

/* The text of the macro begins with its argument, in parentheses. */
TEST(rules_a_macro_that_begins_with_what_it_assigns) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "#define PREPARE_STATEMENT(VAR) \\\n"
                                "    (VAR) = Database.PrepareStatement<F##VAR>(ESQLite::Persistent); \\\n"
                                "    if (!(VAR).IsValid()) { return false; }\n"
                                "#define GROW(x) ((x) += 1)\n"
                                "#define TEST(x) (x)\n"
                                "#define CALL(x, y) (x)(y)\n"
                                "struct FHost { int Begin, Count;\n"
                                "    bool Run() {\n"
                                "        PREPARE_STATEMENT(Begin);\n"
                                "        GROW(Count);\n"
                                "        TEST(Count);\n"
                                "        CALL(Count, Begin);\n"
                                "    }\n"
                                "};\n"));
    ASSERT_STR_EQ(writers(&t, "FHost::Begin"), "value 9>7");
    ASSERT_STR_EQ(writers(&t, "FHost::Count"), "value 10>7");
    close_tree(&t);
    PASS();
}

/* ---- types that are only named ---- */

TEST(rules_the_type_of_a_function_makes_no_object) {
    tree_t t;
    ASSERT_TRUE(
        open_source(&t, "struct FReply { FReply(); FReply(bool); }; struct FHost {};\n"
                        "template <class F> struct TFunction {}; template <class F> struct TDelegate {};\n"
                        "template <class A, class B> struct TPair {};\n"
                        "#define DECLARE_DELEGATE_RetVal(R, Name) typedef TDelegate<R()> Name;\n"
                        "#define UE_NONCOPYABLE(T) T(T &&) = delete; T(const T &) = delete;\n"
                        "#define IMPLEMENT(T, Name) static void *Make##Name() { return new T(); }\n"
                        "DECLARE_DELEGATE_RetVal(FReply, FOnClick)\n"
                        "using FPlain = FReply (*)(int);\n"
                        "using FMember = FReply (FHost::*)(int);\n"
                        "void Take(TFunction<FReply()> A, TFunction<const FReply(int)> B, TPair<int, FReply(int)> C);\n"
                        "struct FFixed { UE_NONCOPYABLE(FReply) };\n"
                        "IMPLEMENT(FReply, Reply)\n"
                        "void Run(int a, bool b) {\n"
                        "    bool c = a < int(FReply(b), 1);\n"
                        "    Use(FReply(true));\n"
                        "    FReply(*b);\n"
                        "}\n"));
    ASSERT_STR_EQ(callers(&t, "FReply::FReply"), "construct 12>1, construct 14>1, construct 15>1, construct 16>1");
    ASSERT_NOT_NULL(strstr(uses(&t, "FReply"), "type 7>1, type 8>1, type 9>1, type 10>1, type 10>1, type 10>1"));
    close_tree(&t);
    PASS();
}

/* Two copies of a project: a header that only declares the class belongs to the copy that it stands in. */
TEST(rules_the_nearest_of_two_similar_trees) {
    static const source_t sources[] = {
        {"Game/UI/Bar.h", "class UBar { int A; };\n"},
        {"Game/Enemy.h", "class UBar;\nstruct FEnemy {\nUBar *Bar;\n};\n"},
        {"Game/Enemy.cpp", "#include \"Enemy.h\"\n#include \"UI/Bar.h\"\n"},
        {"Game/Other.cpp", "#include \"UI/Bar.h\"\n"},
        {"Game/Spawner.cpp", "#include \"Enemy.h\"\n"},
        {"Game/Door.cpp", "#include \"Enemy.h\"\n"},
        {"Templates/Game/UI/Bar.h", "class UBar { int A; };\n"},
        {"Templates/Game/Enemy.h", "class UBar;\nstruct FEnemy {\nUBar *Bar;\n};\n"},
        {"Templates/Game/Enemy.cpp", "#include \"Enemy.h\"\n#include \"UI/Bar.h\"\n"},
        {"Templates/Game/Spawner.cpp", "#include \"Enemy.h\"\n"},
        {"Templates/Game/Loose.h", "class UBar;\nextern\nUBar *Loose;\n"},
        {"Templates/Game/Loose.cpp", "#include \"Loose.h\"\n"},
    };
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, sizeof(sources) / sizeof(sources[0])));
    /* One of three files that include it sees a definition: likely that one. Of two files: that is enough. */
    ASSERT_STR_EQ(certainty_of(&t, "UBar", "Game/Enemy.h"), "3~>Game/UI/Bar.h");
    ASSERT_STR_EQ(certainty_of(&t, "UBar", "Templates/Game/Enemy.h"), "3>Templates/Game/UI/Bar.h");
    /* Nobody sees one: the nearest, though more files see the other one. */
    ASSERT_STR_EQ(certainty_of(&t, "UBar", "Templates/Game/Loose.h"), "3~>Templates/Game/UI/Bar.h");
    close_tree(&t);
    PASS();
}

/* ---- branches of the preprocessor ---- */

TEST(rules_members_behind_two_branches) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "struct FBase { FBase(int); };\n"
                                "struct FHost : FBase { int A, B, C;\n"
                                "    FHost(int In)\n"
                                "#if WITH_SOMETHING\n"
                                "        : FBase(1),\n"
                                "          A(In)\n"
                                "#else\n"
                                "        : FBase(2)\n"
                                "        , B(In)\n"
                                "#endif\n"
                                "        , C(In)\n"
                                "    {}\n"
                                "};\n"));
    ASSERT_STR_EQ(writers(&t, "FHost::A"), "value 6>2");
    ASSERT_STR_EQ(writers(&t, "FHost::B"), "value 9>2");
    ASSERT_STR_EQ(writers(&t, "FHost::C"), "value 11>2");
    ASSERT_STR_EQ(callers(&t, "FBase::FBase"), "construct 5>1, construct 8>1");
    close_tree(&t);
    PASS();
}

/* The class and the code that uses it are switched off together. */
TEST(rules_code_that_is_switched_off_means_its_own_members) {
    static const source_t sources[] = {{"Main.cpp", "#include \"Info.h\"\n"
                                                    "void Live(FInfo &I) { I.bError = true; }\n"
                                                    "#if PLATFORM_MAC\n"
                                                    "void FInfo::Read() {\n    bError = true;\n}\n"
                                                    "#endif\n"},
                                       {"Info.h", "struct IInfo { bool bError; };\n"
                                                  "struct FInfo : IInfo {\n"
                                                  "#if PLATFORM_MAC\n"
                                                  "    bool bError; void Read();\n"
                                                  "#endif\n"
                                                  "};\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 2));
    ASSERT_STR_EQ(writers(&t, "FInfo::bError"), "value 5>Info.h:4");
    ASSERT_STR_EQ(writers(&t, "IInfo::bError"), "value 2>Info.h:1");
    close_tree(&t);
    PASS();
}

TEST(rules_a_static_member_is_built_where_it_is_defined) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "struct FName { FName(const char *); }; struct FNames { typedef FName Type; };\n"
                                "struct FKeys { static const FNames::Type One; static const FName Two; };\n"
                                "const FNames::Type FKeys::One(\"One\");\n"
                                "const FName FKeys::Two(\"Two\");\n"));
    ASSERT_STR_EQ(callers(&t, "FName::FName"), "construct 3>1, construct 4>1");
    close_tree(&t);
    PASS();
}

/* ---- what may be missing ---- */

/* An unresolved place that cannot write the value is only counted. */
TEST(rules_unresolved_places_that_write_nothing) {
    tree_t t;
    cbm_ref_result_t r;
    ASSERT_TRUE(open_source(&t, "struct FHit { float Distance; };\n"
                                "void Run(FStrange &S, float x) {\n"
                                "    S.Distance = 1;\n"
                                "    S.Distance += x;\n"
                                "    Fill(S.Distance);\n"
                                "    float *P = &S.Distance;\n"
                                "    if (x < S.Distance) { x = S.Distance; }\n"
                                "    S.Distance(1);\n"
                                "    S.Distance->Go();\n"
                                "}\n"));
    cbm_ref_query_t query = {.name = "FHit::Distance", .limit = 100, .writes = true};
    ASSERT_STR_EQ(writers(&t, "FHit::Distance"), "3?, 4?, 5?, 6?");
    ASSERT_TRUE(cbm_refs_uses(t.refs, &query, &r));
    ASSERT_EQ(r.unlikely, 4);
    cbm_ref_result_free(&r);
    query.writes = false;
    ASSERT_TRUE(cbm_refs_uses(t.refs, &query, &r));
    ASSERT_EQ(r.by_certainty[CBM_REF_UNRESOLVED], 8);
    cbm_ref_result_free(&r);
    close_tree(&t);
    PASS();
}

TEST(rules_overrides_behind_an_unknown_base) {
    tree_t t;
    ASSERT_TRUE(open_source(&t,
                            "struct UGame { virtual void Init(); virtual void Exit(); };\n"
                            "struct UFar : UCommonGame { virtual void Init() override; };\n"
                            "struct UFarther : UFar { virtual void Init() override; };\n"
                            "struct UPlain { virtual void Init(); }; struct UWide : UOther { void Init(int); };\n"));
    cbm_ref_query_t query = {.name = "UGame::Init", .limit = 10};
    ASSERT_STR_EQ(overriders(&t, "UGame::Init"), "");
    ASSERT_NOT_NULL(strstr(gaps(&t, cbm_refs_overriders, query),
                           "2 classes with such a function have a base class that is not in the index"));
    query.name = "UGame::Exit";
    ASSERT_STR_EQ(gaps(&t, cbm_refs_overriders, query), "");
    close_tree(&t);
    PASS();
}

/* ---- operators that only seem to be called ---- */

TEST(rules_templates_that_take_everything) {
    static const char text[] =
        "template <class A, class B> bool operator==(const A &L, const B &R) { return L.IsSame(R); }\n"
        "namespace Filter { struct FNode {}; template <class A, class B> int operator&&(A, B); }\n"
        "enum class EKind { One }; struct FName { bool IsSame(const FName &) const; }; struct FPlain { int V; };\n"
        "template <class T> constexpr bool TIsPod_V = false;\n"
        "template <> constexpr bool TIsPod_V<const FName> = true;\n"
        "bool Run(EKind K, FName N, FPlain P, FPlain *Q, Filter::FNode F) {\n"
        "    bool A = K == EKind::One;\n"
        "    bool B = N == N;\n"
        "    bool C = Q && P;\n"
        "    int D = F && F;\n"
        "    return TIsPod_V<FName>;\n"
        "}\n";
    tree_t t;
    ASSERT_TRUE(open_source(&t, text));
    ASSERT_STR_EQ(callers(&t, "operator=="), "8>1");
    ASSERT_STR_EQ(callers(&t, "Filter::operator&&"), "10>2");
    close_tree(&t);
    PASS();
}

/* ---- objects that somebody else makes ---- */

/* Like uses(), with '~' for what is only likely: "12~>1" */
static const char *makers(const tree_t *t, const char *name) {
    static char text[CBM_SZ_4K];
    cbm_ref_query_t query = {.name = name, .limit = 100};
    cbm_ref_result_t r;
    size_t len = 0;
    text[0] = '\0';
    if (!cbm_refs_callers(t->refs, &query, &r)) {
        return "failed";
    }
    for (int i = 0; i < r.count; i++) {
        const cbm_ref_hit_t *h = &r.hits[i];
        len += (size_t)snprintf(text + len, sizeof(text) - len, "%s%u%s>%u", i ? ", " : "", h->line,
                                h->reason   ? "?"
                                : h->likely ? "~"
                                            : "",
                                h->to ? h->to->line : 0);
    }
    cbm_ref_result_free(&r);
    return text;
}

TEST(rules_makers_with_more_template_arguments) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "enum class ESPMode { NotThreadSafe, ThreadSafe }; struct FFree {}; struct FPlain {};\n"
                                "struct FThing { FThing(int); FThing(int, bool); };\n"
                                "template <class T, ESPMode M> T *MakeShared(int a);\n"
                                "template <class T> struct TInPlaceType {}; template <class... T> struct TVariant {};\n"
                                "struct FHost { TVariant<int, FThing> Value;\n"
                                "    void Run(TVariant<FThing> V) {\n"
                                "        MakeShared<FThing, ESPMode::ThreadSafe>(1);\n"
                                "        MakeUnique<FThing, FFree>(1, true);\n"
                                "        MakeRefCount<const FThing>(1);\n"
                                "        Value.Emplace<FThing>(1, false);\n"
                                "        TVariant<int, FThing> Other(TInPlaceType<FThing>(), 1, true);\n"
                                "        std::variant<int, FThing> Third(std::in_place_type<FThing>, 1);\n"
                                "        MakeShared<FPlain, ESPMode::ThreadSafe>();\n"
                                "        std::make_unique<class FThing>(1);\n"
                                "        Cast<FThing>(1); TPair<FThing, int>(1, 2); TFunction<FThing(int)> F;\n"
                                "        MakeUnique<FFree, FThing>(1);\n"
                                "    }\n"
                                "};\n"));
    ASSERT_STR_EQ(makers(&t, "FThing"), "7>2, 8>2, 9>2, 10>2, 11>2, 12>2, 14>2");
    ASSERT_STR_EQ(callers(&t, "FThing::FThing"),
                  "construct 7>2, construct 8>2, construct 9>2, construct 10>2, construct 11>2, construct 12>2, "
                  "construct 14>2");
    ASSERT_STR_EQ(makers(&t, "FPlain"), "13~>1");
    close_tree(&t);
    PASS();
}

TEST(rules_objects_with_a_list_behind_an_equals_sign) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "struct FPlain { int A; int B; }; FPlain Make();\n"
                                "struct FThing { FThing(int); FThing(int, bool); };\n"
                                "const FPlain Global = {1, 2};\n"
                                "void Run(int V) {\n"
                                "    FPlain One = {V, 2};\n"
                                "    const FPlain Two = {};\n"
                                "    FThing Three = {1, true};\n"
                                "    FThing Four = {V};\n"
                                "    FPlain Five = Make();\n"
                                "    int Six = {1};\n"
                                "    One = {3, 4};\n"
                                "}\n"));
    ASSERT_STR_EQ(makers(&t, "FPlain"), "3>1, 5>1, 6>1");
    ASSERT_STR_EQ(makers(&t, "FThing"), "7>2, 8>2");
    ASSERT_STR_EQ(callers(&t, "FThing::FThing"), "construct 7>2, construct 8>2");
    close_tree(&t);
    PASS();
}

/* What a function template does is in its body. */
TEST(rules_function_templates_that_make_an_object) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "struct FNode { FNode(int); }; struct FOther { FOther(int); };\n"
                                "template <class T, class... A> T *Build(A &&...Args) {\n"
                                "    return new (Alloc()) T(Forward<A>(Args)...);\n"
                                "}\n"
                                "struct FGraph {\n"
                                "    template <class T> T *AddNode(int A) { return Keep(Build<T>(A)); }\n"
                                "    template <class A, typename T> T *AddPair(int V) { return MakeShared<T>(V); }\n"
                                "    template <class T> T *Find(int A) { return static_cast<T *>(nullptr); }\n"
                                "};\n"
                                "struct FFinder { template <class T> T *AddNode(int A) { return nullptr; } };\n"
                                "void Run(FGraph &G, FFinder &F, FStrange &S) {\n"
                                "    G.AddNode<FNode>(1);\n"
                                "    G.AddPair<FOther, FNode>(1);\n"
                                "    G.Find<FNode>(1);\n"
                                "    F.AddNode<FNode>(1);\n"
                                "    S.AddNode<FNode>(1);\n"
                                "}\n"));
    ASSERT_STR_EQ(makers(&t, "FNode"), "12~>1, 13~>1");
    ASSERT_NOT_NULL(strstr(gaps(&t, cbm_refs_callers, (cbm_ref_query_t){.name = "FNode"}),
                           "1 places hand the class to a function template"));
    ASSERT_STR_EQ(makers(&t, "FOther"), "");
    close_tree(&t);
    PASS();
}

/* Unreal's objects are made without arguments for their constructor. */
TEST(rules_the_constructor_of_an_object) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "struct FObjectInitializer { int A; }; struct FVTableHelper { int A; };\n"
                                "class UPlain { public: UPlain(); UPlain(FVTableHelper &H); };\n"
                                "class UInit { public: UInit(const FObjectInitializer &I); };\n"
                                "class AOdd { public: AOdd(int A); };\n"
                                "class UNone { public: int A; };\n"
                                "void Run(UObject *Outer, UWorld *World) {\n"
                                "    NewObject<UPlain>(Outer);\n"
                                "    CreateDefaultSubobject<class UInit>(TEXT(\"A\"));\n"
                                "    CreateDefaultSubobject<UPlain, UInit>(TEXT(\"B\"));\n"
                                "    World->SpawnActor<AOdd>(1);\n"
                                "    NewObject<UNone>(Outer, FName(\"A\"));\n"
                                "}\n"));
    ASSERT_STR_EQ(makers(&t, "UPlain::UPlain"), "7~>2");
    ASSERT_STR_EQ(makers(&t, "UPlain"), "7~>2");
    ASSERT_STR_EQ(makers(&t, "UInit::UInit"), "8~>3, 9~>3");
    ASSERT_STR_EQ(makers(&t, "AOdd::AOdd"), "");
    ASSERT_NOT_NULL(strstr(gaps(&t, cbm_refs_callers, (cbm_ref_query_t){.name = "AOdd::AOdd"}),
                           "1 more place makes an object of the class"));
    ASSERT_STR_EQ(makers(&t, "AOdd"), "10~>4");
    ASSERT_STR_EQ(makers(&t, "UNone"), "11~>5");
    close_tree(&t);
    PASS();
}

TEST(rules_a_class_in_a_function_with_a_macro_in_front) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "#define MY_ENABLE\n#define MY_ALIGN(n)\n"
                                "void Run(int A) {\n"
                                "    struct MY_ENABLE FProxy { FProxy(int); int X; };\n"
                                "    class MY_ALIGN(8) MY_ENABLE FSecond : public FProxy { public: FSecond(int); };\n"
                                "    struct MY_ENABLE FProxy Old(1);\n"
                                "    FProxy One(A);\n"
                                "    FSecond Two(A);\n"
                                "    struct FThird *Three = 0;\n"
                                "}\n"));
    ASSERT_STR_EQ(callers(&t, "FProxy::FProxy"), "construct 6>4, construct 7>4");
    ASSERT_STR_EQ(callers(&t, "FSecond"), "construct 8>5");
    ASSERT_STR_EQ(uses(&t, "FProxy"), "type 5>4, type 6>4, type 7>4");
    close_tree(&t);
    PASS();
}

/* ---- more values by position ---- */

/* The class and the lists are switched off together; a field that is switched off alone has no known place. */
TEST(rules_lists_for_a_class_that_is_switched_off) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "#if PLATFORM_MAC\n"
                                "struct FSym { const char *Name; int Value;\n"
                                "    union { int I; float F; };\n"
                                "#if PLATFORM_LINUX\n"
                                "    int Late;\n"
                                "#endif\n"
                                "    int Last;\n"
                                "};\n"
                                "const FSym Syms[] = {{\"a\", 1, {2}, 3}};\n"
                                "#endif\n"
                                "#if WHO_KNOWS\n"
                                "struct FMaybe { int A; int B; };\n"
                                "FMaybe Make() { return {1, 2}; }\n"
                                "#endif\n"));
    ASSERT_STR_EQ(filled(&t, "FSym::Value"), "9:28");
    ASSERT_STR_EQ(filled(&t, "FSym::I"), "9:32");
    ASSERT_STR_EQ(filled(&t, "FSym::Last"), "9:36");
    ASSERT_STR_EQ(filled(&t, "FMaybe::B"), "13:28");
    cbm_ref_query_t query = {.name = "FSym::Late", .writes = true};
    ASSERT_NOT_NULL(strstr(gaps(&t, cbm_refs_uses, query), "its place among the fields"));
    query.name = "FSym::F";
    ASSERT_NULL(strstr(gaps(&t, cbm_refs_uses, query), "its place among the fields"));
    close_tree(&t);
    PASS();
}

TEST(rules_rows_behind_lines_of_the_preprocessor) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "struct FRow { int Id; bool bOk; };\n"
                                "const FRow Rows[] = {\n"
                                "#if WITH_EDITOR\n"
                                "    {1, true},\n"
                                "#elif WHO_KNOWS\n"
                                "    {2, true},\n"
                                "#else\n"
                                "    {3, true},\n"
                                "#endif\n"
                                "    {4, true},\n"
                                "#define NOTHING(a) {a}\n"
                                "#include \"More.inl\"\n"
                                "    {5, true},\n"
                                "};\n"
                                "enum class EKind\n"
                                "#if WITH_EDITOR\n"
                                "    : int\n"
                                "#endif\n"
                                "{ A, B };\n"));
    ASSERT_STR_EQ(filled(&t, "FRow::bOk"), "4:9, 6:9, 8:9, 10:9, 13:9");
    close_tree(&t);
    PASS();
}

/* No symbol of the index is around them. */
TEST(rules_lists_in_macro_calls_at_file_level) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "#define VALUES(...)\n"
                                "struct FIn { int A; int B; }; struct FItem { int Id; FIn In; };\n"
                                "namespace Tests {\n"
                                "VALUES(One, Make(\n"
                                "    FItem{1, {2, 3}},\n"
                                "    FItem{4, {5, 6}}))\n"
                                "struct FMore : public FItem { VALUES(1) };\n"
                                "VALUES(Two, TArray<FItem>{{7, {8, 9}}, {10, {11, 12}}});\n"
                                "}\n"));
    ASSERT_STR_EQ(filled(&t, "FItem::In"), "5:14, 6:14, 8:31, 8:45");
    ASSERT_STR_EQ(filled(&t, "FIn::B"), "5:18, 6:18, 8:35, 8:50");
    close_tree(&t);
    PASS();
}

TEST(rules_lists_in_containers) {
    tree_t t;
    ASSERT_TRUE(open_source(
        &t, "struct FItem { int Id; bool bOk; }; struct FName { FName(const char *); };\n"
            "struct FEntry { FName Name; FItem Item; };\n"
            "template <class T, class A> struct TArray { TArray(std::initializer_list<T>); void Add(T &&);\n"
            "    void Insert(std::initializer_list<T> L, int I); void Insert(const TArray<T> &L, int I);\n"
            "    void Insert(const T &V, int I); };\n"
            "template <class T> struct FAlloc {}; template <class K, class V> struct TPair {};\n"
            "template <class T> using Vector = std::vector<T, FAlloc<T>>;\n"
            "template <class T> using TMine = TArray<T, FAlloc<T>>;\n"
            "template <class T> struct Matrix { T Cells[2]; int Rank; };\n"
            "struct FItems : TArray<FItem> { using TArray::TArray; };\n"
            "struct FHost { static const TMine<FItem> Table; static Vector<Matrix<FItem>> Deep; };\n"
            "const TMine<FItem> FHost::Table = {{1, true}, {2, false}};\n"
            "Vector<Matrix<FItem>> FHost::Deep = {{{{3, true}, {4, true}}, 9}};\n"
            "void Run(int A, FItem &Known, FStrange &S) {\n"
            "    std::vector<FItem> V({{5, true}});\n"
            "    V.push_back({6, true});\n"
            "    V.insert(V.begin(), {7, true});\n"
            "    V.insert(V.begin(), {{8, true}, Known});\n"
            "    V[0] = {9, true};\n"
            "    TArray<FItem> T;\n"
            "    T.Insert({10, true}, 0);\n"
            "    T.Insert({{11, true}, {12, true}}, 0);\n"
            "    std::array<FItem, 2> R = {{{13, true}, {14, true}}};\n"
            "    std::array<FItem, 1> Q = {{15, true}};\n"
            "    std::map<int, FItem> M = {{1, {16, true}}};\n"
            "    FItems I = {{17, true}};\n"
            "    TArray<FEntry> E; E.Insert({\"a\", {18, true}}, 0);\n"
            "    Use(std::vector<FItem>{{19, true}}, TArray<FItem>({{20, true}}));\n"
            "    S.Go({21, true});\n"
            "}\n"));
    ASSERT_STR_EQ(filled(&t, "FItem::bOk"),
                  "12:40, 12:51, 13:44, 13:55, 15:31, 16:21, 17:29, 18:30, 19:16, 21:19, 22:20, 22:32, 23:37, 23:49, "
                  "24:36, 25:40, ~26:22, 27:43, 28:33, 28:61");
    ASSERT_STR_EQ(filled(&t, "Matrix::Rank"), "13:63");
    ASSERT_STR_EQ(filled(&t, "FEntry::Item"), "27:38");
    ASSERT_NOT_NULL(strstr(gaps(&t, cbm_refs_uses, (cbm_ref_query_t){.name = "FItem::bOk", .writes = true}),
                           "1 lists as {1, 2} may"));
    close_tree(&t);
    PASS();
}

/* A part of a unity file sees the class only where it is included. */
TEST(rules_lists_in_files_that_do_not_see_the_class) {
    static const source_t sources[] = {
        {"Main.cpp", "#include \"Item.h\"\n#include \"Part.inl\"\n"},
        {"Item.h", "struct FItem { int Id; bool bOk; };\n"},
        {"Part.inl", "FItem Make() { return FItem{1, true}; }\nvoid Go() { Strange.Go({2, true}); }\n"},
        {"Alone.c", "struct FItem Second = {3, true};\n"},
        {"Far.cpp", "struct FItem { bool bOk; int Id; };\nFItem Mine{true, 4};\nvoid Go() { Strange.Go({1, 2}); }\n"},
    };
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 5));
    cbm_ref_query_t query = {.name = "FItem::bOk", .declared_in = "Item.h", .limit = 10, .writes = true};
    ASSERT_STR_EQ(ask_with(&t, cbm_refs_uses, query), "value Alone.c:1>Item.h:1, value Part.inl:1>Item.h:1");
    ASSERT_NOT_NULL(strstr(gaps(&t, cbm_refs_uses, query), "1 lists as {1, 2} may"));
    cbm_ref_result_t r;
    ASSERT_TRUE(cbm_refs_uses(t.refs, &query, &r));
    ASSERT_EQ(r.likely, 2);
    cbm_ref_result_free(&r);
    close_tree(&t);
    PASS();
}

/* Like uses(), with '~' in front of the '>' for what is only likely. */
static const char *marked_uses(const tree_t *t, const char *name) {
    static char text[CBM_SZ_4K];
    cbm_ref_query_t query = {.name = name, .limit = 100};
    cbm_ref_result_t r;
    size_t len = 0;
    text[0] = '\0';
    if (!cbm_refs_uses(t->refs, &query, &r)) {
        return "failed";
    }
    for (int i = 0; i < r.count; i++) {
        const cbm_ref_hit_t *h = &r.hits[i];
        bool known = h->use != CBM_REF_CALL && h->use != CBM_REF_UNKNOWN;
        len += (size_t)snprintf(text + len, sizeof(text) - len, "%s%s%s", i ? ", " : "",
                                known ? cbm_ref_use_name((cbm_ref_use_t)h->use) : "", known ? " " : "");
        len += put_place(text + len, sizeof(text) - len, t, h->path, h->line);
        len += (size_t)snprintf(text + len, sizeof(text) - len, "%s", !h->to ? "?" : h->likely ? "~>" : ">");
        if (h->to) {
            len += put_place(text + len, sizeof(text) - len, t, h->to->path, h->to->line);
        }
    }
    cbm_ref_result_free(&r);
    return text;
}

/* ---- headers that the build puts in front of a source ---- */

static const char game_pch[] = "#include \"Base.h\"\n"
                               "class UGame;\n"
                               "namespace MyGame { extern UGame *Instance; }\n"
                               "void Late();\n";

TEST(rules_the_precompiled_header_of_a_module) {
    static const source_t sources[] = {
        {"Game/Use.cpp", "#include \"Use.h\"\nvoid Run() { MyGame::Instance->Send(1); }\n"},
        {"Game/Use.h", "inline void Early() { MyGame::Instance->Send(2); }\n"},
        {"Game/MyGame.Build.cs", "public class MyGame : ModuleRules {\n"
                                 "  public MyGame(ReadOnlyTargetRules Target) : base(Target) {\n"
                                 "    PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;\n"
                                 "    // PrivatePCHHeaderFile = \"Old.h\";\n"
                                 "    PrivatePCHHeaderFile = \"MyGamePCH.h\";\n  }\n}\n"},
        {"Game/MyGamePCH.h", game_pch},
        {"Game/Base.h", "#pragma once\ninline void Alone() { Late(); }\n"},
        {"Game/Game.h", "class UGame { public: void Send(int); };\n"},
        {"Game/Plain.c", "void Plain() { Instance(); Shared(); }\n"},
        /* A module in a folder of the first one has its own rules, and one outside of it none of its headers. */
        {"Game/Tools/MyTools.Build.cs",
         "class MyTools : ModuleRules { MyTools() { PCHUsage = PCHUsageMode.NoPCHs; } }\n"},
        {"Game/Tools/Tool.cpp", "#include \"../Use.h\"\nvoid Tool() { Shared(); }\n"},
        {"Game/Shared.h", "void Shared();\n"},
        {"Other/Other.cpp", "#include \"../Game/Use.h\"\nvoid Far() { Shared(); }\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 11));
    /* The class is only declared in the precompiled header: its definition is the only one there is. */
    ASSERT_STR_EQ(callers(&t, "UGame::Send"), "2>Game/Game.h:1, Game/Use.h:1>Game/Game.h:1");
    ASSERT_STR_EQ(marked_uses(&t, "MyGame::Instance"),
                  "value 2>Game/MyGamePCH.h:3, value Game/Use.h:1>Game/MyGamePCH.h:3, Game/Plain.c:1?");
    /* What the precompiled header includes itself comes before the end of it. */
    ASSERT_STR_EQ(marked_uses(&t, "Late"), "Game/Base.h:2~>Game/MyGamePCH.h:4");
    /* What nobody names with its scope is not guessed. */
    ASSERT_STR_EQ(uses(&t, "Shared"), "Game/Plain.c:1?, Game/Tools/Tool.cpp:2?, Other/Other.cpp:2?");
    close_tree(&t);
    PASS();
}

TEST(rules_a_forced_header_under_a_condition) {
    static const source_t sources[] = {
        {"Game/Private/Use.cpp", "void Run() { Always(); Sometimes(); Forced(); }\n"},
        {"Game/MyGame.Build.cs", "public class MyGame : ModuleRules {\n"
                                 "  public MyGame(ReadOnlyTargetRules Target) : base(Target) {\n"
                                 "    if (Target.bBuildEditor) { PrivatePCHHeaderFile = \"../Shared/Some.h\"; }\n"
                                 "    ForceIncludeFiles.Add(\"Private/All.h\");\n  }\n}\n"},
        {"Game/Private/All.h", "void Always();\n"},
        {"Shared/Some.h", "void Sometimes();\n"},
        {"Shared/Forced.h", "void Forced();\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 5));
    ASSERT_STR_EQ(marked_uses(&t, "Always"), "1>Game/Private/All.h:1");
    ASSERT_STR_EQ(marked_uses(&t, "Sometimes"), "1~>Shared/Some.h:1");
    ASSERT_STR_EQ(marked_uses(&t, "Forced"), "1?");
    close_tree(&t);
    PASS();
}

/* A name with its scope that no other file has is likely meant, though no #include leads there. */
TEST(rules_a_name_with_its_scope_that_is_the_only_one) {
    static const source_t sources[] = {
        {"Main.cpp", "void Run() {\n"
                     "  Only::Call();\n"
                     "  Twice::Call2();\n"
                     "  FOnly::Make();\n"
                     "  Lib::Zip();\n"
                     "  Bare();\n"
                     "  ::Bare2();\n"
                     "  TMap<int, int>::Bare2();\n"
                     "}\n"},
        {"Only.h",
         "namespace Only { void Call(); void Bare(); }\nstruct FOnly { static void Make(); };\nvoid Bare2();\n"},
        {"One.h", "namespace Twice { void Call2(); }\n"},
        {"Two.h", "namespace Twice { void Call2(); }\n"},
        {"ThirdParty/lib/lib.h", "namespace Lib { void Zip(); }\n"},
        {"ThirdParty/lib/lib.cpp", "void Own() { Only::Call(); }\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 6));
    ASSERT_STR_EQ(marked_uses(&t, "Only::Call"), "2~>Only.h:1, ThirdParty/lib/lib.cpp:1?");
    ASSERT_STR_EQ(marked_uses(&t, "FOnly::Make"), "4~>Only.h:2");
    ASSERT_STR_EQ(marked_uses(&t, "Twice::Call2"), "3?");
    ASSERT_STR_EQ(marked_uses(&t, "Lib::Zip"), "5?");
    ASSERT_STR_EQ(marked_uses(&t, "Only::Bare"), "6?");
    /* A sign at the start says little: it may stand behind something else. */
    ASSERT_STR_EQ(marked_uses(&t, "Bare2"), "7?, 8?");
    close_tree(&t);
    PASS();
}

TEST(rules_a_namespace_that_takes_in_another_one) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "namespace xml { struct Element { int Size; }; }\n"
                                "namespace list { struct Node {}; struct Hidden {}; }\n"
                                "namespace UI { using namespace xml; using list::Node; }\n"
                                "void Run(UI::Element *e, UI::Node n) { e->Size = 1; }\n"
                                "UI::Hidden *Wrong;\n"));
    ASSERT_STR_EQ(marked_uses(&t, "xml::Element"), "type 4>1");
    ASSERT_STR_EQ(marked_uses(&t, "xml::Element::Size"), "value 4>1");
    ASSERT_STR_EQ(marked_uses(&t, "list::Hidden"), "5?");
    close_tree(&t);
    PASS();
}

/* "Thing.h" is the one that stands directly in a folder of headers, not one of a folder in there. */
TEST(rules_an_include_starts_at_a_folder_of_headers) {
    static const source_t sources[] = {
        {"Game/Private/Use.cpp", "#include \"Thing.h\"\n#include \"Thing/Thing.h\"\nvoid Run() { Wide(); Deep(); }\n"},
        {"Core/Classes/Thing/Thing.h", "void Deep();\n"},
        {"Core/Public/Thing.h", "void Wide();\n"},
        {"Game/Private/Other.cpp", "#include \"Thing.h\"\nvoid Two() { Wide(); Deep(); }\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 4));
    ASSERT_STR_EQ(uses(&t, "Wide"), "Game/Private/Other.cpp:2>Core/Public/Thing.h:1, 3>Core/Public/Thing.h:1");
    /* The index may be wrong about that, so the other one is not left out. */
    ASSERT_STR_EQ(marked_uses(&t, "Deep"),
                  "Game/Private/Other.cpp:2~>Core/Classes/Thing/Thing.h:1, 3>Core/Classes/Thing/Thing.h:1");
    close_tree(&t);
    PASS();
}

/* ---- names that only one place knows ---- */

TEST(rules_a_type_that_is_a_macro_elsewhere) {
    static const source_t sources[] = {{"Main.cpp", "#include \"Types.h\"\n"
                                                    "#define DISABLE_WARNINGS\n"
                                                    "struct FHost { int Text; int Other; void Run(); };\n"
                                                    "void FHost::Run() {\n"
                                                    "    TCHAR Text[8];\n"
                                                    "    Text[0] = 1;\n"
                                                    "    DISABLE_WARNINGS\n"
                                                    "    Other = 2;\n"
                                                    "}\n"},
                                       {"Types.h", "typedef wchar_t TCHAR;\n"},
                                       {"Hide.h", "#define TCHAR SYSTEM_TCHAR\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 3));
    ASSERT_STR_EQ(uses(&t, "FHost::Text"), "");
    ASSERT_STR_EQ(uses(&t, "FHost::Other"), "value 8>3");
    close_tree(&t);
    PASS();
}

TEST(rules_names_within_a_macro_or_a_function) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "int Format; int Low; void Print(...);\n"
                                "#define LOG(Format, ...) Print(Format, Low, ##__VA_ARGS__)\n"
                                "int Run(int a) {\n"
                                "    enum ELevel : int { Low, High = 3 };\n"
                                "    enum class EKind { Low, Format };\n"
                                "    ELevel Now = Low;\n"
                                "    EKind Kind = EKind::Low;\n"
                                "    return Format + __LINE__;\n"
                                "}\n"));
    ASSERT_STR_EQ(uses(&t, "Format"), "value 8>1");
    ASSERT_STR_EQ(uses(&t, "Low"), "value 2>1");
    close_tree(&t);
    PASS();
}

TEST(rules_the_outer_object_of_a_class) {
    tree_t t;
    ASSERT_TRUE(open_source(&t, "class AMyOwner { public: void Tell(); };\n"
                                "UCLASS(Within = MyOwner)\nclass UMyPart {\n  GENERATED_BODY()\n  void Run();\n};\n"
                                "void UMyPart::Run() { GetOuterAMyOwner()->Tell(); GetOuterAMissing()->Tell(); }\n"));
    ASSERT_STR_EQ(callers(&t, "AMyOwner::Tell"), "7>1, 7?");
    close_tree(&t);
    PASS();
}

/* "#include" in the body of a class: each line there calls a macro that makes a member. */
TEST(rules_members_from_an_included_list) {
    static const source_t sources[] = {{"Main.cpp",
                                        "#include \"Names.h\"\n"
                                        "int Run(FFlags &f) { f.Fog = 1; f.Missing = 2; return (int)EName::Tick; }\n"
                                        "int Tick; int Fog; int Missing;\n"
                                        "int Wrong = (int)EName::Missing;\n"},
                                       {"Names.h", "#define NAME(Number, Name) Name = Number,\n"
                                                   "enum class EName {\n#include \"Names.inl\"\n    Last };\n"
                                                   "#undef NAME\n"
                                                   "#define NAME(Number, Name) unsigned Name : 1;\n"
                                                   "struct FFlags {\n#include \"Flags.inl\"\n};\n"},
                                       {"Names.inl", "PUSH(\"TRUE\")\nNAME(0, None)\nNAME(1, Tick)\n"},
                                       {"Flags.inl", "NAME(0, Fog)\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 4));
    /* Only the argument in the list itself is left: which macro takes it depends on who includes the file. */
    ASSERT_STR_EQ(uses(&t, "Tick"), "Names.inl:3?");
    ASSERT_STR_EQ(uses(&t, "Fog"), "Flags.inl:1?");
    ASSERT_STR_EQ(uses(&t, "Missing"), "2?, 4?");
    close_tree(&t);
    PASS();
}

/* A macro that chooses another one by the number of arguments, and names made of several parts. */
TEST(rules_an_alias_made_by_a_chosen_macro) {
    static const source_t sources[] = {
        {"Main.cpp", "#include \"Box.h\"\n"
                     "void Run(FBox2D &b, FRotationMatrix &r) { b.Min = 1; r.Turn(); }\n"},
        {"Box.h", "#include \"Fwd.h\"\n"
                  "namespace UE { namespace Math {\n"
                  "template <class T> struct TBox2 { T Min; };\n"
                  "template <class T> struct TRotationMatrix { void Turn(); };\n"
                  "} }\n"
                  "UE_DECLARE_LWC_TYPE(Box2,, FBox2D);\n"
                  "UE_DECLARE_LWC_TYPE(RotationMatrix, 44);\n"},
        {"Fwd.h", "#define DECLARE_EX(TYPE, CC, NAME, PART) typedef UE::Math::T##TYPE<float> F##TYPE##CC##f; "
                  "typedef UE::Math::T##TYPE<PART> NAME;\n"
                  "#define DECLARE_3(TYPE, DIM, NAME) DECLARE_EX(TYPE, DIM, NAME, double)\n"
                  "#define DECLARE_2(TYPE, DIM) DECLARE_3(TYPE, DIM, F##TYPE)\n"
                  "#define EXPAND(X) X\n"
                  "#define CHOOSE(A, B, C, MACRO, ...) MACRO\n"
                  "#define SELECT(...) EXPAND(CHOOSE(__VA_ARGS__, DECLARE_3, DECLARE_2, DECLARE_1))\n"
                  "#define UE_DECLARE_LWC_TYPE(...) EXPAND(SELECT(__VA_ARGS__)(__VA_ARGS__))\n"
                  "namespace UE { namespace Math { template <class T> struct TBox2; } }\n"
                  "using FBox2D = UE::Math::TBox2<double>;\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 3));
    /* Both aliases are visible, so they are the same type. */
    ASSERT_STR_EQ(marked_uses(&t, "UE::Math::TBox2::Min"), "value 2>Box.h:3");
    ASSERT_STR_EQ(callers(&t, "UE::Math::TRotationMatrix::Turn"), "2>Box.h:4");
    close_tree(&t);
    PASS();
}

/* "#define UE_TSPARSE_SET TSet" in front of a shared file that defines "class UE_TSPARSE_SET". */
TEST(rules_a_class_that_gets_its_name_from_who_includes_it) {
    static const source_t sources[] = {
        {"Main.cpp", "#include \"Set.h\"\n"
                     "struct FItem { void Use(); };\n"
                     "void Run(TSet<FItem> &s) { s.Add(1); s.First().Use(); }\n"},
        {"Set.h", "template <class T> class TSet;\n"
                  "#define UE_TSPARSE_SET TSet\n#include \"SparseSet.h.inl\"\n#undef UE_TSPARSE_SET\n"},
        {"SparseSet.h.inl",
         "template <class T>\nclass UE_TSPARSE_SET {\npublic:\n  void Add(int);\n  T &First();\n};\n"}};
    tree_t t;
    ASSERT_TRUE(open_sources(&t, sources, 3));
    ASSERT_STR_EQ(callers(&t, "TSet::Add"), "3>SparseSet.h.inl:4");
    ASSERT_STR_EQ(callers(&t, "FItem::Use"), "3>2");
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
    RUN_TEST(rules_only_what_is_visible_is_meant);
    RUN_TEST(rules_a_forward_declaration_makes_visible);
    RUN_TEST(rules_what_may_be_visible_is_likely);
    RUN_TEST(rules_words_of_the_compiler);
    RUN_TEST(rules_an_include_that_fits_two_libraries);
    RUN_TEST(rules_using_directives_of_a_header);
    RUN_TEST(rules_an_argument_means_what_the_macro_makes_of_it);
    RUN_TEST(rules_an_argument_that_only_becomes_a_string);
    RUN_TEST(rules_other_meanings_are_told_apart);
    RUN_TEST(rules_a_visible_macro_beats_one_from_elsewhere);
    RUN_TEST(rules_names_that_a_macro_makes_belong_to_the_member);
    RUN_TEST(rules_a_parameter_does_not_hide_the_member);
    RUN_TEST(rules_a_reference_is_no_object);
    RUN_TEST(rules_what_an_assignment_changes);
    RUN_TEST(rules_a_macro_that_assigns_to_its_argument);
    RUN_TEST(rules_what_may_change_a_value_out_of_sight);
    RUN_TEST(rules_a_macro_calls_a_method_of_what_it_makes);
    RUN_TEST(rules_a_declared_class_is_the_one_that_is_seen);
    RUN_TEST(rules_a_famous_class_beats_a_stub_near_by);
    RUN_TEST(rules_a_class_that_is_only_specialized);
    RUN_TEST(rules_constructors_know_their_class);
    RUN_TEST(rules_a_type_that_is_named_with_its_kind);
    RUN_TEST(rules_references_to_arrays);
    RUN_TEST(rules_a_member_without_a_call_is_no_function);
    RUN_TEST(rules_chains_end_at_variables);
    RUN_TEST(rules_names_in_braced_lists);
    RUN_TEST(rules_members_of_types_without_a_name);
    RUN_TEST(rules_a_member_in_offsetof);
    RUN_TEST(rules_trailing_result_types);
    RUN_TEST(rules_specifiers_are_no_names);
    RUN_TEST(rules_generated_functions_of_two_classes);
    RUN_TEST(rules_bodies_of_fixtures_and_of_the_header_tool);
    RUN_TEST(rules_generated_and_platform_headers);
    RUN_TEST(rules_templates_that_take_everything);
    RUN_TEST(rules_a_list_fills_the_fields_in_their_order);
    RUN_TEST(rules_what_stands_in_front_of_a_field);
    RUN_TEST(rules_a_list_for_what_something_else_names);
    RUN_TEST(rules_a_list_in_a_file_without_the_name_of_the_class);
    RUN_TEST(rules_a_macro_that_begins_with_what_it_assigns);
    RUN_TEST(rules_the_type_of_a_function_makes_no_object);
    RUN_TEST(rules_the_nearest_of_two_similar_trees);
    RUN_TEST(rules_members_behind_two_branches);
    RUN_TEST(rules_code_that_is_switched_off_means_its_own_members);
    RUN_TEST(rules_a_static_member_is_built_where_it_is_defined);
    RUN_TEST(rules_unresolved_places_that_write_nothing);
    RUN_TEST(rules_overrides_behind_an_unknown_base);
    RUN_TEST(rules_makers_with_more_template_arguments);
    RUN_TEST(rules_objects_with_a_list_behind_an_equals_sign);
    RUN_TEST(rules_function_templates_that_make_an_object);
    RUN_TEST(rules_the_constructor_of_an_object);
    RUN_TEST(rules_a_class_in_a_function_with_a_macro_in_front);
    RUN_TEST(rules_lists_for_a_class_that_is_switched_off);
    RUN_TEST(rules_rows_behind_lines_of_the_preprocessor);
    RUN_TEST(rules_lists_in_macro_calls_at_file_level);
    RUN_TEST(rules_lists_in_containers);
    RUN_TEST(rules_lists_in_files_that_do_not_see_the_class);
    RUN_TEST(rules_the_precompiled_header_of_a_module);
    RUN_TEST(rules_a_forced_header_under_a_condition);
    RUN_TEST(rules_a_name_with_its_scope_that_is_the_only_one);
    RUN_TEST(rules_a_namespace_that_takes_in_another_one);
    RUN_TEST(rules_an_include_starts_at_a_folder_of_headers);
    RUN_TEST(rules_a_type_that_is_a_macro_elsewhere);
    RUN_TEST(rules_names_within_a_macro_or_a_function);
    RUN_TEST(rules_the_outer_object_of_a_class);
    RUN_TEST(rules_members_from_an_included_list);
    RUN_TEST(rules_an_alias_made_by_a_chosen_macro);
    RUN_TEST(rules_a_class_that_gets_its_name_from_who_includes_it);
}
