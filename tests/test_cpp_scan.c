/* The C/C++ scanner: source text in, a list of symbols out. */
#include "test_framework.h"

#include "lang/cpp_internal.h"

enum { OUT_SIZE = 16384, PADDING = 32 };

static cbm_sym_sink_t sink;
static char out[OUT_SIZE];

/* A copy of the source with the zero bytes a module may read. */
static char *padded(const char *source, size_t len) {
    char *copy = calloc(1, len + PADDING);
    if (copy) {
        memcpy(copy, source, len);
    }
    return copy;
}

/* "kind scope::name" for each symbol, joined by '|'. */
static const char *outline_as(const char *path, const char *source) {
    static char *copy; /* the names point into it */
    free(copy);
    copy = padded(source, strlen(source));
    cbm_sym_sink_reset(&sink);
    cbm_lang_for_path(path)->scan(path, copy, strlen(source), &sink);
    size_t used = 0;
    out[0] = 0;
    for (uint32_t i = 0; i < sink.count; i++) {
        const cbm_symbol_t *s = &sink.items[i];
        char scope[512];
        cbm_sym_scope(&sink, (int32_t)i, "::", scope, sizeof scope);
        used += (size_t)snprintf(out + used, sizeof out - used, "%s%s %s%s%.*s", i ? "|" : "",
                                 cbm_sym_kind_name((cbm_sym_kind_t)s->kind), scope, *scope ? "::" : "",
                                 (int)s->name_len, s->name);
        if (used >= sizeof out) {
            return "too long";
        }
    }
    return out;
}

static const char *outline(const char *source) {
    return outline_as("a.h", source);
}

static const cbm_symbol_t *find(const char *name) {
    for (uint32_t i = 0; i < sink.count; i++) {
        if (sink.items[i].name_len == strlen(name) && memcmp(sink.items[i].name, name, strlen(name)) == 0) {
            return &sink.items[i];
        }
    }
    return NULL;
}

static unsigned flags_of(const char *name) {
    const cbm_symbol_t *s = find(name);
    return s ? s->flags : 0xFFFFFFFFu;
}

#define SAME(source, expected) ASSERT_STR_EQ(outline(source), expected)
#define SAME_C(source, expected) ASSERT_STR_EQ(outline_as("a.c", source), expected)

/* ---- language ---- */

TEST(cpp_scan_namespaces) {
    SAME("namespace A::B { inline namespace v1 { int x; } } namespace { int y; } int z;",
         "namespace A|namespace A::B|namespace A::B::v1|variable A::B::v1::x|variable y|variable z");
    SAME("namespace fs = std::filesystem; using namespace std; using std::swap;", "alias fs");
    SAME("extern \"C\" { void f(int); } extern \"C\" int g(void);", "function f|function g");
    PASS();
}

TEST(cpp_scan_classes) {
    SAME("class A; struct B; template<class T> class C; enum class E : int; friend class D;",
         "class A|struct B|class C|enum E");
    ASSERT_EQ(flags_of("A"), CBM_SYMF_FORWARD);
    SAME("class MY_API FThing final : public TBase<int, TFoo<X>>, private B { int a; public: void f(); };",
         "class FThing|field FThing::a|method FThing::f");
    ASSERT_EQ(flags_of("FThing"), CBM_SYMF_DEFINITION | CBM_SYMF_EXPORTED);
    ASSERT_EQ(flags_of("a"), CBM_SYMF_DEFINITION | CBM_SYMF_NON_PUBLIC);
    ASSERT_EQ(flags_of("f"), 0);
    SAME("struct alignas(16) S { }; class __declspec(dllexport) T { }; struct [[nodiscard]] U { }; class DEP(1, \"x\") "
         "V "
         "{ }; class A::Inner { };",
         "struct S|class T|struct U|class V|class A::Inner");
    SAME("template<> struct hash<int> { int v; }; template<class T> struct P<T*> { };",
         "struct hash|field hash::v|struct P");
    SAME("template <class T> requires C<T> && (sizeof(T) > 1) struct R { }; template<class T> requires D<T> void g(T);",
         "struct R|function g");
    SAME("struct S { union { int a; float b; }; struct { int c; } d; } s, *ps;",
         "struct S|field S::a|field S::b|field S::c|field S::d|variable s|variable ps");
    SAME("struct Foo *p; struct Foo f(int); const struct Foo t = { 1 }; class FA* X;",
         "variable p|function f|variable t|variable X");
    SAME("struct aligned(16) A { int a; }; struct A f(int a) { }", "struct A|field A::a|function f");
    SAME(
        "template <int I, class T = If<I < 2>::X, bool B = sizeof(I) < 8> void f(); template<class T, array<int, 2> A> "
        "void g(); int h;",
        "function f|function g|variable h");
    SAME("class A : B<(N) >= 1, C>, D<N >= 2, E> { int m; };", "class A|field A::m");
    PASS();
}

