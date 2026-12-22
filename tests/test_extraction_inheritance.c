/*
 * test_extraction_inheritance.c — Base-class extraction for C#, C++ and Rust.
 *
 * `CBMDefinition.base_classes` must contain real type names, not keywords or
 * punctuation. Rust has no base classes: its rows verify the impl_traits entry
 * of `impl Trait for Struct`.
 */

#include "test_framework.h"
#include "cbm.h"
#include <string.h>
#include <stdbool.h>
#include <stdio.h>

/* ── Shared helpers ─────────────────────────────────────────────── */

/* Find a definition by label+name; returns NULL if not found. */
static CBMDefinition *find_def(CBMFileResult *r, const char *label, const char *name) {
    for (int i = 0; i < r->defs.count; i++) {
        CBMDefinition *d = &r->defs.items[i];
        if (d->label && strcmp(d->label, label) == 0 && d->name && strcmp(d->name, name) == 0)
            return d;
    }
    return NULL;
}

/* Find a definition by name alone (any label). */
static CBMDefinition *find_def_any(CBMFileResult *r, const char *name) {
    for (int i = 0; i < r->defs.count; i++) {
        CBMDefinition *d = &r->defs.items[i];
        if (d->name && strcmp(d->name, name) == 0)
            return d;
    }
    return NULL;
}

/* Return 1 if base_classes contains `want` exactly. */
static int bases_contain(CBMDefinition *d, const char *want) {
    if (!d->base_classes)
        return 0;
    for (const char **b = d->base_classes; *b; b++) {
        if (strcmp(*b, want) == 0)
            return 1;
    }
    return 0;
}

/* Return 1 if ANY base_classes entry contains `substr` as a substring.
 * Used to assert that keywords like "extends" / "implements" / ":" do NOT
 * appear inside any captured base name. */
static int bases_contain_substr(CBMDefinition *d, const char *substr) {
    if (!d->base_classes)
        return 0;
    for (const char **b = d->base_classes; *b; b++) {
        if (strstr(*b, substr))
            return 1;
    }
    return 0;
}

/* Count entries in a NULL-terminated base_classes array. */
static int bases_count(CBMDefinition *d) {
    if (!d->base_classes)
        return 0;
    int n = 0;
    for (const char **b = d->base_classes; *b; b++)
        n++;
    return n;
}

/* ── Table-driven case type ─────────────────────────────────────── */

/* Labels used to look up the class definition in the extraction result.
 * The extractor uses "Class", "Interface", "Struct" — we try all three in
 * find_def_flex() below. */
typedef struct {
    CBMLanguage lang;
    const char *path;              /* file path hint (sets language via extension too) */
    const char *src;               /* source snippet */
    const char *class_name;        /* name to look up */
    const char *expected_bases[8]; /* NULL-terminated list of real type names to find */
    /* bad_strings: substrings that must NOT appear inside any base_classes entry.
     * Used to catch keyword-capture bugs.  NULL-terminated, or {NULL} if unused. */
    const char *bad_strings[6];
    int min_base_count; /* >= this many entries expected (0 = don't check count) */
} inherit_case_t;

/* Find def trying Class / Interface / Struct / any-label fallback. */
static CBMDefinition *find_def_flex(CBMFileResult *r, const char *name) {
    CBMDefinition *d;
    if ((d = find_def(r, "Class", name)))
        return d;
    if ((d = find_def(r, "Interface", name)))
        return d;
    if ((d = find_def(r, "Struct", name)))
        return d;
    /* Fallback: any label — covers languages where the extractor uses custom labels */
    return find_def_any(r, name);
}

/*
 * Generic runner for one inherit_case_t row.
 * Returns 0 on pass, 1 on failure (sets FAIL path via printf + return).
 * Cannot use ASSERT macros directly here because they do `return 1` — which
 * is fine since this helper also returns int.  We use manual checks so we
 * can include the case description in the failure message.
 */
