/*
 * test_node_parent.c — cbm_node_parent() (internal/cbm/node_parent.h).
 *
 * The lookup must return exactly what ts_node_parent() returns, whatever order
 * the nodes come in, and a long list of declarations must stay near linear:
 * ts_node_parent() searches from the root on every call.
 */
#include "test_framework.h"
#include "cbm.h"
#include "foundation/compat.h" /* cbm_clock_gettime */
#include "lang_specs.h"        /* cbm_ts_language */
#include "node_parent.h"
#include "tree_sitter/api.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ── Sources ─────────────────────────────────────────────────────────── */

typedef struct {
    const char *name;
    CBMLanguage lang;
    const char *text;
    bool broken; /* the parse must report an error */
    bool empty;  /* the tree must hold zero-width nodes */
} np_source_t;

static const np_source_t NP_SOURCES[] = {
    {"nested.cpp", CBM_LANG_CPP,
     "namespace a { namespace b {\n"
     "template <typename T> struct Box : Base<T> {\n"
     "    int f(int x) const { if (x > 0) { for (;;) { return g((((x)))) + h<int>(x)[1]; } }\n"
     "        auto l = [this](int y) { return [y] { return y ? -y : *p; }(); }; return l(x); }\n"
     "    struct In { enum E { A, B = 1 << 2 } e; int (*cb)(int, char *); };\n"
     "};\n"
     "} }\n"
     "#if X\nint a::b::q() { return 1; }\n#elif Y\nint q2;\n#else\nint q3;\n#endif\n",
     false, false},
    {"broken.cpp", CBM_LANG_CPP,
     "int ok() { return 1; }\n"
     "int missing() { return 1 }\n"
     "class C { void f( { } ;; int x[ ; }\n"
     "@@ $$ int = = ;\n"
     "void tail(int a, ) { foo(a, (b; }\n",
     true, true},
    {"nested.cs", CBM_LANG_CSHARP,
     "using System;\nnamespace N { namespace M {\n"
     "[Attr(1)] public class A<T> : B<T>, I where T : new() {\n"
     "    int P { get; set; } = 3;\n"
     "    int F(int x) { if (x > 0) { foreach (var y in new[] { 1, 2 }) { G(((y)), z => { return z + 1; }); } }\n"
     "        return x switch { 1 => 2, _ => H(x)?.K[0] ?? 4 }; }\n"
     "    class In { enum E { X, Y } string s = $\"a{1 + 2}b\"; }\n"
     "} } }\n",
     false, false},
    {"broken.cs", CBM_LANG_CSHARP,
     "class A { void Ok() { G(1); }\n"
     "  void Missing() { G(1) }\n"
     "  int = 5; void ( { }\n"
     "  int F(int a, ) { return (a + ; }\n",
     true, true},
    {"nested.rs", CBM_LANG_RUST,
     "mod a { mod b {\n"
     "#[derive(Debug)] pub struct S<'x, T: Clone> { f: &'x [T; 3], g: Option<Box<T>> }\n"
     "impl<'x, T: Clone> S<'x, T> { pub fn m(&self, n: i32) -> i32 {\n"
     "    if n > 0 { for i in 0..n { match i { 0 => (((n))), _ if i > 2 => { k(i) } _ => 1 }; } }\n"
     "    let c = |x: i32| { move |y| x + y }; c(1)(2) } }\n"
     "enum E { A, B(i32), C { d: u8 } }\n"
     "macro_rules! mm { ($a:expr) => { $a + 1 }; }\n"
     "} }\n",
     false, false},
    {"broken.rs", CBM_LANG_RUST,
     "fn ok() -> i32 { 1 }\n"
     "fn missing() { let x = 1 }\n"
     "struct S { a: , b i32 }\n"
     "fn bad(a: i32, { foo(a, (b; }\n"
     "const = = 3;\n",
     true, true},
    {"empty.cpp", CBM_LANG_CPP, "", false, true},
    {"empty.cs", CBM_LANG_CSHARP, "", false, true},
    {"empty.rs", CBM_LANG_RUST, "", false, true},
};
enum {
    NP_SOURCE_COUNT = sizeof(NP_SOURCES) / sizeof(NP_SOURCES[0]),
    NP_FLAT_LINES = 300,
    NP_LINE_MAX = 80
};