TEST(cpp_scan_members) {
    SAME("class A { A(); explicit A(int a) : x(a), y{1}, B<int>{2} { if (a) {} } virtual ~A() = default;\n"
         "bool operator==(const A& o) const { return true; } operator bool() const; operator const T * () const;\n"
         "void operator()(int); void* operator new(size_t); A& operator=(A&&) = delete; int operator\"\"_x(char); };",
         "class A|method A::A|method A::A|method A::~A|method A::operator==|method A::operator bool|"
         "method A::operator const T*|method A::operator()|method A::operator new|method A::operator=|"
         "method A::operator\"\"_x");
    SAME("struct A { int a : 3, b : 4; int c[3][4], *d; void (*cb)(int, void (*)(int)); int (A::*mp)(int) = 0;\n"
         "TMap<K, TArray<V>> m; static constexpr bool v = Same<A, B, C>::value; std::atomic<int> n{0}; auto l = [](int "
         "q) { return q; }; };",
         "struct A|field A::a|field A::b|field A::c|field A::d|field A::cb|field A::mp|field A::m|field A::v|field "
         "A::n|field A::l");
    SAME("struct A { friend bool operator<(A a, A b) { return 1; } friend class B; friend void g(A); };",
         "struct A|function operator<|function g");
    SAME("struct A { auto f() -> decltype(x) override; [[nodiscard]] FORCEINLINE const V& g() const LIFETIME { } };",
         "struct A|method A::f|method A::g");
    PASS();
}

TEST(cpp_scan_out_of_line_definitions) {
    SAME("A::A() : x(1), y{2} { } A::~A() { } template<class T> int TX<T>::Inner::Do(T t) const noexcept(true) { } int "
         "A::count = 0;",
         "method A::A|method A::~A|method TX::Inner::Do|field A::count");
    ASSERT_EQ(flags_of("Do"), CBM_SYMF_DEFINITION | CBM_SYMF_TEMPLATE);
    PASS();
}

TEST(cpp_scan_functions_and_variables) {
    SAME(
        "int f(int a), g(); static const char* const h(void) { } extern int x; int y = 5, *z, w[3] = {1, 2}; int n{3};",
        "function f|function g|function h|variable x|variable y|variable z|variable w|variable n");
    ASSERT_EQ(flags_of("x"), 0);
    ASSERT_EQ(flags_of("h"), CBM_SYMF_DEFINITION | CBM_SYMF_STATIC);
    SAME("static TAuto<int> CVar(TEXT(\"r.X\"), 0); FThing G(5); FThing H(a.b); FThing F(const X& x); T K(X);",
         "variable CVar|variable G|variable H|function F|function K");
    SAME(
        "extern void (GLAPIENTRY *glFoo)(GLenum x); void (*sig(int s, void (*fn)(int)))(int); int (max)(int a, int b);",
        "variable glFoo|function sig|function max");
    SAME("template void f<int>(int); template class X<int>; static_assert(sizeof(int) == 4, \"x\"); int a;",
         "variable a");
    SAME("int a = 1'000'000; int b = 0x1'F; char c = '}'; const char* d = \"}\\\"\"; auto e = R\"x(})\" )x\"; int f;",
         "variable a|variable b|variable c|variable d|variable e|variable f");
    PASS();
}

