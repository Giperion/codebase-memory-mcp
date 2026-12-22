#ifndef CBM_H
#define CBM_H

#include <stdint.h>
#include <stdbool.h>
#include "arena.h"
#include "tree_sitter/api.h"

/* Field lookups by NAME resolve the name with a linear strncmp scan over the
 * grammar's field table on every call -- 951 M strncmp calls on the Go corpus
 * (waste sanitizer, 2026-09-17) across ~1,200 call sites. Tree-sitter's own
 * implementation is exactly "field id for name, then child by field id"; this
 * caches the first half per thread (language, name) and keeps the second.
 * Every extractor includes this header, so every call site gets it. */
TSNode cbm_ts_child_by_field_name(TSNode node, const char *name, uint32_t name_length);
/* Variadic: call sites spell the name and its length as ONE macro argument
 * (TS_FIELD("body") expands to "body", 4), which must expand before the call. */
#define ts_node_child_by_field_name(...) cbm_ts_child_by_field_name(__VA_ARGS__)

// A new language is one value here plus its row in the lang_specs.c table.
typedef enum {
    CBM_LANG_C = 0,
    CBM_LANG_CPP,
    CBM_LANG_CSHARP,
    CBM_LANG_RUST,
    CBM_LANG_COUNT
} CBMLanguage;

// --- Extraction result structs ---

typedef struct {
    const char *name;           // short name
    const char *qualified_name; // project.path.name
    const char *label;          // "Function", "Method", "Class", "Variable", "Module"
    const char *file_path;      // relative path
    uint32_t start_line;
    uint32_t end_line;
    const char *signature;              // parameter text (NULL if none)
    const char *return_type;            // return type text (NULL if none)
    const char *docstring;              // leading doc comment (NULL if none)
    const char *parent_class;           // enclosing class QN for methods (NULL if none)
    const char **decorators;            // NULL-terminated array (NULL if none)
    const char **base_classes;          // NULL-terminated array (NULL if none)
    const char **param_names;           // NULL-terminated array (NULL if none)
    const char **param_types;           // NULL-terminated array (NULL if none)
    const char **signature_param_types; // ordered internal signature types; "?" means unknown
    int signature_param_count;          // number of entries in signature_param_types
    const char **return_types;          // NULL-terminated array (NULL if none)
    int complexity;                     // cyclomatic complexity
    int cognitive;                      // cognitive complexity (nesting-weighted)
    int loop_count;                     // number of loop constructs in the body
    int loop_depth;                     // max nested-loop depth (bottleneck proxy)
    bool is_recursive;                  // body contains a direct self-call (seed for "recursive")
    int param_count;                    // number of parameters (large = complexity smell)
    int max_access_depth;               // deepest chained member/subscript access (a.b.c.d)
    int linear_scan_in_loop;  // count of linear-scan calls (find/contains/indexOf) inside loops
    int alloc_in_loop;        // count of allocation/append calls inside loops
    bool recursion_in_loop;   // a self-call occurs inside a loop body
    bool unguarded_recursion; // recursive with no self-call guarded by a conditional
    int lines;                // body line count
    bool is_exported;
    bool is_abstract;
    bool is_test;
    bool is_entry_point;
    /* Rust only: raw trait path from the exact `impl Trait for Type` block
     * that declared this method. */
    const char *impl_trait;
    /* Set when this FILE holds two or more definitions with this QN and label
     * (`#if`/`#else` twins, a macro redefined per platform, overloads): the
     * graph keeps one node per QN, and this lists every one of those
     * definitions' line spans, the surviving one included, as a JSON array
     * sorted by start line, in graph_buffer.c's variants schema:
     * [{"file_path":"a.c","start_line":10,"end_line":14},
     *  {"file_path":"a.c","start_line":20,"end_line":26}].
     * Carried by the definition the graph keeps for the file (the last by
     * start line), which makes it the node's `variants` property. NULL on
     * every other definition, and in every language outside
     * cbm_is_c_preprocessor_lang. */
    const char *variants;
    /* C# only: declared namespace of a TOP-LEVEL type, "" for the global
     * namespace (proven only by a clean parse), NULL for nested types, an
     * unknown namespace and every other language. Per type, because the
     * file-level namespace_name records only a file's first namespace. */
    const char *decl_namespace;
    /* C++ only: the facts the C/C++ engine reads (CBMDefTypeFacts), in the
     * result arena; NULL for a definition without one and in every other
     * language. Tail field: zero-init stays valid. */
    const struct CBMDefTypeFacts *type_facts;
} CBMDefinition;

