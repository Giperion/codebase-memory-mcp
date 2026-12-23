/*
 * pipeline.h — Indexing pipeline orchestrator.
 *
 * Orchestrates multi-pass indexing of a repository:
 *   1. Structure: Project/Folder/Package/File nodes
 *   2. Definitions: Extract + write nodes + build registry
 *   3. Imports: Resolve import edges
 *   4. Calls: Call resolution (registry + LSP)
 *   5. Usages: Usage/type_ref edges
 *   6. Semantic: Inherits/decorates/implements
 *
 * Depends on: foundation, extraction, lsp, store, graph_buffer, discover
 */
#ifndef CBM_PIPELINE_H
#define CBM_PIPELINE_H

#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>

#include "cbm.h"                   /* CBMCall for overload selection */
#include "discover/discover.h"     /* cbm_ignored_file_t (#963) */
#include "foundation/constants.h"  /* CBM_SZ_512 */
#include "foundation/hash_table.h" /* CBMHashTable (#1355 pkgmap lookup) */

/* Forward declarations */
typedef struct cbm_store cbm_store_t;
typedef struct cbm_gbuf cbm_gbuf_t;

/* ── Opaque handle ──────────────────────────────────────────────── */

typedef struct cbm_pipeline cbm_pipeline_t;

/* ── Index mode ─────────────────────────────────────────────────── */

#ifndef CBM_INDEX_MODE_T_DEFINED
#define CBM_INDEX_MODE_T_DEFINED
typedef enum {
    /* All modes run the LSP type-aware call/usage resolution (per-file +
     * cross-file). The mode only controls file discovery breadth and whether
     * C/C++ macros become nodes. */
    CBM_MODE_FULL = 0,     /* Full: everything */
    CBM_MODE_MODERATE = 1, /* Moderate: fast discovery, no Macro nodes */
    CBM_MODE_FAST = 2,     /* Fast: skip non-essential files, no Macro nodes */
} cbm_index_mode_t;
#endif

/* ── Pipeline lifecycle ─────────────────────────────────────────── */

/* Create a new pipeline. Caller owns the result. */
cbm_pipeline_t *cbm_pipeline_new(const char *repo_path, const char *db_path, cbm_index_mode_t mode);

/* Mark work that runs without a waiting user. Background pipelines reserve
 * CPU headroom; foreground pipelines retain the initial-index all-core policy. */
void cbm_pipeline_set_background(cbm_pipeline_t *p, bool background);

/* Index the files the name index lists instead of those of the pipeline's own walk. The selection
 * and its strings are borrowed until the pipeline is freed. */
void cbm_pipeline_set_selection(cbm_pipeline_t *p, const cbm_source_selection_t *selection);

/* Leave out C and C++: the index of names and references answers for them (src/refs). Everything in
 * the pipeline that knows these languages still works without this call. */
void cbm_pipeline_leave_out_c_family(cbm_pipeline_t *p);

/* Resolve the worker policy for this pipeline, including environment
 * overrides. */
int cbm_pipeline_worker_count(const cbm_pipeline_t *p);

/* Background width from the foreground width and the headroom width: the
 * headroom, floored at two whenever the foreground width is two or more so an
 * automatic refresh keeps the parallel route. */
int cbm_pipeline_background_worker_width(int foreground, int headroom);

/* Free a pipeline and all its internal state. NULL-safe. */
void cbm_pipeline_free(cbm_pipeline_t *p);

/* Run the full indexing pipeline. Discovers files, extracts, resolves, and
 * dumps to SQLite. Returns 0 on success and non-zero on failure.
 *
 * Treating any non-zero as "the run failed" is always correct. Callers that
 * need to know whether the PREVIOUS generation survived can distinguish the
 * failures by value: the run publishes by renaming a fully validated staging
 * database over the destination, so every abort before that rename leaves the
 * existing database in place. */
#define CBM_PIPELINE_ABORT_PRESERVE_DB (-2) /* aborted pre-publication; previous DB intact */
#define CBM_PIPELINE_PERSIST_FAILED (-4)    /* staging/rollback failure during publication */
/* Resident memory stayed above the budget after back-pressure and one
 * confirmation cycle: the run stops before publication, no partial graph is
 * written, the previous DB is intact (#1997 #832). Distinct from the cancel
 * sentinel so callers can name the cause instead of "pipeline failed". */
#define CBM_PIPELINE_ABORT_OVER_BUDGET (-5)
int cbm_pipeline_run(cbm_pipeline_t *p);

/* Request cancellation of a running pipeline (thread-safe). */
void cbm_pipeline_cancel(cbm_pipeline_t *p);