/* "T X(a, b);" is a variable as soon as one argument cannot be a parameter. */
TEST(cpp_scan_variable_or_function) {
    SAME("FReg GReg(FVer::GUID, FVer::Latest, TEXT(\"V\"));\nstatic FHelper GHelper(EPhase::End, []() { int a; });\n"
         "FThing A(X, 1);\nFThing B(X, nullptr);\nconst FRules FRules::Keep(ERule::Keep, false);",
         "variable GReg|variable GHelper|variable A|variable B|field FRules::Keep");
    SAME("const FKey EKeys::A(FNames::A);\nconst FKey EKeys::B(X);\ntemplate<> void S<int>::Load(X);\nvoid S::f(X&);",
         "field EKeys::A|field EKeys::B|method S::Load|method S::f");
    SAME("bool F(X, Y);\nbool G(FName = NAME_None, int = 3);\nbool H(R (*)(Args...));\nbool I(R (&)[3]);\n"
         "bool J(UPARAM(ref) X& x);\nbool K( );\nbool L(X );\nbool M(X, Y... );",
         "function F|function G|function H|function I|function J|function K|function L|function M");
    SAME("class A { struct FURL URL; struct FURL LastURL; }; class MY_API FOO;",
         "class A|field A::URL|field A::LastURL|class FOO");
    PASS();
}

TEST(cpp_scan_enums) {
    SAME("enum class E : uint8 { A UMETA(DisplayName = \"a, b\") = 1 << 3, B, C = sizeof(int), D [[deprecated]] = X<1, "
         "2>::v, }; enum { F, G = 2 } g;",
         "enum E|enum_member E::A|enum_member E::B|enum_member E::C|enum_member E::D|enum_member F|enum_member "
         "G|variable g");
    PASS();
}

TEST(cpp_scan_aliases) {
    SAME("typedef void (*PFN)(int); typedef int arr[4]; typedef unsigned long U, *PU; typedef void Fn(int); using A = "
         "int; template<class T> using B = C<T>;",
         "alias PFN|alias arr|alias U|alias PU|alias Fn|alias A|alias B");
    SAME("typedef struct { int m; } Anon, *PAnon; typedef struct tag { int q; } T; typedef enum { X } E;",
         "struct Anon|field Anon::m|alias Anon|alias PAnon|struct tag|field tag::q|alias T|enum E|enum_member E::X|"
         "alias E");
    SAME("typedef OOSTRUCT Surface\n{ int w; } Surface;", "struct Surface|field Surface::w|alias Surface");
    PASS();
}

TEST(cpp_scan_concepts_and_modules) {
    SAME("template<class T> concept C = requires(T t) { t.x(); } && true; export module a.b; import std; export void "
         "f();",
         "interface C|namespace a.b|function f");
    PASS();
}

TEST(cpp_scan_plain_c) {
    SAME_C("int foo(a, b)\n  int a; char *b;\n{ return a; }\nstruct s { int new; } class; int after;",
           "function foo|struct s|field s::new|variable class|variable after");
    SAME_C("GLOBAL(void)\njpeg_x (j_ptr c)\n{ int l; }\nLOCAL(int)\nproto (j_ptr c);\nint z OF((int a));",
           "function jpeg_x|function proto|function z");
    PASS();
}

/* ---- preprocessor ---- */

TEST(cpp_scan_macros) {
    SAME("#define A 1\n#  define B(x) \\\n  { x\nvoid f() {\n#define IN 2\n}\n#ifdef Q\n#define C\n#else\n#define "
         "D\n#endif",
         "macro A|macro B|function f|macro IN|macro C|macro D");
    ASSERT_EQ(find("B")->line, 2);
    ASSERT_EQ(find("B")->end_line, 3);
    SAME("#define S \"/*\"\nint a;\n#define T 1 /* two\nlines */\nint b;\n#error don't\nint c;",
         "macro S|variable a|macro T|variable b|variable c");
    PASS();
}

TEST(cpp_scan_branches) {
    SAME("#if A\nclass X : Y {\n#else\nclass X {\n#endif\n int m;\n};\nint after;",
         "class X|class X|field X::m|variable after");
    ASSERT_EQ(sink.items[0].end_line, 7);
    ASSERT_EQ(sink.items[1].end_line, 7);
    SAME("#ifdef __cplusplus\nextern \"C\" {\n#endif\nint a;\n#ifdef __cplusplus\n}\n#endif\nint b;",
         "variable a|variable b");
    SAME("void f(int a\n#if Z\n, int b) {\n#else\n) {\n#endif\n if (a) { }\n}\nint after;",
         "function f|variable after");
    SAME("void f() {\n#if A\n if (x) {\n#else\n while (y) {\n#endif\n }\n}\nint after;", "function f|variable after");
    SAME("void f(int a)\n#if A\n const\n#endif\n{ }\nint after;", "function f|variable after");
    SAME("struct A {\n A(T t) :\n#if X\n  B(t)\n#else\n  B(*t)\n#endif\n , C(t)\n {\n }\n int m; };",
         "struct A|method A::A|field A::m");
    ASSERT_EQ(find("A")->end_line, 11);
    SAME("using T =\n#if X\n int;\n#else\n long;\n#endif\nint after;", "alias T|variable after");
    SAME("#if 0\nint dead; it's\n#if 1\n#endif\n#else\nint alive;\n#endif\n#if 1\nint x;\n#else\nint y;\n#endif",
         "variable alive|variable x");
    PASS();
}