/* Facts of one definition that no graph property carries. */
typedef struct CBMDefTypeFacts {
    /* The names its template parameter lists declare, '|'-joined. They never
     * name a type of the project. NULL when absent. */
    const char *type_params;
} CBMDefTypeFacts;

/* Argument captured from a call expression */
typedef struct {
    const char *expr;  // raw expression text ("payload.info", "MY_URL", "'hello'")
    const char *value; // raw resolved string value or NULL (constant propagation)
    int index;         // positional index (0-based)
} CBMCallArg;

#define CBM_MAX_CALL_ARGS 8

/* The qualified name of a C-preprocessor macro (`#define NAME ...` in C and C++)
 * is `<module QN>.<NAME>#macro`. C keeps macros apart from ordinary
 * identifiers, so a macro and a function, type, variable or enumerator may legally share a name in
 * one file; the fence gives the macro an identity of its own, and the plain `<module QN>.<NAME>`
 * always belongs to the definition. `name` stays NAME and the label stays "Macro".
 *
 * Tie rule for anything that resolves a NAME or a plain QN to a node: the
 * definition is the target, and the macro only when no definition is visible. */
#define CBM_MACRO_QN_SUFFIX "#macro"

/* Byte offsets are meaningful only within the source buffer that produced
 * them. C and C++ run both raw and preprocessed extraction passes, and those
 * buffers can contain unrelated occurrences at the same numeric span. */
typedef enum {
    CBM_SOURCE_ORIGIN_RAW = 0,
    CBM_SOURCE_ORIGIN_PREPROCESSED,
} CBMSourceOrigin;

typedef struct {
    const char *callee_name;       // raw callee text ("pkg.Func", "foo")
    const char *enclosing_func_qn; // QN of enclosing function (or module QN)
    /* First arg_count captured arguments, arena-allocated on first capture;
     * NULL when arg_count == 0. Was an inline args[CBM_MAX_CALL_ARGS] (256 of
     * the record's 320 bytes) -- the Go corpus census (2026-09-13) put 825k
     * calls at 251 MB with most of that empty slots. Readers index it exactly
     * as before; only `sizeof` changed. */
    CBMCallArg *args;
    int loop_depth;                   // enclosing loop nesting at the call site
    int branch_depth;                 // enclosing branch nesting at the call site
    int start_line;                   // 1-based source line of the call (for def range-match)
    uint32_t site_start_byte;         // exact AST occurrence span; end > start when present
    uint32_t site_end_byte;           // exclusive byte offset in the source file
    int16_t arg_count;                // captured arguments (<= CBM_MAX_CALL_ARGS)
    uint8_t source_origin;            // CBMSourceOrigin; avoid a 4-byte Windows enum bitfield
    bool requires_lsp_resolution : 1; // synthetic semantic candidate (for example an implicit
                                      // C++ operator). Never fall back to textual resolution.
} CBMCall;

typedef struct {
    const char *local_name;  // local alias or name
    const char *module_path; // resolved module path / QN
} CBMImport;