static int run_inherit_case(const inherit_case_t *tc) {
    CBMFileResult *r =
        cbm_extract_file(tc->src, (int)strlen(tc->src), tc->lang, "t", tc->path, 0, NULL, NULL);
    if (!r) {
        printf("  FAIL  [%s] cbm_extract_file returned NULL\n", tc->class_name);
        return 1;
    }

    CBMDefinition *cls = find_def_flex(r, tc->class_name);
    if (!cls) {
        printf("  FAIL  [%s] definition not found in extraction result\n", tc->class_name);
        cbm_free_result(r);
        return 1;
    }

    /* When no bases are expected and no min count is set, this is a
     * no-crash / sanity row — skip the rest of the checks. */
    if (!tc->expected_bases[0] && tc->min_base_count == 0) {
        cbm_free_result(r);
        return 0;
    }

    /* Assert base_classes is non-NULL (at least one base expected). */
    if (!cls->base_classes) {
        printf("  FAIL  [%s] base_classes is NULL (expected non-empty)\n", tc->class_name);
        cbm_free_result(r);
        return 1;
    }

    /* Assert each expected base name is present. */
    int ok = 1;
    for (int i = 0; tc->expected_bases[i]; i++) {
        if (!bases_contain(cls, tc->expected_bases[i])) {
            printf("  FAIL  [%s] expected base \"%s\" not found in base_classes\n", tc->class_name,
                   tc->expected_bases[i]);
            ok = 0;
        }
    }

    /* Assert no bad keyword strings appear inside any base name. */
    for (int i = 0; tc->bad_strings[i]; i++) {
        if (bases_contain_substr(cls, tc->bad_strings[i])) {
            printf("  FAIL  [%s] bad string \"%s\" found inside a base_classes entry\n",
                   tc->class_name, tc->bad_strings[i]);
            ok = 0;
        }
    }

    /* Assert minimum count. */
    if (tc->min_base_count > 0) {
        int cnt = bases_count(cls);
        if (cnt < tc->min_base_count) {
            printf("  FAIL  [%s] base_classes has %d entries, expected >= %d\n", tc->class_name,
                   cnt, tc->min_base_count);
            ok = 0;
        }
    }

    cbm_free_result(r);
    return ok ? 0 : 1;
}

/* Convenience macro: run a table of cases, accumulate failures. */
#define RUN_CASES(table)                                               \
    do {                                                               \
        int _fail = 0;                                                 \
        int _n = (int)(sizeof(table) / sizeof(table[0]));              \
        for (int _i = 0; _i < _n; _i++) {                              \
            if (run_inherit_case(&table[_i]) != 0)                     \
                _fail++;                                               \
        }                                                              \
        if (_fail > 0) {                                               \
            printf("  FAIL  %d / %d cases above failed\n", _fail, _n); \
            return 1;                                                  \
        }                                                              \
    } while (0)

/* ═══════════════════════════════════════════════════════════════════
 * C#
 * ═══════════════════════════════════════════════════════════════════ */