/* `lines` copies of `format`, which takes the line number. Caller frees. */
static char *np_repeat(const char *format, int lines) {
    char *text = malloc((size_t)lines * NP_LINE_MAX + 1);
    size_t at = 0;
    for (int i = 0; text && i < lines; i++) {
        at += (size_t)snprintf(text + at, NP_LINE_MAX, format, i);
    }
    return text;
}

/* ── Trees ───────────────────────────────────────────────────────────── */

typedef struct {
    TSTree *tree;
    TSNode *nodes;    /* every node, in pre-order */
    TSNode *expected; /* ts_node_parent() of each */
    uint32_t count;
} np_tree_t;

static void np_free(np_tree_t *t) {
    free(t->nodes);
    free(t->expected);
    if (t->tree) {
        ts_tree_delete(t->tree);
    }
    memset(t, 0, sizeof(*t));
}

static bool np_parse(np_tree_t *t, CBMLanguage lang, const char *text) {
    memset(t, 0, sizeof(*t));
    TSParser *parser = ts_parser_new();
    if (ts_parser_set_language(parser, cbm_ts_language(lang))) {
        t->tree = ts_parser_parse_string(parser, NULL, text, (uint32_t)strlen(text));
    }
    ts_parser_delete(parser);
    if (!t->tree) {
        return false;
    }
    TSNode root = ts_tree_root_node(t->tree);
    uint32_t cap = ts_node_descendant_count(root);
    t->nodes = malloc(cap * sizeof(TSNode));
    t->expected = malloc(cap * sizeof(TSNode));
    if (!t->nodes || !t->expected) {
        return false;
    }
    TSTreeCursor cursor = ts_tree_cursor_new(root);
    bool more = true;
    while (more && t->count < cap) {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        t->nodes[t->count] = node;
        t->expected[t->count++] = ts_node_parent(node);
        more = ts_tree_cursor_goto_first_child(&cursor);
        while (!more && !ts_tree_cursor_goto_next_sibling(&cursor)) {
            if (!ts_tree_cursor_goto_parent(&cursor)) {
                ts_tree_cursor_delete(&cursor);
                return t->count == cap;
            }
        }
        more = true;
    }
    ts_tree_cursor_delete(&cursor);
    return false; /* more nodes than the tree says it has */
}

static uint32_t np_empty_nodes(const np_tree_t *t) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < t->count; i++) {
        n += ts_node_start_byte(t->nodes[i]) == ts_node_end_byte(t->nodes[i]);
    }
    return n;
}

/* ── Orders ──────────────────────────────────────────────────────────── */

enum { NP_FORWARD, NP_BACKWARD, NP_CLIMB, NP_CLIMB_BACKWARD, NP_JUMP, NP_TWICE, NP_ORDERS };
static const char *const NP_ORDER_NAMES[NP_ORDERS] = {
    "forward", "backward", "climb", "climb backward", "jump", "twice"};

/* The whole TSNode, so an alias or a position that differs counts too. */
static int np_check(TSNode node, TSNode expected, const char *what, const char *order) {
    TSNode got = cbm_node_parent(node);
    if (memcmp(&got, &expected, sizeof(got)) == 0) {
        return 0;
    }
    printf("    %s, %s: parent of %s [%u,%u) is %s, expected %s\n", what, order, ts_node_type(node),
           ts_node_start_byte(node), ts_node_end_byte(node),
           ts_node_is_null(got) ? "(none)" : ts_node_type(got),
           ts_node_is_null(expected) ? "(none)" : ts_node_type(expected));
    return 1;
}

/* Number of wrong answers for one order of questions. */
static int np_ask(const np_tree_t *t, int order, const char *what) {
    int bad = 0;
    uint32_t state = 12345;
    for (uint32_t i = 0; i < t->count && bad < 5; i++) {
        uint32_t k = i;
        if (order == NP_BACKWARD || order == NP_CLIMB_BACKWARD) {
            k = t->count - 1 - i;
        } else if (order == NP_JUMP) {
            state = state * 1103515245u + 12345u;
            k = (state >> 8) % t->count;
        }
        bad += np_check(t->nodes[k], t->expected[k], what, NP_ORDER_NAMES[order]);
        if (order == NP_TWICE) {
            bad += np_check(t->nodes[k], t->expected[k], what, NP_ORDER_NAMES[order]);
        }
        if (order == NP_CLIMB || order == NP_CLIMB_BACKWARD) {
            TSNode at = t->expected[k];
            while (!ts_node_is_null(at) && bad < 5) {
                TSNode up = ts_node_parent(at);
                bad += np_check(at, up, what, NP_ORDER_NAMES[order]);
                at = up;
            }
        }
    }
    return bad;
}