typedef struct {
    const char *ref_name;          // referenced identifier
    const char *enclosing_func_qn; // QN of enclosing function (or module QN)
    /* Fixed-width fields grouped so the record packs to 32 bytes (was 40; the
     * Go corpus holds 4.68M of these). Field meanings unchanged. */
    uint32_t lexical_scope_id;         // extraction-local scope instance; never graph identity
    uint32_t site_start_byte;          // exact reference-token span; end > start when present
    uint32_t site_end_byte;            // exclusive byte offset in the source file
    CBMSourceOrigin source_origin : 8; // raw source or C-family preprocessed buffer
    bool may_be_call_reference : 1;    // syntactic candidate; exact LSP proof may upgrade its edge
    bool semantic_reference_blocked : 1; // lexical evidence blocks only unproven textual fallback
    bool semantic_reference_local_shadow : 1; // blocker belongs to a non-module lexical scope
    bool is_member_access : 1;                // token is the member half of a selector/attribute
                                              // (`x.f`). The extractor strips the receiver, so
                                              // this is the only surviving record of selector
                                              // shape (#1962). Default false.
} CBMUsage;

typedef struct {
    const char *exception_name;    // exception class/type name
    const char *enclosing_func_qn; // QN of enclosing function
} CBMThrow;

typedef struct {
    const char *var_name;          // variable name
    const char *enclosing_func_qn; // QN of enclosing function
    bool is_write;                 // true = write, false = read
    bool is_member_access;         // var_name is the field half of a selector/member LHS
                                   // (`t.err = x` → "err"); the receiver is stripped here,
                                   // so this is the only record of selector shape (#1962)
} CBMReadWrite;

// Rust: impl Trait for Struct
typedef struct {
    const char *trait_name;  // trait name (raw text)
    const char *struct_name; // struct/type name (raw text)
    /* Exact extracted QN of the implementing type.  Unlike struct_name this
     * does not need a later leaf-name guess, and the relation exists even for
     * an empty `impl Trait for Type {}` block. */
    const char *struct_qn;
} CBMImplTrait;

typedef enum {
    CBM_RESOLVED_INVOCATION = 0,
    CBM_RESOLVED_CALL_REFERENCE,
    /* C-family member access `a.b` / `a->b`: callee_qn is the Field `b` of the
     * type of `a`. One row per (caller, field), not per occurrence, and no site
     * span: the join is by enclosing function and member name. */
    CBM_RESOLVED_FIELD_REFERENCE,
} CBMResolvedKind;

// LSP-resolved invocation/reference: high-confidence type-aware resolution.
typedef struct {
    const char *caller_qn;         // enclosing function QN
    const char *callee_qn;         // resolved target QN (fully qualified)
    const char *strategy;          // "lsp_type_dispatch", "lsp_direct", etc.
    float confidence;              // 0.90-0.95
    const char *reason;            // diagnostic label for unresolved calls (NULL if resolved)
    CBMResolvedKind kind;          // invocation (CALLS) or explicit callable reference
    uint32_t site_start_byte;      // exact source occurrence; end > start when present
    uint32_t site_end_byte;        // exclusive byte offset in the source file
    CBMSourceOrigin source_origin; // raw source or C-family preprocessed buffer
    /* Callable identity (#2061): the resolved overload's signature suffix,
     * appended to callee_qn when the edge is written; NULL = none (always,
     * until a language enables its callable_identity mode). */
    const char *callee_sig;
} CBMResolvedCall;

typedef struct {
    CBMResolvedCall *items;
    int count;
    int cap;
} CBMResolvedCallArray;

/* Refinement status: existing parser/no-op exits are separate from these
 * explicit evaluator failures. The caller retains prior completed output. */
typedef enum {
    CBM_LSP_COMPLETE = 0,
    CBM_LSP_MEMO_FAILED,
    CBM_LSP_DEPTH_EXCEEDED,
} CBMLSPStatus;

// Growable arrays used during extraction.
typedef struct {
    CBMDefinition *items;
    int count;
    int cap;
} CBMDefArray;

typedef struct {
    CBMCall *items;
    int count;
    int cap;
} CBMCallArray;

typedef struct {
    CBMImport *items;
    int count;
    int cap;
} CBMImportArray;

typedef struct {
    CBMUsage *items;
    int count;
    int cap;
} CBMUsageArray;

typedef struct {
    CBMThrow *items;
    int count;
    int cap;
} CBMThrowArray;

typedef struct {
    CBMReadWrite *items;
    int count;
    int cap;
} CBMRWArray;

