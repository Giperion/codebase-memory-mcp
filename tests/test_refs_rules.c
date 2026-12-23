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

/* ---- macros ---- */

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
    RUN_TEST(rules_a_macro_is_the_one_of_the_includes);
    RUN_TEST(rules_a_default_and_a_dead_branch_give_way);
    RUN_TEST(rules_a_macro_and_a_function_of_one_name);
    RUN_TEST(rules_a_macro_behind_a_dot);
    RUN_TEST(rules_macros_that_the_scanner_takes_for_keywords);
    RUN_TEST(rules_only_virtual_functions_with_the_same_parameters_override);
    RUN_TEST(rules_overrides_of_destructors_and_overloads);
    RUN_TEST(rules_overrides_through_templates_and_aliases);
    RUN_TEST(rules_calls_of_operators);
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
    RUN_TEST(rules_chains_leave_out_what_only_shares_the_name);
}