static const inherit_case_t csharp_cases[] = {
    /* ── single base class ──────────────────────────────────────── */
    {CBM_LANG_CSHARP,
     "Svc.cs",
     "public class Dog : Animal { }",
     "Dog",
     {"Animal", NULL},
     {":", NULL},
     1},
    /* ── implements single interface ─────────────────────────────── */
    {CBM_LANG_CSHARP,
     "Svc.cs",
     "public class Repo : IRepository { }",
     "Repo",
     {"IRepository", NULL},
     {":", NULL},
     1},
    /* ── base + interface ────────────────────────────────────────── */
    {CBM_LANG_CSHARP,
     "Svc.cs",
     "public class Service : BaseService, IService { }",
     "Service",
     {"BaseService", "IService", NULL},
     {":", NULL},
     2},
    /* ── base + two interfaces ───────────────────────────────────── */
    {CBM_LANG_CSHARP,
     "Svc.cs",
     "public class Worker : BackgroundService, IWorker, IDisposable { }",
     "Worker",
     {"BackgroundService", "IWorker", "IDisposable", NULL},
     {":", NULL},
     3},
    /* ── generic base: recorded with its arity (#3357), the form a generic
     * type's QN carries; consumers fall back to the plain name for a base
     * that is no project type of that arity ─────────────────────────── */
    {CBM_LANG_CSHARP,
     "Svc.cs",
     "public class OrderList : List<Order> { }",
     "OrderList",
     {"List`1", NULL},
     {":", NULL},
     1},
    /* ── generic base + interface ────────────────────────────────── */
    {CBM_LANG_CSHARP,
     "Svc.cs",
     "public class Stack<T> : Collection<T>, IStack<T> { }",
     "Stack",
     {"Collection`1", "IStack`1", NULL},
     {":", NULL},
     2},
    /* ── interface extends two interfaces ────────────────────────── */
    {CBM_LANG_CSHARP,
     "Svc.cs",
     "public interface ICrud : IRead, IWrite { }",
     "ICrud",
     {"IRead", "IWrite", NULL},
     {":", NULL},
     2},
    /* ── abstract class with base ────────────────────────────────── */
    {CBM_LANG_CSHARP,
     "Svc.cs",
     "public abstract class AbstractHandler : BaseHandler { protected abstract void Handle(); }",
     "AbstractHandler",
     {"BaseHandler", NULL},
     {":", NULL},
     1},
    /* ── sealed class ────────────────────────────────────────────── */
    {CBM_LANG_CSHARP,
     "Svc.cs",
     "public sealed class SingletonService : BaseService { }",
     "SingletonService",
     {"BaseService", NULL},
     {":", NULL},
     1},
    /* ── namespace-qualified base ────────────────────────────────── */
    {CBM_LANG_CSHARP,
     "Svc.cs",
     "namespace App { public class Handler : System.Net.Http.HttpMessageHandler { "
     "protected override System.Threading.Tasks.Task<System.Net.Http.HttpResponseMessage> "
     "SendAsync(System.Net.Http.HttpRequestMessage r, System.Threading.CancellationToken c) "
     "{ return null; } } }",
     "Handler",
     {"System.Net.Http.HttpMessageHandler", NULL},
     {":", NULL},
     1},
    /* ── partial class with base ─────────────────────────────────── */
    {CBM_LANG_CSHARP,
     "Svc.cs",
     "public partial class PartialSvc : BaseSvc, IPartial { }",
     "PartialSvc",
     {"BaseSvc", "IPartial", NULL},
     {":", NULL},
     2},
    /* ── record with base ────────────────────────────────────────── */
    {CBM_LANG_CSHARP,
     "Svc.cs",
     "public record OrderRecord(int Id) : BaseRecord(Id), IRecord { }",
     "OrderRecord",
     {"BaseRecord", "IRecord", NULL},
     {":", NULL},
     2},
    /* ── struct implements interface ─────────────────────────────── */
    {CBM_LANG_CSHARP,
     "Svc.cs",
     "public struct Point : IEquatable<Point> { public bool Equals(Point other) => true; }",
     "Point",
     {"IEquatable`1", NULL},
     {":", NULL},
     1},
    /* ── class with four interfaces ──────────────────────────────── */
    {CBM_LANG_CSHARP,
     "Svc.cs",
     "public class Mega : Base, IA, IB, IC, ID { }",
     "Mega",
     {"Base", "IA", "IB", "IC", "ID", NULL},
     {":", NULL},
     5},
    /* ── exception subclass ─────────────────────────────────────── */
    {CBM_LANG_CSHARP,
     "Svc.cs",
     "public class AppException : Exception { public AppException(string msg) : base(msg) {} }",
     "AppException",
     {"Exception", NULL},
     {":", NULL},
     1},
    /* ── nested class with base ──────────────────────────────────── */
    {CBM_LANG_CSHARP,
     "Svc.cs",
     "public class Outer { public class Inner : Outer { } }",
     "Inner",
     {"Outer", NULL},
     {":", NULL},
     1},
    /* ── class in namespace with base ───────────────────────────── */
    {CBM_LANG_CSHARP,
     "Svc.cs",
     "namespace MyApp.Services { public class OrderSvc : BaseOrderSvc, IOrderSvc { } }",
     "OrderSvc",
     {"BaseOrderSvc", "IOrderSvc", NULL},
     {":", NULL},
     2},
    /* ── interface with single parent ───────────────────────────── */
    {CBM_LANG_CSHARP,
     "Svc.cs",
     "public interface IAdvancedService : IBasicService { void AdvancedOp(); }",
     "IAdvancedService",
     {"IBasicService", NULL},
     {":", NULL},
     1},
    /* ── generic class implements generic interface ───────────────── */
    {CBM_LANG_CSHARP,
     "Svc.cs",
     "public class Repo<T> : BaseRepo<T>, IRepo<T> where T : class { }",
     "Repo",
     {"BaseRepo`1", "IRepo`1", NULL},
     {":", "where", NULL},
     2},
    /* ── class with IDisposable + IAsyncDisposable ───────────────── */
    {CBM_LANG_CSHARP,
     "Svc.cs",
     "public class Resource : IDisposable, IAsyncDisposable { "
     "public void Dispose() {} "
     "public System.Threading.Tasks.ValueTask DisposeAsync() => default; }",
     "Resource",
     {"IDisposable", "IAsyncDisposable", NULL},
     {":", NULL},
     2},
    /* ── arity per path segment (#3357): a generic outer type ────── */
    {CBM_LANG_CSHARP,
     "Svc.cs",
     "public class A : Outer<int>.Inner { }",
     "A",
     {"Outer`1.Inner", NULL},
     {"<", ":", NULL},
     1},
    /* ── arity per path segment: both levels generic ────────────── */
    {CBM_LANG_CSHARP,
     "Svc.cs",
     "public class B : Outer<X, Y>.Inner<Z> { }",
     "B",
     {"Outer`2.Inner`1", NULL},
     {"<", ":", NULL},
     1},
    /* ── arity per path segment: a namespace-qualified generic ──── */
    {CBM_LANG_CSHARP,
     "Svc.cs",
     "public class C : Ns.Outer.Inner<T> { }",
     "C",
     {"Ns.Outer.Inner`1", NULL},
     {"<", ":", NULL},
     1},
};