typedef struct {
    CBMImplTrait *items;
    int count;
    int cap;
} CBMImplTraitArray;

// Full extraction result for one file.
typedef struct CBMFileResult {
    CBMArena arena; // owns every string and array below

    CBMDefArray defs;
    CBMCallArray calls;
    CBMImportArray imports;
    CBMUsageArray usages;
    CBMThrowArray throws;
    CBMRWArray rw;
    CBMImplTraitArray impl_traits;       // Rust: impl Trait for Struct pairs
    CBMResolvedCallArray resolved_calls; // LSP-resolved invocations/references (high confidence)

    const char *module_qn;      // module qualified name
    const char *namespace_name; // declared namespace (C#), NULL if none
    /* C and C++: the repository files the preprocessed pass's #include
     * lookup read (repository-relative, sorted, NULL-terminated; NULL if none).
     * The file's graph depends on their bytes as well as its own, so an
     * incremental refresh re-extracts the file when one of them changes. */
    const char **included_files;

    bool has_error;
    const char *error_msg;
    /* Best-effort parse-coverage signal (experimental). parse_incomplete is true
     * when the parse tree contains tree-sitter ERROR/MISSING nodes — constructs
     * in those regions are silently absent from the graph. error_ranges is a
     * compact "start-end,start-end" list of 1-based line ranges (arena-owned) or
     * NULL. This only marks what we can DETECT: the absence of a flag is NOT a
     * completeness guarantee. Callers should treat a flagged file as "prefer
     * grep here", never treat an unflagged file as provably complete. */
    bool parse_incomplete;
    /* True when the ranges cover so much of the file that they are no longer
     * useful advice — one range over 80% of the line count. The file WAS
     * indexed, but pointing a reader at almost every line tells them nothing,
     * so the report says "read the source" instead of listing the range.
     *
     * The refinement that narrows a whole-file range using the preprocessed
     * parse only runs for C and C++, so another language's file whose root node
     * is ERROR still reports 1-N.
     *
     * Note the naming: this field and the phase string it produces are both
     * `parse_unusable`. The older `parse_incomplete` field emits the phase
     * `parse_partial` instead. That mismatch is historical, not deliberate —
     * do not copy it. */
    bool parse_unusable;
    const char *error_ranges;
    int error_region_count;
    bool is_test_file;
    TSTree *cached_tree; // retained parse tree (caller frees via cbm_free_tree)
    /* The parse alone used more than its share of the per-file budget: the
     * per-file LSP walk and the cross-file resolve skip this file (its
     * unified-extractor defs stay). Set by cbm_extract_file_ex, honoured by
     * cbm_pxc_dispatch_file -- one site for every language. */
    bool lsp_skipped;
    /* The unified walk stopped at its CPU budget: defs/calls/usages found up
     * to that point are kept, the rest of the file is not walked. Implies
     * lsp_skipped. */
    bool walk_truncated;
    /* Size of this file's parse tree, and how much of it the unified walk got
     * through. Reported for a truncated or LSP-skipped file so the coverage
     * report says how much of it is missing, instead of leaving the gap
     * silent. */
    uint32_t tree_nodes;
    uint32_t walk_nodes_visited;

    // Retained source bytes — copied into `arena` by the parallel
    // extract pass so the fused cross-file LSP step in resolve_worker
    // can run without re-reading the file from disk. NULL when the
    // file exceeded the per-file (100 MB) or total (2 GB) retention
    // cap; in that case the cross-file LSP step is skipped for this
    // file (defs/calls already extracted are unaffected).
    const char *source;
    int source_len;

    /* The file's own doc, set on its File node: the Rust inner docs (//!).
     * NULL for other languages and undocumented files. */
    const char *module_doc;
} CBMFileResult;

// --- Extraction context passed to sub-extractors ---

/* The raw line span of a GoogleTest definition the def walk named with
 * cbm_cpp_test_macro_name, and its qualified name. */
typedef struct {
    uint32_t start_line;
    uint32_t end_line;
    const char *qualified_name;
} CBMTestSpan;