TEST(cpp_scan_class_named_by_macro) {
    SAME("#define UE_STRING_CLASS FString\n#include \"UnrealString.h.inl\"\n#undef UE_STRING_CLASS",
         "macro UE_STRING_CLASS|class FString");
    ASSERT_EQ(flags_of("FString"), CBM_SYMF_DEFINITION | CBM_SYMF_VIA_MACRO);
    ASSERT_STR_EQ(outline_as("a.cpp", "#define UE_STRING_CLASS FString\n#include \"String.cpp.inl\""),
                  "macro UE_STRING_CLASS");
    SAME("#define TMAP UE_JOIN(UE_TMAP_PREFIX, Map)\nclass TMAP { TMAP(); int a; };",
         "macro TMAP|class TMap|method TMap::TMAP|field TMap::a");
    PASS();
}

/* ---- Unreal Engine ---- */

TEST(cpp_scan_reflection_markup) {
    SAME("UCLASS(meta=(A=\"(\", B=\")\"))\nclass ENGINE_API UFoo : public UObject\n{\n\tGENERATED_BODY()\npublic:\n"
         "\tUPROPERTY(EditAnywhere, meta=(X=\"}\"))\n\tTArray<int32> List;\n\tUPROPERTY();\n\tint32 N;\n"
         "\tUFUNCTION() UE_DEPRECATED(5.1, \"a; b\") virtual void Old(UPARAM(ref) int& a) const;\n};\n"
         "USTRUCT()\nstruct FBar { GENERATED_USTRUCT_BODY() float X; };\nUENUM()\nnamespace EOld { enum Type { A }; }",
         "class UFoo|field UFoo::List|field UFoo::N|method UFoo::Old|struct FBar|field FBar::X|namespace EOld|enum "
         "EOld::Type|enum_member EOld::Type::A");
    ASSERT_EQ(flags_of("UFoo"), CBM_SYMF_DEFINITION | CBM_SYMF_REFLECTED | CBM_SYMF_EXPORTED);
    ASSERT_EQ(flags_of("List"), CBM_SYMF_DEFINITION | CBM_SYMF_REFLECTED);
    ASSERT_EQ(flags_of("N"), CBM_SYMF_DEFINITION | CBM_SYMF_REFLECTED);
    ASSERT_EQ(flags_of("Old"), CBM_SYMF_REFLECTED | CBM_SYMF_DEPRECATED | CBM_SYMF_VIRTUAL);
    ASSERT_EQ(flags_of("X"), CBM_SYMF_DEFINITION);
    PASS();
}

TEST(cpp_scan_unknown_macros_in_declarations) {
    SAME("PRAGMA_DISABLE\nclass X_API A { A(); };\nPRAGMA_ENABLE\nUNKNOWN(x)\nint a;\nUNKNOWN_TYPE(x) b;\nint c "
         "GUARDED_BY(m);\nX_API const FName NAME_A(\"a\");\nvoid f() UNKNOWN(1);\nQ_OBJECT\nint d MACRO;",
         "class A|method A::A|variable a|variable b|variable c|variable NAME_A|function f|variable d");
    SAME("struct A {\n static X* f(X* x) REQUIRED(NULL)\n static X* g(X* x) REQUIRED({ return 0; })\n virtual void "
         "h();\n"
         " explicit A(X); };",
         "struct A|method A::f|method A::g|method A::h|method A::A");
    SAME("struct A {\n void f() const NOT_IMPL()\n void g(X x) NOT_IMPL(return 0;)\n TPtr<X> h() NOT_IMPL()\n const X* "
         "k() NOT_IMPL()\n int i; };",
         "struct A|method A::f|method A::g|method A::h|method A::k|field A::i");
    SAME("A::A(P* p)\n : a(p),\n WARNINGS_OFF(4355)\n b(this),\n c(1) { }\nvoid f() ATTRIBUTE(x)\n const;",
         "method A::A|function f");
    SAME("struct A { _Field_size_(n) const char *p; _Field_size_(n) X *q; }; _Success_(return != 0) int f(int);",
         "struct A|field A::p|field A::q|function f");
    SAME("X_DECLARE_ENUM(Api){ A_One = 0, A_Two };\nint after;",
         "enum Api|enum_member Api::A_One|enum_member Api::A_Two|variable after");
    SAME("INCLUDES_END\ntypedef struct _T { int a; } T, *PT;\nINCLUDES_END\ntypedef enum { E1 } E;",
         "struct _T|field _T::a|alias T|alias PT|enum E|enum_member E::E1|alias E");
    SAME("A::A(int a)\n : B(a)\nPRAGMA_OFF\n , C(1)\nPRAGMA_ON\n{\n int x;\n}\nint A::f() { }\nA::A() : B(1),\n C{2} { "
         "}",
         "method A::A|method A::f|method A::A");
    SAME("BEGIN_IT\nDECLARE_HANDLES(FThing);\nBEGIN_IT\nBOOL\nREAL(X x);\nclass JIT { FRIEND_OF_ALL\nJIT(X); };",
         "function REAL|class JIT|method JIT::JIT");
    SAME("Sdk_API OLD_DEPRECATED_CALL(\n \"use g\",\n FErr f(int a)\n);\nint after;", "function f|variable after");
    PASS();
}