TEST(inherit_csharp) {
    RUN_CASES(csharp_cases);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════
 * C++
 * ═══════════════════════════════════════════════════════════════════ */

static const inherit_case_t cpp_cases[] = {
    /* ── public single base ─────────────────────────────────────── */
    {CBM_LANG_CPP,
     "svc.cpp",
     "class Dog : public Animal { };",
     "Dog",
     {"Animal", NULL},
     {"public", "private", "protected", ":", NULL},
     1},
    /* ── private base ────────────────────────────────────────────── */
    {CBM_LANG_CPP,
     "svc.cpp",
     "class Impl : private Base { };",
     "Impl",
     {"Base", NULL},
     {"public", "private", "protected", ":", NULL},
     1},
    /* ── multiple inheritance ────────────────────────────────────── */
    {CBM_LANG_CPP,
     "svc.cpp",
     "class C : public A, public B { };",
     "C",
     {"A", "B", NULL},
     {"public", "private", "protected", ":", NULL},
     2},
    /* ── struct with base ────────────────────────────────────────── */
    {CBM_LANG_CPP,
     "svc.cpp",
     "struct Derived : Base { int x; };",
     "Derived",
     {"Base", NULL},
     {":", NULL},
     1},
    /* ── virtual inheritance ─────────────────────────────────────── */
    {CBM_LANG_CPP,
     "svc.cpp",
     "class D : public virtual B1, public virtual B2 { };",
     "D",
     {"B1", "B2", NULL},
     {"virtual", "public", ":", NULL},
     2},
    /* ── template base ───────────────────────────────────────────── */
    {CBM_LANG_CPP,
     "svc.cpp",
     "template<typename T> class Stack : public std::vector<T> { };",
     "Stack",
     {"std::vector", NULL},
     /* qualified base: `::` is legitimate, so the bare-`:` separator-leak
      * guard does not apply here (it would match inside `std::vector`). */
     {"public", "template", NULL},
     1},
    /* ── CRTP pattern ────────────────────────────────────────────── */
    {CBM_LANG_CPP,
     "svc.cpp",
     "template<typename Derived> class Base { };\n"
     "class Concrete : public Base<Concrete> { };",
     "Concrete",
     {"Base", NULL},
     {"public", ":", NULL},
     1},
    /* ── abstract class (pure virtual) with public base ──────────── */
    {CBM_LANG_CPP,
     "svc.cpp",
     "class AbstractLogger : public ILogger { public: virtual void log(const char*) = 0; };",
     "AbstractLogger",
     {"ILogger", NULL},
     {"public", ":", NULL},
     1},
    /* ── class in namespace ──────────────────────────────────────── */
    {CBM_LANG_CPP,
     "svc.cpp",
     "namespace net { class Socket : public BaseSocket { }; }",
     "Socket",
     {"BaseSocket", NULL},
     {"public", ":", NULL},
     1},
    /* ── three-way diamond inheritance ──────────────────────────── */
    {CBM_LANG_CPP,
     "svc.cpp",
     "class A { }; class B : public A { }; class C : public A { };\n"
     "class D : public B, public C { };",
     "D",
     {"B", "C", NULL},
     {"public", ":", NULL},
     2},
    /* ── fully qualified base name ───────────────────────────────── */
    {CBM_LANG_CPP,
     "svc.cpp",
     "class MyStream : public std::ostream { public: MyStream() : std::ostream(nullptr) {} };",
     "MyStream",
     {"std::ostream", NULL},
     /* qualified base: bare-`:` guard omitted (matches inside `std::ostream`). */
     {"public", NULL},
     1},
    /* ── protected base ──────────────────────────────────────────── */
    {CBM_LANG_CPP,
     "svc.cpp",
     "class Node : protected TreeNode { };",
     "Node",
     {"TreeNode", NULL},
     {"protected", ":", NULL},
     1},
    /* ── multiple bases with mixed access ────────────────────────── */
    {CBM_LANG_CPP,
     "svc.cpp",
     "class Widget : public Drawable, private EventHandler, protected Serializable { };",
     "Widget",
     {"Drawable", "EventHandler", "Serializable", NULL},
     {"public", "private", "protected", ":", NULL},
     3},
    /* ── exception class from std::exception ─────────────────────── */
    {CBM_LANG_CPP,
     "svc.cpp",
     "#include <stdexcept>\nclass AppError : public std::runtime_error { "
     "public: AppError(const char* m) : std::runtime_error(m) {} };",
     "AppError",
     {"std::runtime_error", NULL},
     /* qualified base: bare-`:` guard omitted (matches inside `std::runtime_error`). */
     {"public", NULL},
     1},
    /* ── template class with multiple template base types ────────── */
    {CBM_LANG_CPP,
     "svc.cpp",
     "template<typename K, typename V>\n"
     "class LruCache : public Cache<K,V>, public Observable { };",
     "LruCache",
     {"Cache", "Observable", NULL},
     {"public", ":", NULL},
     2},
    /* ── nested class with base ──────────────────────────────────── */
    {CBM_LANG_CPP,
     "svc.cpp",
     "class Outer { public: class Inner : public Base { }; };",
     "Inner",
     {"Base", NULL},
     {"public", ":", NULL},
     1},
    /* ── class using final specifier ─────────────────────────────── */
    {CBM_LANG_CPP,
     "svc.cpp",
     "class Leaf final : public Node { };",
     "Leaf",
     {"Node", NULL},
     {"public", "final", ":", NULL},
     1},
    /* ── struct with scoped base ─────────────────────────────────── */
    {CBM_LANG_CPP,
     "svc.cpp",
     "struct MyVisitor : public boost::static_visitor<int> { int operator()(int x) { return x; } "
     "};",
     "MyVisitor",
     {"boost::static_visitor", NULL},
     /* qualified base: bare-`:` guard omitted (matches inside `boost::static_visitor`). */
     {"public", NULL},
     1},
    /* ── policy-based design (two template base policies) ────────── */
    {CBM_LANG_CPP,
     "svc.cpp",
     "template<class StoragePolicy, class LogPolicy>\n"
     "class Engine : public StoragePolicy, public LogPolicy { };",
     "Engine",
     {"StoragePolicy", "LogPolicy", NULL},
     {"public", ":", NULL},
     2},
    /* ── empty base optimization (EBO) ──────────────────────────── */
    {CBM_LANG_CPP,
     "svc.cpp",
     "class EboContainer : private Allocator, public ContainerBase { };",
     "EboContainer",
     {"Allocator", "ContainerBase", NULL},
     {"private", "public", ":", NULL},
     2},
};

TEST(inherit_cpp) {
    RUN_CASES(cpp_cases);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════
 * RUST — impl Trait for Struct
 *
 * Rust does not use `base_classes` on the Struct def.  Instead the
 * extractor populates CBMFileResult.impl_traits (CBMImplTrait array)
 * with {trait_name, struct_name} pairs.
 * ═══════════════════════════════════════════════════════════════════ */

/* Rust helper: check impl_traits array. */
static int rust_has_impl(CBMFileResult *r, const char *trait_name, const char *struct_name) {
    for (int i = 0; i < r->impl_traits.count; i++) {
        CBMImplTrait *it = &r->impl_traits.items[i];
        if (it->trait_name && strcmp(it->trait_name, trait_name) == 0 && it->struct_name &&
            strcmp(it->struct_name, struct_name) == 0)
            return 1;
    }
    return 0;
}

typedef struct {
    const char *src;
    const char *trait_name;
    const char *struct_name;
} rust_impl_case_t;

static int run_rust_impl(const rust_impl_case_t *tc) {
    CBMFileResult *r = cbm_extract_file(tc->src, (int)strlen(tc->src), CBM_LANG_RUST, "t", "lib.rs",
                                        0, NULL, NULL);
    if (!r) {
        printf("  FAIL  [impl %s for %s] extract returned NULL\n", tc->trait_name, tc->struct_name);
        return 1;
    }
    int found = rust_has_impl(r, tc->trait_name, tc->struct_name);
    if (!found) {
        printf("  FAIL  [impl %s for %s] not found in impl_traits\n", tc->trait_name,
               tc->struct_name);
        cbm_free_result(r);
        return 1;
    }
    cbm_free_result(r);
    return 0;
}

#define RUN_RUST_CASES(table)                                                    \
    do {                                                                         \
        int _fail = 0;                                                           \
        int _n = (int)(sizeof(table) / sizeof(table[0]));                        \
        for (int _i = 0; _i < _n; _i++) {                                        \
            if (run_rust_impl(&table[_i]) != 0)                                  \
                _fail++;                                                         \
        }                                                                        \
        if (_fail > 0) {                                                         \
            printf("  FAIL  %d / %d Rust impl cases above failed\n", _fail, _n); \
            return 1;                                                            \
        }                                                                        \
    } while (0)

static const rust_impl_case_t rust_cases[] = {
    /* ── basic trait impl ───────────────────────────────────────── */
    {"trait Greet { fn greet(&self) -> String; }\n"
     "struct Dog;\nimpl Greet for Dog { fn greet(&self) -> String { \"Woof\".into() } }",
     "Greet", "Dog"},
    /* ── Display trait ───────────────────────────────────────────── */
    {"use std::fmt;\nstruct Point { x: f64, y: f64 }\n"
     "impl fmt::Display for Point { fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result { "
     "write!(f, \"({},{})\", self.x, self.y) } }",
     "fmt::Display", "Point"},
    /* ── Iterator trait ──────────────────────────────────────────── */
    {"struct Counter { count: u32 }\n"
     "impl Iterator for Counter { type Item = u32; fn next(&mut self) -> Option<u32> { if "
     "self.count < 5 { self.count += 1; Some(self.count) } else { None } } }",
     "Iterator", "Counter"},
    /* ── From trait ──────────────────────────────────────────────── */
    {"struct Meters(f64);\nstruct Feet(f64);\n"
     "impl From<Feet> for Meters { fn from(f: Feet) -> Self { Meters(f.0 * 0.3048) } }",
     "From", "Meters"},
    /* ── Default trait ───────────────────────────────────────────── */
    {"struct Config { debug: bool, level: u32 }\n"
     "impl Default for Config { fn default() -> Self { Config { debug: false, level: 0 } } }",
     "Default", "Config"},
    /* ── PartialEq + Eq ──────────────────────────────────────────── */
    {"struct Id(u64);\nimpl PartialEq for Id { fn eq(&self, other: &Self) -> bool { self.0 == "
     "other.0 } }\nimpl Eq for Id {}",
     "PartialEq", "Id"},
    /* ── Clone + Copy ────────────────────────────────────────────── */
    {"#[derive(Copy)]\nstruct Tag(u8);\nimpl Clone for Tag { fn clone(&self) -> Self { *self } }",
     "Clone", "Tag"},
    /* ── custom trait for generic struct ─────────────────────────── */
    {"trait Serializable { fn serialize(&self) -> Vec<u8>; }\n"
     "struct Buffer<T> { data: Vec<T> }\n"
     "impl<T: Clone> Serializable for Buffer<T> { fn serialize(&self) -> Vec<u8> { vec![] } }",
     "Serializable", "Buffer"},
    /* ── Drop trait ──────────────────────────────────────────────── */
    {"struct Resource { name: String }\n"
     "impl Drop for Resource { fn drop(&mut self) { println!(\"drop {}\", self.name); } }",
     "Drop", "Resource"},
    /* ── crate-qualified trait ───────────────────────────────────── */
    {"mod io { pub trait Write { fn write(&mut self, buf: &[u8]) -> usize; } }\n"
     "struct Socket;\nimpl io::Write for Socket { fn write(&mut self, buf: &[u8]) -> usize { "
     "buf.len() } }",
     "io::Write", "Socket"},
    /* ── trait impl with associated type ────────────────────────── */
    {"trait Producer { type Item; fn produce(&self) -> Self::Item; }\n"
     "struct Factory;\nimpl Producer for Factory { type Item = u32; fn produce(&self) -> u32 { 42 "
     "} }",
     "Producer", "Factory"},
    /* ── Error trait ─────────────────────────────────────────────── */
    {"use std::fmt;\n"
     "#[derive(Debug)]\nstruct AppError { msg: String }\n"
     "impl fmt::Display for AppError { fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result { "
     "write!(f, \"{}\", self.msg) } }\n"
     "impl std::error::Error for AppError {}",
     "std::error::Error", "AppError"},
    /* ── Ord trait for newtype ────────────────────────────────────── */
    {"use std::cmp::Ordering;\n#[derive(Eq, PartialEq)]\nstruct Priority(u8);\n"
     "impl PartialOrd for Priority { fn partial_cmp(&self, other: &Self) -> Option<Ordering> { "
     "Some(self.cmp(other)) } }\n"
     "impl Ord for Priority { fn cmp(&self, other: &Self) -> Ordering { self.0.cmp(&other.0) } }",
     "Ord", "Priority"},
    /* ── Index trait ─────────────────────────────────────────────── */
    {"use std::ops::Index;\nstruct Matrix { data: Vec<f64>, cols: usize }\n"
     "impl Index<(usize, usize)> for Matrix { type Output = f64; fn index(&self, idx: (usize, "
     "usize)) -> &f64 { &self.data[idx.0 * self.cols + idx.1] } }",
     "Index", "Matrix"},
    /* ── Add operator overload ───────────────────────────────────── */
    {"use std::ops::Add;\n#[derive(Clone, Copy)]\nstruct Vec2 { x: f32, y: f32 }\n"
     "impl Add for Vec2 { type Output = Vec2; fn add(self, rhs: Vec2) -> Vec2 { Vec2 { x: self.x + "
     "rhs.x, y: self.y + rhs.y } } }",
     "Add", "Vec2"},
    /* ── Send + Sync safety impls ─────────────────────────────────── */
    {"struct SharedState { data: std::sync::Mutex<Vec<u8>> }\n"
     "unsafe impl Send for SharedState {}\nunsafe impl Sync for SharedState {}",
     "Send", "SharedState"},
    /* ── Deref coercion ──────────────────────────────────────────── */
    {"use std::ops::Deref;\nstruct Wrapper<T>(T);\n"
     "impl<T> Deref for Wrapper<T> { type Target = T; fn deref(&self) -> &T { &self.0 } }",
     "Deref", "Wrapper"},
    /* ── AsRef trait ─────────────────────────────────────────────── */
    {"struct Path(String);\nimpl AsRef<str> for Path { fn as_ref(&self) -> &str { &self.0 } }",
     "AsRef", "Path"},
    /* ── Hash trait ──────────────────────────────────────────────── */
    {"use std::hash::{Hash, Hasher};\n#[derive(Eq, PartialEq)]\nstruct Key(String);\n"
     "impl Hash for Key { fn hash<H: Hasher>(&self, state: &mut H) { self.0.hash(state); } }",
     "Hash", "Key"},
    /* ── serde Serialize / Deserialize (external crate trait) ────── */
    {"trait Serialize { fn serialize(&self) -> String; }\n"
     "trait Deserialize { fn deserialize(s: &str) -> Self; }\n"
     "struct JsonRecord { id: u64 }\n"
     "impl Serialize for JsonRecord { fn serialize(&self) -> String { "
     "format!(\"{{\\\"id\\\":{}}}\", self.id) } }\n"
     "impl Deserialize for JsonRecord { fn deserialize(_s: &str) -> Self { JsonRecord { id: 0 } } "
     "}",
     "Serialize", "JsonRecord"},
};

TEST(inherit_rust_impls) {
    RUN_RUST_CASES(rust_cases);
    PASS();
}

SUITE(extraction_inheritance) {
    RUN_TEST(inherit_csharp);
    RUN_TEST(inherit_cpp);
    RUN_TEST(inherit_rust_impls);
}