/* A top-level function definition of the preprocessed view (directly in the
 * translation unit or in a namespace body) by its bytes in that view, and the
 * raw test span its first and last lines map onto; span -1 when another
 * top-level definition of the view maps onto the same span. */
typedef struct {
    uint32_t start_byte;
    uint32_t end_byte;
    int span;
} CBMTestViewDef;

/* What the preprocessed second view of a C/C++ file needs to name a test body
 * as the raw view did: the raw test definitions sorted by (start_line,
 * end_line), the preprocessor's 1-based map from expanded lines to raw lines
 * (0 = no raw line) with the lines that belong to the file itself, and the
 * view's top-level definitions that map onto a raw test span, in document
 * order (cbm_test_span_index_view). */
typedef struct {
    const CBMTestSpan *spans;
    int count;
    const uint32_t *raw_line_by_line;
    const uint8_t *in_main_file;
    int line_count;
    const CBMTestViewDef *view_defs;
    int view_def_count;
} CBMTestSpanMap;

typedef struct {
    CBMArena *arena;
    /* Scratch for AST traversal, owned by the cbm_extract_file_ex call that
     * built this context and destroyed when it returns. Nothing a
     * CBMFileResult points at may be allocated here: `arena` is the result's
     * own, and it outlives extraction by the whole pipeline (#1997). NULL in a
     * context built without one, in which case the stacks fall back to
     * `arena`. */
    CBMArena *scratch;
    CBMFileResult *result;
    const char *source;
    int source_len;
    CBMLanguage language;
    const char *project;
    const char *rel_path;
    const char *module_qn;
    TSNode root;
    const char *enclosing_class_qn; // for nested class QN computation
    /* Set by extract_class_variables around its extract_var_names calls, so a
     * class-body variable def records which class declares it (parent_class)
     * without changing its module-level qualified name. NULL elsewhere. */
    const char *var_parent_class;
    /* Per-file walk budget in VISITED NODES (0 = unbounded). The unified cursor
     * walk stops once it is spent, so no single file can hold a worker for
     * minutes: a 23 MB single-expression C# test file cost 346 s in usage
     * stamping alone (tree-sitter's ts_node_parent descends from the root,
     * quadratic on a deep tree; 2026-09-14). What was extracted before the stop
     * is kept, and the file is named in the coverage report. Counted in nodes
     * rather than CPU time so that the same file always stops at the same node
     * — see CBM_WALK_MAX_NODES_DEFAULT for what a clock did here. */
    uint32_t walk_budget_nodes;
    bool walk_budget_exhausted;
    /* How many nodes the unified walk actually visited (whether or not it ran
     * out of budget) — the measurement the budget has to be expressed in. */
    uint32_t walk_nodes_visited;
    /* Doc-comment lookup state (extract_defs.c), NULL until first used and
     * allocated in `scratch`: the memo of parents' child arrays. */
    void *doc_memo;
    /* C#: the first named file-scoped namespace among the children of the
     * tree top cs_file_ns_top (extract_defs.c), found once per file. */
    const void *cs_file_ns_top;
    const char *cs_file_ns_name;
    uint32_t cs_file_ns_start;
    /* C++ raw view: the GoogleTest definitions the def walk named
     * (CBMTestSpan, in `scratch`), in walk order. */
    CBMTestSpan *test_spans;
    int test_span_count;
    int test_span_cap;
    /* The preprocessed second view only: the raw view's test definitions and
     * the line map (cbm_test_span_owner_qn). NULL in every raw view. */
    const CBMTestSpanMap *pp_test_spans;
    const char *cpp_namespace_names;
} CBMExtractCtx;

/* GoogleTest test-case macros (TEST, TEST_F, TEST_P, TYPED_TEST, TYPED_TEST_P)
 * parse as function definitions named by the bare macro. A C++ definition is
 * named <MACRO>_<Suite>_<Case> (#1266), and every place that names the caller
 * of a call in such a body names it through this one function: the def walk,
 * the call-scope walk (compute_func_qn) and the C/C++ engine
 * (c_process_function).
 * `func_node` is the function_definition. NULL when `enabled` is false, `name`
 * is not one of the five macros, or the head carries no argument; the caller
 * keeps its own name then. */