/* Bind cancellation to a caller-owned atomic flag. The flag must outlive the
 * pipeline and should be initialized before binding. This lets a long-lived
 * server request cancellation without retaining/dereferencing a pipeline
 * pointer that its request thread may concurrently retire. */
void cbm_pipeline_bind_cancel_flag(cbm_pipeline_t *p, atomic_int *cancelled);

/* Get the project name derived from repo_path. Returned string is
 * owned by the pipeline. Valid until cbm_pipeline_free(). */
const char *cbm_pipeline_project_name(const cbm_pipeline_t *p);

/* Override the derived project name with a sanitized user-provided label. */
bool cbm_pipeline_set_project_name(cbm_pipeline_t *p, const char *name);

/* Get the index mode (CBM_MODE_FULL, CBM_MODE_MODERATE, CBM_MODE_FAST). */
int cbm_pipeline_get_mode(const cbm_pipeline_t *p);

/* Get the list of directory subtrees skipped during discovery (#411).
 * *out receives a borrowed array of rel-path strings (owned by the pipeline,
 * valid until cbm_pipeline_free()); *count receives its length. Both are set
 * to NULL/0 when p is NULL or nothing was excluded. Do not free. */
void cbm_pipeline_get_excluded(const cbm_pipeline_t *p, char ***out, int *count);

bool cbm_pipeline_had_format_migration(const cbm_pipeline_t *p);

/* Committed node/edge counts captured at dump time (-1 when dump did not run).
 * Nodes are the #334 plausibility-gate axis; edges are informational only. */
void cbm_pipeline_get_committed_counts(const cbm_pipeline_t *p, int *nodes, int *edges);

/* ── Per-file indexing failures (Stage 2 / Track B) ─────────────── */

/* One source file that was skipped during indexing. All strings are owned by
 * the pipeline (copied on record, freed in cbm_pipeline_free). A skip is the
 * expected, handled outcome of a bad/oversized file — indexing continues and
 * the run still reports status "indexed"; these are surfaced (not errors that
 * fail the run) via MCP `skipped[]` / the CLI / a per-run logfile. */
typedef struct {
    char *path;   /* repo-relative path of the skipped file */
    char *reason; /* human-readable cause (e.g. "oversized (712 MB > 512 MB)",
                   * "parse timeout", "read failed"). For phase "parse_partial"
                   * this carries the 1-based line-range list ("12-40,88-90")
                   * of the unparseable regions. */
    char *phase;  /* "read" | "extract" | "oversized" | "parse_partial".
                   * "parse_partial" (#963) is NOT a skip: the file WAS indexed
                   * but contains tree-sitter ERROR/MISSING regions whose
                   * constructs are absent from the graph (best-effort signal —
                   * absence of the flag is NOT a completeness guarantee). The
                   * MCP layer reports it separately from skipped[]. "cross_lsp"
                   * is a RESERVED phase string for Track C's crash-attribution
                   * signal and is intentionally NOT emitted today (the
                   * cross-LSP passes are best-effort/void with no genuine
                   * per-file failure). */
} cbm_file_error_t;

/* Record a skipped file. path/reason/phase are copied. NULL-safe on p.
 *
 * NOT thread-safe: call it from the sequential extraction pass, or from the
 * parallel merge step (never from inside a parallel worker — workers collect
 * into per-worker lists and merge sequentially). */
void cbm_pipeline_add_file_error(cbm_pipeline_t *p, const char *path, const char *reason,
                                 const char *phase);

/* Borrowed accessor for the recorded skips (owned by the pipeline, valid until
 * cbm_pipeline_free()). out and count are set to NULL and 0 when p is NULL or
 * nothing was skipped. Do not free. */
void cbm_pipeline_get_file_errors(const cbm_pipeline_t *p, cbm_file_error_t **out, int *count);

/* Borrowed accessor for the individually-ignored files captured during
 * discovery (#963 "purposely not indexed" — by design, not failures). count
 * is the stored (capped) length, total the uncapped number seen. Do not
 * free. */
void cbm_pipeline_get_ignored(const cbm_pipeline_t *p, cbm_ignored_file_t **out, int *count,
                              int *total);

/* ── Index lock (prevents concurrent pipeline runs on same DB) ──── */

/* Try to acquire the global index lock. Returns true if acquired,
 * false if another pipeline is already running (non-blocking).
 * Use this in the watcher — skip reindex if busy. */
bool cbm_pipeline_try_lock(void);

/* Acquire the global index lock, blocking until available.
 * Use this in MCP handler and autoindex — wait for busy watcher to finish. */