TEST(cpp_scan_delegates) {
    SAME("DECLARE_DELEGATE(FA);\nDECLARE_MULTICAST_DELEGATE_OneParam(FB, int);\nDECLARE_DELEGATE_RetVal(bool, FC)\n"
         "DECLARE_DELEGATE_RetVal_TwoParams(bool, FD, int, int);\nclass C { DECLARE_EVENT_OneParam(C, FE, int) };\n"
         "UDELEGATE() DECLARE_DYNAMIC_MULTICAST_SPARSE_DELEGATE_OneParam(FF, C, OnX, int, a);\n"
         "DECLARE_DERIVED_EVENT(C, B::FX, FG);\nDECLARE_TS_MULTICAST_DELEGATE(FH);",
         "delegate FA|delegate FB|delegate FC|delegate FD|class C|delegate C::FE|delegate FF|delegate FG|delegate FH");
    ASSERT_EQ(flags_of("FF"), CBM_SYMF_DEFINITION | CBM_SYMF_VIA_MACRO | CBM_SYMF_REFLECTED);
    PASS();
}

TEST(cpp_scan_named_by_macro) {
    SAME("DECLARE_LOG_CATEGORY_EXTERN(LogA, Log, All);\nDEFINE_LOG_CATEGORY_STATIC(LogB, Log, All)\n"
         "DECLARE_STATS_GROUP(TEXT(\"a, b\"), STATGROUP_X, STATCAT_Advanced);\nDECLARE_CYCLE_STAT(TEXT(\"(\"), STAT_A, "
         "STATGROUP_X);\nCSV_DEFINE_CATEGORY(Foo, true);\nUE_DEFINE_GAMEPLAY_TAG(TAG_A, \"a.b\");\n"
         "IMPLEMENT_MODULE(FDefaultModuleImpl, Core);\nDEFINE_FUNCTION(UFoo::execBar)\n{ }\nREGISTER_NAME(1, Byte)",
         "variable LogA|variable LogB|variable STATGROUP_X|variable STAT_A|variable Foo|variable TAG_A|namespace "
         "Core|method UFoo::execBar|enum_member NAME_Byte");
    ASSERT_EQ(flags_of("LogA"), CBM_SYMF_VIA_MACRO);
    SAME("UE_DECLARE_ERROR(X_API, UE::Core, 1, Bad, \"{Why} ({N})\", (FString, Why, TEXT(\"\")), (int32, N));\n"
         "UE_DECLARE_ERROR_CONTEXT(X_API, M, Where, \"\", (FMap, Map));\nUE_DECLARE_ERROR(X_API, M, 2, None, \"\");",
         "variable UE::Core::Bad|field UE::Core::Bad::Why|field UE::Core::Bad::N|struct M::FWhere|field "
         "M::FWhere::Map|variable M::None");
    SAME("DEFINE_LATENT_AUTOMATION_COMMAND_TWO_PARAMETER(FC, int32, N, TArray<X>, List);\n"
         "DEFINE_EXPORTED_LATENT_AUTOMATION_COMMAND_ONE_PARAMETER(X_API, FD, bool, bOn);\n"
         "DEFINE_EXPORTED_LATENT_AUTOMATION_COMMAND(X_API, FE);\nDECLARE_SCENE_UB_STRUCT(FParams, Skinning, X_API)",
         "class FC|field FC::N|field FC::List|class FD|field FD::bOn|class FE|variable Skinning");
    SAME("UE_DECLARE_LWC_TYPE(Vector, 3);\nUE_DECLARE_LWC_TYPE(Vector2,, FVector2D);",
         "alias FVector|alias FVector3f|alias FVector3d|alias FVector2f|alias FVector2d|alias FVector2D");
    PASS();
}