char *cbm_cpp_test_macro_name(CBMArena *a, bool enabled, const char *name, TSNode func_node,
                              const char *source);
/* The `enabled` argument above for a file of `language`: C++. */
bool cbm_cpp_test_macro_names_on(CBMLanguage language);
/* The preprocessed view reads a head after macro expansion and without its
 * comments, so it can spell a test differently from the raw view (a project
 * macro among the arguments, a project's own TEST macro). A top-level function
 * definition of that view whose first and last lines map to exactly one raw
 * test definition's span (CBMTestSpanMap), and the only top-level definition
 * of the view that does, is that test: its QN. Otherwise NULL and the caller
 * names the body as usual: a method of a local class, a function written on a
 * one-line test's line, two raw tests on one line. Used by the call scope and
 * the C/C++ engine, the places that name a caller. A binary search over the view's indexed
 * definitions. */
const char *cbm_test_span_owner_qn(const CBMTestSpanMap *map, TSNode function);
/* Index the preprocessed view's top-level function definitions (directly in
 * the translation unit, or in namespace, extern-block, template and
 * conditional bodies; never inside a function or class body) that map onto a
 * raw test span, into map->view_defs (allocated in `a`). One pass over those
 * containers plus a binary search per definition. On allocation failure the
 * index stays empty and no body is named from a span. */
void cbm_test_span_index_view(CBMTestSpanMap *map, CBMArena *a, TSNode root);
#ifdef CBM_ENABLE_TEST_SEAMS
/* Steps of the test-span searches and the view index walk plus spans indexed,
 * since reset. */
void cbm_test_span_test_reset(void);
uint64_t cbm_test_span_test_work(void);
void cbm_test_span_test_count(uint64_t work);
#endif

// --- Public API ---

// Bind third-party allocators (tree-sitter, sqlite3) to mimalloc as
// defense-in-depth, so they never depend on the fragile MI_OVERRIDE symbol
// override (#424). MUST be called as the very first statement of main(), before
// any sqlite3_open*/sqlite3_initialize (SQLITE_CONFIG_MALLOC returns
// SQLITE_MISUSE once sqlite has initialized).
// Idempotent (static guard); intended for single-threaded startup. cbm_init()
// also calls it so non-main entry points (pipeline passes) still get the binds.
// In the test build (no CBM_BIND_TS_ALLOCATOR) this is a no-op.
void cbm_alloc_init(void);
/* SQLite allocates from a dedicated mimalloc heap per thread while on; the
 * index worker turns it on (its default heap holds the graph). Off elsewhere:
 * a long-lived multi-threaded process would pin blocks to dead threads. The
 * switch exists in every build; it changes nothing where the allocator binds
 * are compiled out. */
void cbm_sqlite_dedicated_heap(bool on);

// Initialize the library. Call once at startup. Returns 0 on success.
int cbm_init(void);

/* Compact a finished result: copy everything reachable from it -- every
 * record array at exact count, every string once (interned by content within
 * the file), the retained source -- into one exact-size arena, and destroy the
 * working arena the extractors wrote into. Measured on the Go corpus
 * (2026-09-13): 14.8 GB written per index, 3.4 GB reachable; the rest was
 * node-text copies and abandoned array generations no one could free because
 * the result owned the arena. Call once, after the last per-file write and
 * before the result is cached for later passes. Later appends into the arena
 * still work (growth restarts at the default block). On allocation failure the result is left
 * exactly as it was. */
void cbm_result_compact(CBMFileResult *result);

/* The working arena the extractors write into, per worker thread. Extraction
 * takes it (rewound, pages still mapped) instead of allocating a fresh arena
 * per file; compaction returns it instead of destroying it. Reusing the same
 * addresses directly is what stops the purge/re-commit churn that kept a
 * kernel worker at 15 GB resident with 4-5 GB charged. An arena that grew past
 * CBM_WORK_ARENA_KEEP_BYTES (one giant file) is destroyed, not kept. */