void cbm_pipeline_lock(void);

/* Release the global index lock. */
void cbm_pipeline_unlock(void);

/* ── FQN helpers (used by passes and external callers) ──────────── */

/* Compute a qualified name: project.dir.parts.name
 * Strips extension, converts / to ., drops __init__ and index.
 * Caller must free() the returned string. */
char *cbm_pipeline_fqn_compute(const char *project, const char *rel_path, const char *name);

/* Module QN: project.dir.parts (no name). Caller must free(). */
char *cbm_pipeline_fqn_module(const char *project, const char *rel_path);

/* Length of the prefix cbm_pipeline_fqn_compute(project, rel_path, name) puts
 * before a symbol `name` (the joining dot excluded): the QN prefix every
 * definition of that file carries, __init__ / index already dropped. Computed
 * without allocating; 0 when unavailable. */
size_t cbm_pipeline_fqn_symbol_prefix_len(const char *project, const char *rel_path);

/* Folder QN: project.dir.parts. Caller must free(). */
char *cbm_pipeline_fqn_folder(const char *project, const char *rel_dir);

/* Resolve an import specifier that uses a relative path (./foo, ../bar)
 * against the importing file's path.  Returns a malloc'd normalized relative
 * path (e.g. "src/api/helpers.h"), or NULL if the specifier is not a relative
 * path — the caller should treat those as external/unresolvable. */
char *cbm_pipeline_resolve_relative_import(const char *source_rel, const char *module_path);

/* Derive project name from an absolute path.
 * Replaces / and : with -, collapses --, trims leading -.
 * A text without a separator is taken as a name, not as a folder of the current directory.
 * Caller must free() the returned string. */
char *cbm_project_name_from_path(const char *abs_path);

/* The name-mapping half of cbm_project_name_from_path, WITHOUT path
 * canonicalization: maps any string to the stored project-name form (unsafe
 * ASCII -> '-', non-ASCII bytes -> two hex digits, dash/dot collapse, trim,
 * #624 length cap). Lets a selector such as a bare non-ASCII folder name be
 * encoded exactly like the segment it came from (#1827). Caller frees. */
char *cbm_project_name_sanitize(const char *name_path);

/* ── Function Registry ──────────────────────────────────────────── */

typedef struct cbm_registry cbm_registry_t;

typedef struct {
    const char *qualified_name; /* borrowed from registry */
    const char *strategy;       /* resolution strategy name */
    double confidence;          /* 0.0–1.0 */
    int candidate_count;
} cbm_resolution_t;

/* Create/free a function registry. */
cbm_registry_t *cbm_registry_new(void);
void cbm_registry_free(cbm_registry_t *r);

/* Register a function/method/class. All strings are copied. The entry's
 * language is unknown, so name-based resolution never filters it out.
 * `is_test` is the caller's test verdict for this symbol: the seeders pass the
 * extractor's (CBMDefinition.is_test: a definition's own test attributes, and
 * for functions, methods and the module the file's test-ness) OR the
 * extractor's file rule (cbm_is_test_file) OR cbm_registry_test_double_path.
 * The registry stores it and scores with it; it does not derive test-ness
 * from the QN. */
void cbm_registry_add(cbm_registry_t *r, const char *name, const char *qualified_name,
                      const char *label, bool is_test);

/* The test-double path rule, for the registry's ranking only: true when the
 * repo-relative path of a symbol's defining file has a directory segment named
 * exactly `fake`, `mock`, `mocks`, `testing` or `testutil`. Projects keep fakes
 * and mocks in ordinary files the extractor rightly does not call tests; a
 * call should still prefer real code over them. The three
 * registry seeders (pass_definitions.c, pass_parallel.c,
 * pipeline_incremental.c) pass the extractor's verdict OR its file rule
 * (cbm_is_test_file, so every definition in a test file ranks as test, not
 * only its callables) OR this, so full and incremental indexes rank alike.
 * Neither path rule decides what a node is. */
bool cbm_registry_test_double_path(const char *rel_path);

/* As cbm_registry_add, recording `lang`: the DETECTED language of the file
 * that defines the symbol (CBM_LANG_COUNT = unknown), which the cross-language
 * veto (cbm_registry_name_guess_vetoed) checks against the caller. */
void cbm_registry_add_lang(cbm_registry_t *r, const char *name, const char *qualified_name,
                           const char *label, CBMLanguage lang, bool is_test);