/* Every order in one scope, then every order in a scope of its own. */
static int np_ask_all(const np_tree_t *t, const char *what) {
    int bad = 0;
    CBMParentScope *scope = cbm_parent_scope_begin(t->tree);
    if (!scope) {
        return 1;
    }
    for (int order = 0; order < NP_ORDERS; order++) {
        bad += np_ask(t, order, what);
    }
    cbm_parent_scope_end(scope);
    for (int order = 0; order < NP_ORDERS; order++) {
        scope = cbm_parent_scope_begin(t->tree);
        bad += np_ask(t, order, what);
        cbm_parent_scope_end(scope);
    }
    return bad;
}

TEST(node_parent_equals_tree_sitter_in_every_order) {
    for (int i = 0; i < NP_SOURCE_COUNT; i++) {
        const np_source_t *s = &NP_SOURCES[i];
        np_tree_t t;
        bool parsed = np_parse(&t, s->lang, s->text);
        bool has_error = parsed && ts_node_has_error(ts_tree_root_node(t.tree));
        uint32_t empty = np_empty_nodes(&t);
        int bad = parsed ? np_ask_all(&t, s->name) : 1;
        np_free(&t);
        if (!parsed || has_error != s->broken || (s->empty && empty == 0)) {
            printf("    %s: parsed=%d error=%d empty nodes=%u\n", s->name, parsed, has_error, empty);
        }
        ASSERT_TRUE(parsed);
        ASSERT_EQ(has_error, s->broken);
        if (s->empty) {
            ASSERT_GT(empty, 0);
        }
        ASSERT_EQ(bad, 0);
    }
    PASS();
}

TEST(node_parent_equals_tree_sitter_in_flat_files) {
    static const struct {
        const char *name;
        CBMLanguage lang;
        const char *line;
    } flat[] = {
        {"flat.cpp", CBM_LANG_CPP, "extern void (MACRO *name%d)(int a);\n"},
        {"flat.cs", CBM_LANG_CSHARP, "class C%d { int F(int a) { return a; } }\n"},
        {"flat.rs", CBM_LANG_RUST, "pub fn f%d(a: i32) -> i32 { a }\n"},
    };
    for (size_t i = 0; i < sizeof(flat) / sizeof(flat[0]); i++) {
        char *text = np_repeat(flat[i].line, NP_FLAT_LINES);
        ASSERT_NOT_NULL(text);
        np_tree_t t;
        bool parsed = np_parse(&t, flat[i].lang, text);
        uint32_t lines = parsed ? ts_node_child_count(ts_tree_root_node(t.tree)) : 0;
        int bad = parsed ? np_ask_all(&t, flat[i].name) : 1;
        np_free(&t);
        free(text);
        ASSERT_TRUE(parsed);
        ASSERT_GTE(lines, NP_FLAT_LINES);
        ASSERT_EQ(bad, 0);
    }
    PASS();
}

/* The questions of an outer scope's tree are answered while an inner scope is
 * open, and the outer scope goes on where it was when the inner one ends. The
 * inner scope may be for another tree or for the same one. */
TEST(node_parent_scopes_nest) {
    np_tree_t outer;
    np_tree_t inner;
    ASSERT_TRUE(np_parse(&outer, NP_SOURCES[0].lang, NP_SOURCES[0].text));
    ASSERT_TRUE(np_parse(&inner, NP_SOURCES[2].lang, NP_SOURCES[2].text));
    int bad = 0;
    CBMParentScope *a = cbm_parent_scope_begin(outer.tree);
    for (uint32_t i = 0; i < outer.count; i++) {
        bad += np_check(outer.nodes[i], outer.expected[i], "outer", "before the inner scope");
        if (i % 16 == 0) {
            CBMParentScope *b = cbm_parent_scope_begin(i % 32 == 0 ? inner.tree : outer.tree);
            bad += np_ask(&inner, NP_CLIMB, "inner");
            bad += np_ask(&outer, NP_BACKWARD, "outer inside inner");
            cbm_parent_scope_end(b);
        }
        bad += np_check(outer.nodes[i], outer.expected[i], "outer", "after the inner scope");
    }
    cbm_parent_scope_end(a);
    np_free(&outer);
    np_free(&inner);
    ASSERT_EQ(bad, 0);
    PASS();
}