enum { CBM_WORK_ARENA_KEEP_BYTES = 16 * 1024 * 1024 };
void cbm_work_arena_take(CBMArena *into);
void cbm_work_arena_give(CBMArena *from);
/* Drop this thread's kept working arena (end of an extraction pass). */
void cbm_work_arena_release(void);
/* True on a thread that has given a working arena back, i.e. a pipeline
 * worker whose cbm_work_arena_release is guaranteed to run: only such a thread
 * may keep per-thread scratch between files. */
bool cbm_work_arena_keeping(void);
/* Free the compaction scratch this thread kept (cbm_work_arena_release calls it). */
void cbm_result_compact_release_thread(void);

/* Parse one whole file as if its last line ended with "\n" (#2078). The
 * parser sees the source plus one virtual newline when the last byte is not
 * already one; the returned tree is then clamped back to `source_len`, so no
 * node range, point or text reaches past the real bytes. Every whole-file parse
 * goes through here, so a retained tree and a fallback re-parse agree. */
TSTree *cbm_parse_source(TSParser *parser, const char *source, uint32_t source_len,
                         TSParseOptions opts);

// Extract all data from one file. Caller must call cbm_free_result().
// source must remain valid for the duration of the call.
// timeout_micros: per-file tree-sitter parse budget in microseconds of the
// calling thread's CPU time, with a wall-clock backstop of
// CBM_PARSE_WALL_CEILING_FACTOR x the budget (0 = no budget).
CBMFileResult *cbm_extract_file(const char *source, int source_len, CBMLanguage language,
                                const char *project, const char *rel_path, int64_t timeout_micros,
                                const char **extra_defines, // NULL-terminated, or NULL
                                const char **include_paths  // NULL-terminated, or NULL
);

/* The indexed repository as the C-family preprocessed pass's #include lookup
 * sees it (#2993): `root` is the directory rel_path is relative to, and a
 * quoted include resolves only to a file is_indexed() accepts -- one of the
 * files the index run covers -- so the expansion is a function of the indexed
 * tree alone, never of the process working directory. */
typedef struct {
    const char *root;
    bool (*is_indexed)(const void *userdata, const char *rel_path);
    const void *userdata;
} CBMIncludeScope;

/* cbm_extract_file with `include_scope`: where quoted #include names resolve
 * (preprocessor.h); NULL resolves none. */
CBMFileResult *cbm_extract_file_ex(const char *source, int source_len, CBMLanguage language,
                                   const char *project, const char *rel_path,
                                   int64_t timeout_micros,
                                   const char **extra_defines, // NULL-terminated, or NULL
                                   const char **include_paths, // NULL-terminated, or NULL
                                   const CBMIncludeScope *include_scope);

// Free all memory associated with a result.
void cbm_free_result(CBMFileResult *result);

/* Allocate an empty result; cbm_free_result releases it. */
CBMFileResult *cbm_result_alloc(void);

// Free only the cached tree from a result (caller retained it for reuse).
void cbm_free_tree(CBMFileResult *result);

#ifdef CBM_ENABLE_TEST_SEAMS
// Test-only: source bytes this thread has read to locate lines for the #1071
// macro-invocation check, cumulative (#1735).
uint64_t cbm_test_macro_line_scan_bytes(void);
#endif

// Destroy the thread-local parser. Call on worker thread exit.
void cbm_destroy_thread_parser(void);

// This thread's reusable tree cursor, reset to `node`. Child walks run once per
// visited node; a cursor per walk was a malloc + free of its stack each time
// (49.8 M on the Go corpus, waste sanitizer 2026-09-17). Valid until the next
// call on this thread; released with the thread parser.
TSTreeCursor *cbm_thread_cursor(TSNode node);

// Shutdown the library. Call once at exit.
void cbm_shutdown(void);

// Number of 1-based lines in a source buffer. The single line-count convention
// for coverage reporting (#1967): a trailing '\n' ends the last line and opens
// no new one; an empty buffer counts as 1 line. See the definition in cbm.c.
uint32_t cbm_source_line_count(const char *src, int src_len);