/* As cbm_registry_add_lang; `module_prefix_len` is
 * cbm_pipeline_fqn_symbol_prefix_len of the defining file. The three graph
 * registration sites (pass_definitions.c, pass_parallel.c,
 * pipeline_incremental.c) all register through this, so full and incremental
 * indexes agree. */
void cbm_registry_add_lang_in_module(cbm_registry_t *r, const char *name,
                                     const char *qualified_name, const char *label,
                                     CBMLanguage lang, size_t module_prefix_len, bool is_test);

/* True when code in `caller` can call a symbol defined in `target` by bare
 * name: same language or same interop family (C and C++; the table lives in
 * registry.c). An unknown language (CBM_LANG_COUNT) on either side is compatible. */
bool cbm_lang_resolution_compatible(CBMLanguage caller, CBMLanguage target);

/* Resolve a callee name using prioritized strategies.
 * import_map: NULL-terminated array of {local_name, resolved_qn} pairs, or NULL.
 * Returns result with qualified_name="" if unresolved. */
cbm_resolution_t cbm_registry_resolve(const cbm_registry_t *r, const char *callee_name,
                                      const char *module_qn, const char **import_map_keys,
                                      const char **import_map_vals, int import_map_count);

/* Cross-language veto for a CALLS resolution made by a caller written in
 * `caller_lang` (its file's detected language). True when `res` is a
 * name-only answer (qualified_suffix, unique_name, suffix_match, the
 * parallel field_type_hint re-pick, or same_module: two files of different
 * languages with the same path stem share a module QN) whose target's recorded language the
 * caller cannot call (cbm_lang_resolution_compatible): a C# call must never
 * bind a Rust symbol by spelling alone. Callers treat a vetoed answer as
 * EMPTY. A veto, not a re-pick: the
 * strategy chain is unchanged. Import-map and lsp_* answers are never
 * vetoed; CBM_LANG_COUNT never vetoes. pass_calls.c and pass_parallel.c
 * MUST apply it identically. Pure; unit-tested in test_registry.c. */
bool cbm_registry_name_guess_vetoed(const cbm_registry_t *r, CBMLanguage caller_lang,
                                    const cbm_resolution_t *res);

/* Per-file memoization cache for is_import_reachable. Thread-local —
 * each resolve worker owns its own cache. Call _begin at the start
 * of resolve_file_calls (or any per-file resolve loop) and _end at
 * the end. The cache MUST be invalidated between files because
 * is_import_reachable's truth depends on the file's import_vals. */
void cbm_registry_reach_cache_begin(int estimated_capacity);
void cbm_registry_reach_cache_end(void);

/* Per-file import-map prefix → module-QN hash. Turns the linear
 * strcmp scan inside resolve_import_map into O(1). Keys/values are
 * BORROWED — caller must keep the import_map arrays alive for the
 * cache lifetime. Invalidate between files via _end. */
void cbm_registry_import_map_cache_begin(const char **keys, const char **vals, int count);
void cbm_registry_import_map_cache_end(void);

/* Per-file full-result cache for cbm_registry_resolve. The same
 * callee_name appears in many call sites within a file; module_qn
 * is constant per file so each name resolves identically. First
 * lookup does the full strategy chain; repeats are O(1) hash hits.
 * This eliminates most of the resolve-chain work on repositories where the
 * same names ("Get", "Add", "New", etc) appear hundreds of times. */
void cbm_registry_resolve_cache_begin(int estimated_capacity);
void cbm_registry_resolve_cache_end(void);

/* Check if a qualified name exists in the registry. */
bool cbm_registry_exists(const cbm_registry_t *r, const char *qn);

/* #1355: drop a project-wide same-name guess (suffix_match / unique_name /
 * field_type_hint / fuzzy) for a BARE call whose name the calling file binds to
 * a NON-RELATIVE (package) import that resolved to nothing in the graph: the
 * call must not become a CALLS edge to an unrelated project symbol of that
 * name. A name the import map does bind, a relative specifier, a
 * member/qualified callee, and every import-/receiver-aware strategy are all
 * kept. `indexed_packages` is the pipeline package map: a specifier naming a
 * package the tree itself declares (a workspace crate) counts as in-tree and is
 * kept too; NULL disables that check. `declared_packages` is the pipeline
 * namespace map and does the same job for namespace specifiers; NULL disables
 * that check. Pure; unit-tested in test_registry.c. */
bool cbm_suppress_external_import_shadow(const char *callee_name, const char *strategy,
                                         const CBMImportArray *file_imports,
                                         const char **import_map_keys, int import_map_count,
                                         const CBMHashTable *indexed_packages,
                                         const CBMHashTable *declared_packages);