TEST(cpp_scan_macro_scopes) {
    SAME("UE_DECLARE_CAMERA_DEBUG_BLOCK_START(, FBlock)\nUE_DECLARE_CAMERA_DEBUG_BLOCK_FIELD(int32, Num)\n"
         "UE_DECLARE_CAMERA_DEBUG_BLOCK_END()\nBEGIN_DEFINE_CADENCE_SPEC(FSpec, \"a.b\", 1)\nint32 N;\n"
         "END_DEFINE_CADENCE_SPEC(FSpec)\nint after;",
         "class FBlock|field FBlock::Num|test FSpec|field FSpec::N|variable after");
    SAME("BEGIN_SHADER_PARAMETER_STRUCT(FP, )\n SHADER_PARAMETER(FVector4f, Pos)\n SHADER_PARAMETER_ARRAY(float, Arr, "
         "[4])\nEND_SHADER_PARAMETER_STRUCT()\nint after;",
         "struct FP|field FP::Pos|field FP::Arr|variable after");
    SAME(
        "class SW : public SC { public:\nSLATE_BEGIN_ARGS(SW) : _A(1), _B(TEXT(\"}\")) { _C = 1; }\n"
        "SLATE_ARGUMENT(int, A)\nSLATE_EVENT(FOnClicked, B)\nSLATE_END_ARGS()\nvoid Construct(const FArguments& a); };",
        "class SW|struct SW::FArguments|field SW::FArguments::A|field SW::FArguments::B|method SW::Construct");
    SAME("X_NAMESPACE_BEGIN(OUTER::io)\nvoid f();\nclass A { };\nX_NAMESPACE_END(OUTER::io)\nint after;",
         "namespace OUTER::io|function OUTER::io::f|class OUTER::io::A|variable after");
    SAME("X_VERSION_NAMESPACE(v1) {\nvoid f();\n}\nX_NAMESPACE {\nvoid g();\n}",
         "namespace v1|function v1::f|function g");
    SAME("EOS_STRUCT(S, (\n int Api; const char* Name;\n));\nEOS_ENUM(E, A = 0, B = 1);\nint after;",
         "struct S|field S::Api|field S::Name|enum E|enum_member E::A|enum_member E::B|variable after");
    PASS();
}

TEST(cpp_scan_tests) {
    SAME("IMPLEMENT_SIMPLE_AUTOMATION_TEST(FT, \"My.Test\", F::A | F::B)\nbool FT::RunTest(const FString& P) { }\n"
         "TEST_CASE(\"a: b\", \"[x]\") { SECTION(\"z\") { } }\nTEST_CASE_METHOD(Fix, \"m\", \"[y]\") { }\n"
         "TEST_F(Suite, Works) { }\nMY_TEST(Other, Runs) { }\nTEST_CLASS(Cq, \"p\") { TEST_METHOD(One) { } int a; };",
         "test FT|test My.Test|method FT::RunTest|test a: b|test m|test Suite::Works|test Other::Runs|test Cq|test "
         "Cq::One|field Cq::a");
    PASS();
}

/* ---- broken text ---- */

TEST(cpp_scan_recovers) {
    SAME("void f(int a;\nint b;\nstruct S { int x; };", "function f|variable b|struct S|field S::x");
    SAME("class A {\n  void f() {\n    if (x) {\n  }\n  int m;\n};\nint after;\n",
         "class A|method A::f|field A::m|variable after");
    SAME("void f()\n{\n  }\n}\nnamespace N\n{\n  int a;\n}\n", "function f|namespace N|variable N::a");
    SAME("const int t[2] =\n#include \"t.inc\"\nint after;", "variable t|variable after");
    SAME("int a\nnamespace N { int b; }", "namespace N|variable N::b");
    SAME("class", "");
    SAME("}}}})))]]]>>>;;; int a;", "variable a");
    PASS();
}