// Toggle C/C++ preprocessor Macro-node extraction (#375). The pipeline enables
// it only for full/advanced index modes (it dominates extraction on macro-dense
// codebases). Default ON. Set before extraction; read-only during.
void cbm_set_macro_extraction(int enabled);
int cbm_macro_extraction_enabled(void);

// --- Internal helpers used by extractors ---

#ifdef CBM_ENABLE_TEST_SEAMS
/* Lexical tracking failures, on this thread: the next `successful_pushes`
 * re-entries of an existing lexical scope (a body taking its signature's
 * scope) succeed and every one after them fails, until reset with -1 (the
 * default: none fails). */
void cbm_extract_test_scope_reentry_fail_after(int successful_pushes);
#endif

// Growable array push functions (arena-allocated, no individual free needed).
void cbm_defs_push(CBMDefArray *arr, CBMArena *a, CBMDefinition def);
void cbm_calls_push(CBMCallArray *arr, CBMArena *a, CBMCall call);
void cbm_imports_push(CBMImportArray *arr, CBMArena *a, CBMImport imp);
void cbm_usages_push(CBMUsageArray *arr, CBMArena *a, CBMUsage usage);
void cbm_throws_push(CBMThrowArray *arr, CBMArena *a, CBMThrow thr);
void cbm_rw_push(CBMRWArray *arr, CBMArena *a, CBMReadWrite rw);
void cbm_impltrait_push(CBMImplTraitArray *arr, CBMArena *a, CBMImplTrait it);

#ifdef CBM_ENABLE_TEST_SEAMS
/* #1527 seam: how many of result's calls get a different innermost enclosing
 * Function/Method from the call-context sweep than from the reference
 * per-call scan (0 = identical), or -1 when the sweep could not allocate. */
int cbm_test_enclosing_sweep_mismatches(const CBMFileResult *result);
#endif
void cbm_resolvedcall_push(CBMResolvedCallArray *arr, CBMArena *a, CBMResolvedCall rc);

// --- Sub-extractor entry points ---

void cbm_extract_definitions(CBMExtractCtx *ctx);
/* The same without the file's Module: for a second view of a file (cbm.c, the
 * first-branch projection) whose Module exists already. */
void cbm_extract_definitions_without_module(CBMExtractCtx *ctx);

// C-family source with each `\` CR LF line splice rewritten as space `\` LF so
// the grammars built on tree-sitter-c read it as they read the LF splice
// (#1546). Same length and line breaks as the input; returns `source` itself
// when there is no such splice. Defined in cbm.c.
const char *cbm_c_mask_crlf_splices(CBMArena *arena, const char *source, int source_len);

void cbm_extract_imports(CBMExtractCtx *ctx);

// Single-pass unified extraction (calls, usages, throws, writes, type references).
void cbm_extract_unified(CBMExtractCtx *ctx);

// --- Label predicates ---

// True when `label` names a TYPE-LIKE container definition — a node that can own
// methods/fields, be a base/embedded type, satisfy/declare an interface, and be a
// target of name→type resolution. The canonical set is:
//   Class, Struct, Interface, Enum, Type, Trait.
// Single source of truth for every type-resolution / registry-seeding /
// INHERITS·IMPLEMENTS / LSP-type-registrar consumer, so adding a new type-like
// label updates them all at once instead of scattering `|| strcmp(label,"Struct")==0` across the
// tree. `label` may be NULL (returns false). Defined in helpers.c.
bool cbm_label_is_type_like(const char *label);

// True for labels admitted to the cross-file name registry: Function, Method,
// every type-like container, Variable and Field. Single source of truth for
// registry seeding: the full (pass_definitions.c), parallel (pass_parallel.c)
// and incremental (pipeline_incremental.c) pipelines all seed through this
// predicate so their registries never diverge.
// `label` may be NULL (returns false). Defined in helpers.c.
bool cbm_label_is_registry_symbol(const char *label);

#endif // CBM_H