/* #725: drop a suffix_match CALLS edge when the caller language and the
 * target file's language disagree. unique_name (candidates == 1) is #1572
 * and is left alone; same_module / import_map / lsp_* are kept.
 * Pure; unit-tested in test_registry.c. */
bool cbm_suppress_cross_language_suffix_match(CBMLanguage caller_lang, const char *target_file_path,
                                              const char *strategy);

/* #1928: USAGE/WRITES/READS analog of the CALLS guard above. Reference edges
 * resolved by the short-name registry carry no import-closure evidence, so a
 * cross-language binding is a bare-name collision for EVERY strategy — drop
 * it whenever the caller's language and the target file's language disagree
 * (the C/C++ header family excepted). Pure;
 * unit-tested in test_registry.c. */
bool cbm_suppress_cross_language_ref(CBMLanguage caller_lang, const char *target_file_path);

/* #1942/#2666: a bare C reference can never denote a struct field — field
 * access is always a selector expression or a designator, and the member half
 * of one is recorded as is_member_access. Drops a READS/WRITES/USAGE bind whose
 * target is a Field when the reference was not the member half of a selector. C
 * only: C++ (which every `.h` is parsed as) and C# legitimately reference their
 * own members bare inside method bodies. Pure; unit-tested in test_registry.c. */
bool cbm_suppress_bare_field_ref(CBMLanguage lang, bool is_member_access, const char *target_label);

/* What to do with a call whose registry resolution landed on a Field node.
 * Pure; unit-tested in test_registry.c. */
typedef enum {
    CBM_FIELD_CALL_KEEP = 0, /* not a Field target, or a language this rule leaves alone */
    CBM_FIELD_CALL_DROP,     /* a Field can never be this call's target */
    CBM_FIELD_CALL_BY_OWNER, /* C/C++ member call: the object's type names the Field */
} cbm_field_call_policy_t;
cbm_field_call_policy_t cbm_call_onto_field_policy(CBMLanguage caller_lang, const char *callee_text,
                                                   const char *target_label,
                                                   const char *target_file_path,
                                                   const char *caller_qn, const char *target_qn);

/* True for a C/C++ call spelled through an arrow (`p->open(fd)`). The
 * short-name registry splits a callee on `.` and `::` only, so such a call
 * comes back from it unresolved; the caller then asks the object's type for
 * the member, as for a dot call. Pure; unit-tested in test_registry.c. */
bool cbm_c_arrow_member_call(CBMLanguage caller_lang, const char *callee_text);

/* True when a reference is the member half of a C `a.b` / `a->b`. Such a
 * reference binds through the C LSP's field-owner rows (the type of `a`); with
 * no typed owner it binds only cbm_registry_unique_field_qn(). C only. Pure;
 * unit-tested in test_registry.c. */
bool cbm_c_member_binds_by_owner(bool is_c, bool is_member_access);

/* True when a file's member accesses follow the C member rule above: every C
 * file, and every `.h`. A `.h` is parsed as C++ because it may be either, and
 * `a.b` / `a->b` means the same in both: the type of `a` names `b`. Without it
 * the inline functions of a C header kept binding members by bare name. Other
 * C++ files are left to their own resolution. Pure; unit-tested in
 * test_registry.c. */
bool cbm_c_member_rule_file(CBMLanguage lang, const char *rel_path);

/* The QN of the Field `member_name` names when exactly one Field in the
 * registry carries that name (symbols of other labels are not candidates for
 * a member); NULL when none or several do. */
const char *cbm_registry_unique_field_qn(const cbm_registry_t *r, const char *member_name);

/* Get the label of a qualified name, or NULL if not found. */
const char *cbm_registry_label_of(const cbm_registry_t *r, const char *qn);
bool cbm_registry_scope_judgeable(const cbm_registry_t *r, const char *scope, size_t len,
                                  const char *candidate_qn);

/* A read, a write or a plain value reference never denotes a call: when `qn`
 * is a Method whose class body also declares a same-named field (the extractor
 * fences that field as `<qn>#field`), the field is the target. Returns the
 * field's QN, else `qn`. Pure; unit-tested in test_registry.c. */
const char *cbm_registry_value_target(const cbm_registry_t *r, const char *qn);

/* Find all QNs with a given simple name. Sets *out and *count.
 * Caller does NOT free the array (owned by registry). */
int cbm_registry_find_by_name(const cbm_registry_t *r, const char *name, const char ***out,
                              int *count);

/* Return total number of entries. */
int cbm_registry_size(const cbm_registry_t *r);

#endif /* CBM_PIPELINE_H */