TEST(cpp_scan_never_leaves_the_text) {
    static const char source[] =
        "#if A\nclass X : Y {\n#else\nclass X {\n#endif\n int m = R\"(x)\"; UPROPERTY(a) TMap<A, B> c; };\n"
        "SLATE_BEGIN_ARGS(S) : a(1) { } SLATE_END_ARGS()\nEOS_STRUCT(S, (int a;)); /* c */ typedef struct { int a; } "
        "Z;\n"
        "#define F(x) \\\n x\nvoid f() { '\\''; \"\\\"\"; 1'0; } template<class T> requires requires(T t) { t; } T "
        "g();\n"
        "TEST_CASE(\"a\") { } enum E { A = 1, B }; @interface Q { int i; } - (void)m; @end DECLARE_EVENT(A, B)\n";
    bool (*const scans[])(const char *, const char *, size_t, cbm_sym_sink_t *, bool) = {cpp_scan_sse2, cpp_scan_avx2};
    cpp_tables_init();
    for (size_t len = 0; len < sizeof source; len++) {
        for (int damage = 0; damage < 4; damage++) {
            char *copy = padded(source, len);
            ASSERT_NOT_NULL(copy);
            if (damage && len) {
                copy[(len * 7 + (size_t)damage * 131) % len] = "({\"#"[damage];
            }
            uint32_t counts[2];
            for (int isa = 0; isa < 2; isa++) {
                cbm_sym_sink_reset(&sink);
                scans[isa]("a.h", copy, len, &sink, damage == 3);
                counts[isa] = sink.count;
                for (uint32_t i = 0; i < sink.count; i++) {
                    const cbm_symbol_t *s = &sink.items[i];
                    ASSERT(s->name_len && s->name_offset < len && s->parent < (int32_t)i && s->line <= s->end_line);
                }
            }
            ASSERT_EQ(counts[0], counts[1]);
            free(copy);
        }
    }
    PASS();
}

TEST(cpp_scan_positions) {
    outline("\n\nint a;\n/* x\n */ struct S\n{\n  void f()\n  {\n  }\n};\n");
    ASSERT_EQ(find("a")->line, 3);
    ASSERT_EQ(find("S")->line, 5);
    ASSERT_EQ(find("S")->end_line, 10);
    ASSERT_EQ(find("f")->line, 7);
    ASSERT_EQ(find("f")->end_line, 9);
    ASSERT_EQ(find("f")->parent, 1);
    ASSERT_EQ(find("a")->name_offset, 6);
    PASS();
}

TEST(lang_module_for_path) {
    ASSERT_STR_EQ(cbm_lang_for_path("x/Foo.CPP")->name, "c++");
    ASSERT_NOT_NULL(cbm_lang_for_path("Map.h.inl"));
    ASSERT_NULL(cbm_lang_for_path("a.h/readme"));
    ASSERT_NULL(cbm_lang_for_path("a.py"));
    PASS();
}

SUITE(cpp_scan) {
    cbm_sym_sink_init(&sink);
    RUN_TEST(cpp_scan_namespaces);
    RUN_TEST(cpp_scan_classes);
    RUN_TEST(cpp_scan_members);
    RUN_TEST(cpp_scan_out_of_line_definitions);
    RUN_TEST(cpp_scan_functions_and_variables);
    RUN_TEST(cpp_scan_variable_or_function);
    RUN_TEST(cpp_scan_enums);
    RUN_TEST(cpp_scan_aliases);
    RUN_TEST(cpp_scan_concepts_and_modules);
    RUN_TEST(cpp_scan_plain_c);
    RUN_TEST(cpp_scan_macros);
    RUN_TEST(cpp_scan_branches);
    RUN_TEST(cpp_scan_class_named_by_macro);
    RUN_TEST(cpp_scan_reflection_markup);
    RUN_TEST(cpp_scan_unknown_macros_in_declarations);
    RUN_TEST(cpp_scan_delegates);
    RUN_TEST(cpp_scan_named_by_macro);
    RUN_TEST(cpp_scan_macro_scopes);
    RUN_TEST(cpp_scan_tests);
    RUN_TEST(cpp_scan_recovers);
    RUN_TEST(cpp_scan_never_leaves_the_text);
    RUN_TEST(cpp_scan_positions);
    RUN_TEST(lang_module_for_path);
    cbm_sym_sink_free(&sink);
}