/* No scope, a scope that has ended, a scope of nothing. */
TEST(node_parent_without_a_scope) {
    for (int i = 0; i < NP_SOURCE_COUNT; i++) {
        np_tree_t t;
        ASSERT_TRUE(np_parse(&t, NP_SOURCES[i].lang, NP_SOURCES[i].text));
        int bad = 0;
        for (int order = 0; order < NP_ORDERS; order++) {
            bad += np_ask(&t, order, NP_SOURCES[i].name);
        }
        cbm_parent_scope_end(cbm_parent_scope_begin(t.tree));
        bad += np_ask(&t, NP_CLIMB, NP_SOURCES[i].name);
        np_free(&t);
        ASSERT_EQ(bad, 0);
    }
    ASSERT_NULL(cbm_parent_scope_begin(NULL));
    cbm_parent_scope_end(NULL);
    PASS();
}

/* ── Growth ──────────────────────────────────────────────────────────── */

typedef struct {
    CBMLanguage lang;
    const char *path;
    const char *head; /* before the lines */
    const char *line;
    int small; /* lines of the smaller file */
} np_growth_t;

/* Milliseconds to extract `lines` lines: the fastest of a few runs, because
 * noise only adds time. Negative when the extraction failed. */
static double np_extract_ms(const np_growth_t *g, int lines) {
    char *body = np_repeat(g->line, lines);
    size_t size = strlen(g->head) + (body ? strlen(body) : 0) + 1;
    char *text = body ? malloc(size) : NULL;
    if (text) {
        snprintf(text, size, "%s%s", g->head, body);
    }
    free(body);
    double best = -1;
    for (int run = 0; text && run < 3; run++) {
        struct timespec from;
        struct timespec to;
        cbm_clock_gettime(CLOCK_MONOTONIC, &from);
        CBMFileResult *r =
            cbm_extract_file(text, (int)size - 1, g->lang, "t", g->path, 0, NULL, NULL);
        cbm_clock_gettime(CLOCK_MONOTONIC, &to);
        bool complete = r && !r->has_error;
        cbm_free_result(r);
        if (!complete) {
            best = -1;
            break;
        }
        double ms = (double)(to.tv_sec - from.tv_sec) * 1000.0 +
                    (double)(to.tv_nsec - from.tv_nsec) / 1000000.0;
        if (best < 0 || ms < best) {
            best = ms;
        }
    }
    free(text);
    return best;
}

/* Four times the lines must cost less than twelve times the time (linear is 4,
 * quadratic 16, cubic 64).
 *
 * The parser reads the plain declarations as a balanced list, on which
 * ts_node_parent() is fast enough by itself. After an unclosed parenthesis the
 * same lines form one deep expression; there every climb used to cost the
 * square of the depth, and 2000 lines of C took minutes. */
TEST(extract_flat_declarations_grow_linearly) {
    enum { TIMES = 4, MAX_GROWTH = 12 };
    static const char pointers[] = "extern void (MACRO *name%d)(int a);\n";
    static const char types[] = "typedef void (MACRO *PFN%d)(GLenum a);\n";
    static const np_growth_t cases[] = {
        {CBM_LANG_CPP, "gl.h", "", pointers, 2000},
        {CBM_LANG_C, "gl.c", "", pointers, 2000},
        {CBM_LANG_CPP, "types.h", "", types, 2000},
        {CBM_LANG_C, "unclosed.c", "void f(((\n", types, 200},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        double small = np_extract_ms(&cases[i], cases[i].small);
        double large = np_extract_ms(&cases[i], cases[i].small * TIMES);
        printf("    [flat] %s: %d lines %.1f ms, %d lines %.1f ms\n", cases[i].path,
               cases[i].small, small, cases[i].small * TIMES, large);
        ASSERT_TRUE(small > 0);
        ASSERT_TRUE(large > 0);
        ASSERT_TRUE(large < small * MAX_GROWTH);
    }
    PASS();
}

SUITE(node_parent) {
    cbm_init();
    RUN_TEST(node_parent_equals_tree_sitter_in_every_order);
    RUN_TEST(node_parent_equals_tree_sitter_in_flat_files);
    RUN_TEST(node_parent_scopes_nest);
    RUN_TEST(node_parent_without_a_scope);
    RUN_TEST(extract_flat_declarations_grow_linearly);
}
