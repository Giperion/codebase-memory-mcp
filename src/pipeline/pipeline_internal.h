#include "foundation/constants.h"
/*
 * pipeline_internal.h — Internal pipeline state shared between pass files.
 *
 * NOT a public header. Only included by pipeline.c and pass_*.c files.
 * Exposes the pipeline context struct for direct field access by passes.
 */
#ifndef CBM_PIPELINE_INTERNAL_H
#define CBM_PIPELINE_INTERNAL_H

#include "pipeline/pipeline.h"
#include "graph_buffer/graph_buffer.h"
#include "store/store.h"
#include "discover/discover.h"
#include "discover/userconfig.h"
#include "git/git_context.h"
#include "foundation/hash_table.h"
#include "cbm.h"
#include "lsp/lsp_def.h" /* CBMLSPDef for cbm_parallel_resolve cross-LSP inputs */
#include <stdatomic.h>
#include <string.h>

/* For the calls of ONE file, on this thread: the names its imports bind through
 * a path that starts inside the project. A qualified callee past the registry's
 * candidate cap may take one as its root (#2924). `names` is borrowed until
 * cbm_registry_project_names_end. */
void cbm_registry_project_names_begin(const char *const *names, int count);
void cbm_registry_project_names_end(void);

/* Internal explicit-language resolution; the public raw API stays raw. */
cbm_resolution_t cbm_registry_resolve_lang(const cbm_registry_t *r, const char *callee_name,
                                           const char *module_qn, const char **import_map_keys,
                                           const char **import_map_vals, int import_map_count,
                                           CBMLanguage lang);
/* As cbm_registry_resolve_lang, for a base class, interface or trait name:
 * Field and Method nodes, which can never be one, do not compete for it. A
 * constructor is a Method named like its class and would otherwise shadow it
 * (#2874). The caller still checks that the answer is type-like. */
cbm_resolution_t cbm_registry_resolve_base(const cbm_registry_t *r, const char *base_name,
                                           const char *module_qn, const char **import_map_keys,
                                           const char **import_map_vals, int import_map_count,
                                           CBMLanguage lang);
/* As cbm_registry_resolve_lang, for a reference made by a definition (USAGE,
 * READS, WRITES): `caller_test` is that definition's test verdict
 * (cbm_pipeline_caller_is_test). Test or test-double code may use test code
 * as freely as real code, so for it no candidate takes the registry's test
 * penalty; a production reference keeps the full rule. */
cbm_resolution_t cbm_registry_resolve_ref(const cbm_registry_t *r, const char *ref_name,
                                          const char *module_qn, const char **import_map_keys,
                                          const char **import_map_vals, int import_map_count,
                                          CBMLanguage lang, bool caller_test);
/* The CALLS variant: as cbm_registry_resolve_lang, except that a bare C call
 * (no `.` / `->`) does not consider Field or Method nodes, which it can never
 * call, and that in a C# file a built-in type keyword root (`int.TryParse`)
 * names a type for the receiver chain check (#2121). */
cbm_resolution_t cbm_registry_resolve_call_lang(const cbm_registry_t *r, const char *callee_name,
                                                const char *module_qn, const char **import_map_keys,
                                                const char **import_map_vals, int import_map_count,
                                                CBMLanguage lang);
/* The registry step of BOTH call resolvers once the LSP has not answered.
 * `scope_qn` is the calling definition; `caller_test` its test verdict, as for
 * cbm_registry_resolve_ref. */
cbm_resolution_t cbm_registry_resolve_call_scoped(const cbm_registry_t *r, const char *callee_name,
                                                  const char *module_qn,
                                                  const char **import_map_keys,
                                                  const char **import_map_vals,
                                                  int import_map_count, CBMLanguage lang,
                                                  const char *scope_qn, bool caller_test);
/* The test verdict of the code making a reference, by the same three rules the
 * registry ranks candidates with: the extractor's verdict stored on the
 * caller's node (cbm_node_is_test), the extractor's file rule
 * (cbm_is_test_file on `rel` and `lang`) and the test-double path rule
 * (cbm_registry_test_double_path). Both call resolvers and both reference
 * resolvers ask it, so full and incremental indexes agree. */
bool cbm_pipeline_caller_is_test(const cbm_gbuf_node_t *source, const char *rel, CBMLanguage lang);
#ifdef CBM_ENABLE_TEST_SEAMS
void cbm_pxc_test_import_probe_fail_after(int successful_allocations);
#endif

/* ── Shared pipeline constants ─────────────────────────────────── */

/* Per-file tree-sitter parse budget, in MICROSECONDS of this thread's CPU time
 * (5 s). Passed as cbm_extract_file*()'s timeout_micros; a generous wall-clock
 * ceiling (CBM_PARSE_WALL_CEILING_FACTOR x, ~60 s) backstops a stuck parse.
 * It is a time budget, not a byte budget. */
#define CBM_EXTRACT_BUDGET 5000000

/* CBM_PIPELINE_ABORT_PRESERVE_DB / CBM_PIPELINE_PERSIST_FAILED moved to
 * pipeline.h — callers legitimately distinguish them (the header's contract
 * always said so). FORCE_FULL_REINDEX never escapes the orchestrator and
 * stays internal. All three are distinct from CBM_NOT_FOUND, the normal
 * "no incremental route; continue with a full index" sentinel. */
#define CBM_PIPELINE_FORCE_FULL_REINDEX (-3)

/* A file and the directory beside it share a stem (`pkg/foo.c` beside
 * `pkg/foo/`): the file's Module QN equals the directory's Folder QN, and the
 * graph buffer keeps only the Folder. The Folder yields and is spelled
 * `proj.pkg.foo/` (cbm_stem_marks_folder_qn). Symbol QNs never change. The
 * marks are built from the discovered files once per run. */
typedef struct {
    CBMArena arena;           /* owns the QN keys of the table */
    CBMHashTable *module_qns; /* Module QNs of the files */
} cbm_stem_marks_t;

void cbm_stem_marks_init(cbm_stem_marks_t *m, const char *project, const cbm_file_info_t *files,
                         int file_count);
void cbm_stem_marks_free(cbm_stem_marks_t *m);
/* rel_dir's Folder QN, marked when it must yield, written into buf; NULL
 * when it does not fit. */
const char *cbm_stem_marks_folder_qn(const cbm_stem_marks_t *m, const char *project,
                                     const char *rel_dir, char *buf, size_t buf_size);

/* True when a graph node is a structural directory container (Folder/Project)
 * rather than a code node. An enclosing-scope lookup for a CLASS-LEVEL
 * usage/call (enclosing_func_qn == module_qn) can land on the ONE
 * Folder/Project node of that QN. Sourcing an edge there conflates files into a
 * single source node with an arbitrary file_path (#787). Source-node finders
 * must treat such a hit as a miss and fall back to the per-file File node. */
static inline bool cbm_pipeline_node_is_dir_container(const cbm_gbuf_node_t *node) {
    return node && node->label &&
           (strcmp(node->label, "Folder") == 0 || strcmp(node->label, "Project") == 0);
}

/* Time unit conversions */
#define CBM_MS_PER_SEC 1000.0
#define CBM_US_PER_SEC_F 1e6

/* ── Pipeline context (internal) ─────────────────────────────────── */

/* Manifest collection entry. */
typedef struct {
    char *pkg_name;   /* heap: the crate name an import spells */
    char *entry_rel;  /* heap: "crates/pkg/src/lib" (no extension) */
    char *source_rel; /* heap: the manifest file that yielded this entry; NULL if hand-built */
    int source_seq;   /* position among that manifest's entries, in the parser's order */
} cbm_pkg_entry_t;

/* Growable array of package entries. */
typedef struct {
    cbm_pkg_entry_t *items;
    int count;
    int cap;
} cbm_pkg_entries_t;

void cbm_pkg_entries_init(cbm_pkg_entries_t *e);
void cbm_pkg_entries_free(cbm_pkg_entries_t *e);

/* A file's declared namespace clause, as persisted on its File node
 * (`package` property) by the previous index generation. */
typedef struct {
    char *rel_path;       /* heap */
    char *namespace_name; /* heap, raw (un-normalized) clause */
} cbm_file_namespace_t;

/* Shared context passed to each pass function.
 * Derived from cbm_pipeline_t fields during run. */
typedef struct {
    const char *project_name; /* borrowed from pipeline */
    const char *repo_path;    /* borrowed from pipeline */
    /* The rel_path of every file of the run's whole discovery (keys borrowed
     * from its file list), also when a pass is handed only some of them: the
     * files a C-family #include may resolve to (#2993). NULL: none resolves. */
    const CBMHashTable *indexed_files;
    cbm_gbuf_t *gbuf;         /* owned by pipeline */
    cbm_registry_t *registry; /* owned by pipeline */
    atomic_int *cancelled;    /* pointer to pipeline's cancelled flag */
    cbm_pipeline_t *pipeline; /* back-pointer for recording per-file skips
                               * (Stage 2 / Track B). May be NULL on paths that
                               * don't record; cbm_pipeline_add_file_error is
                               * NULL-safe. */
    int mode;                 /* cbm_index_mode_t (0=full, 1=moderate, 2=fast) */

    /* Extraction result cache (sequential pipeline optimization).
     * When non-NULL, pass_definitions stores results here instead of freeing,
     * and pass_calls/usages/semantic reuse cached results instead of re-extracting.
     * Indexed by file position in the files[] array. Owned by pipeline.c. */
    CBMFileResult **result_cache;

    /* Directory subtrees excluded during discovery. Borrowed from pipeline.c. */
    char **excluded_dirs;
    int excluded_count;

    /* Namespace clauses of the files this run does NOT re-extract, read back
     * from their File nodes by the incremental routes. The namespace map is
     * built from the files handed to a pass, and an incremental pass receives
     * only the changed files; without these the map would know only the
     * changed files' namespaces and an import into an unchanged one would
     * resolve differently than in a full build.
     * NULL/0 on a full build. Owned by pipeline_incremental.c. */
    const cbm_file_namespace_t *stored_namespaces;
    int stored_namespace_count;

    /* Sequential cross-LSP registry arena. The lsp_cross pass builds its
     * shared per-language registries here; resolved_calls entries may BORROW
     * strings owned by these registries, and the later calls pass still
     * reads them — so the arena is OWNED and destroyed by
     * run_sequential_pipeline AFTER all passes, never by the lsp_cross pass
     * itself (destroying at pass end was a use-after-free in pass_calls).
     * Mirrors the parallel path, where cross_lsp_arena outlives the fused
     * resolve. */
    CBMArena seq_cross_arena;
    bool seq_cross_arena_live;
    /* Sequential lsp_cross only: the per-file module-QN strings the collected
     * defs (and through them the shared cross registries in seq_cross_arena)
     * borrow. The registries outlive the pass so pass_calls can read borrowed
     * strings -- these must too. Ownership transfers here at the end of the
     * pass; released beside the arena. Freeing them at pass end was a
     * use-after-free first observable on the real-repo corpus tier. */
    char **seq_cross_def_modules;
    int seq_cross_def_module_count;

    /* Spill / admission control (2026-09-13). spill_mode latches on the first
     * over-budget observation in the extract gate (or on CBM_MEM_SPILL=1):
     * from then on every compacted result is parked on disk instead of held
     * in the cache, results already cached are swept out, and every later
     * consumer (registry build, def collection, resolve) loads a result only
     * for the moment it reads it. Memory then sits at the floor -- graph +
     * registries + in-flight files -- and the run pays with disk reads.
     * NULL/0 = results stay in memory as always. Owned by pipeline.c. */
    struct cbm_result_spill *spill;
    _Atomic int spill_mode;
    /* Set by the ONE owner whose every result-cache consumer goes through
     * cbm_pipeline_result_acquire()/release() and that closes the store
     * (run_parallel_pipeline). An owner that leaves it false never spills:
     * the incremental and probe routes still hand the cache array to passes
     * that index it directly, so they keep results in memory (follow-up). */
    bool spill_allowed;
} cbm_pipeline_ctx_t;

/* The local names of a Rust file's imports whose written path starts in the
 * project: `crate`, `self`, `super`, a child module or a workspace crate; never
 * `std`, `core` or a dependency. Writes at most `cap` of them to `out`, borrowed
 * from `imports`, and returns how many. */
int cbm_pipeline_rust_project_import_names(const cbm_pipeline_ctx_t *ctx, const char *source_rel,
                                           const CBMImportArray *imports, const char **out,
                                           int cap);

/* The set for cbm_pipeline_ctx_t.indexed_files: every rel_path of `files`
 * (keys borrowed; free with cbm_ht_free). NULL on allocation failure. */
CBMHashTable *cbm_pipeline_indexed_files_new(const cbm_file_info_t *files, int file_count);
/* The #include scope of a pass's C-family extraction: the run's repository
 * root and its indexed files. */
CBMIncludeScope cbm_pipeline_include_scope(const cbm_pipeline_ctx_t *ctx);

/* ── Result-cache access contract (spill mode) ────────────────────────
 * After extraction a slot of the result cache is either the in-memory result
 * or NULL with the result parked on disk (ctx->spill). Every consumer reads a
 * slot through this pair; a pass that indexes the array itself is blind to
 * parked results. `want` (NULL = always) sees the parked HEADER first
 * -- counts are valid, pointers are not -- and can veto the load, so a pass
 * after one rare list does not read every parked result back from disk. */
typedef bool (*cbm_result_want_fn)(const CBMFileResult *header);
CBMFileResult *cbm_pipeline_result_acquire(const cbm_pipeline_ctx_t *ctx, CBMFileResult **cache,
                                           int i, cbm_result_want_fn want, bool *loaded);
/* True when a graph-buffer node carries is_test:true in its properties JSON.
 * The incremental registry seed has only the persisted node, not the
 * CBMDefinition the definition passes hand to cbm_registry_add, and both must
 * give the registry the same verdict for the same symbol. */
bool cbm_node_is_test(const cbm_gbuf_node_t *n);

void cbm_pipeline_result_release(CBMFileResult *r, bool loaded);

/* Log the store counters, close and delete the store, drop the latch. */
void cbm_pipeline_spill_close(cbm_pipeline_ctx_t *ctx);

/* The File node of `rel` in `gbuf` (NULL when it has none): the one lookup
 * for "this file as an edge source", by the name cbm_pipeline_fqn_compute
 * gives every File node. */
const cbm_gbuf_node_t *cbm_pipeline_file_node(const cbm_gbuf_t *gbuf, const char *project,
                                              const char *rel);

static inline int cbm_pipeline_relpath_is_excluded(const char *rel_path, char *const *excluded_dirs,
                                                   int excluded_count) {
    if (!rel_path || rel_path[0] == '\0' || !excluded_dirs || excluded_count <= 0) {
        return 0;
    }
    for (int i = 0; i < excluded_count; i++) {
        const char *excluded = excluded_dirs[i];
        if (!excluded || excluded[0] == '\0') {
            continue;
        }
        size_t n = strlen(excluded);
        if (strncmp(rel_path, excluded, n) == 0 && (rel_path[n] == '\0' || rel_path[n] == '/')) {
            return SKIP_ONE;
        }
    }
    return 0;
}

/* Get the current pipeline's package map (NULL if none). */
CBMHashTable *cbm_pipeline_get_pkgmap(void);
void cbm_pipeline_set_pkgmap(CBMHashTable *map);

/* Get the current pipeline's declared-package map (NULL if none): the
 * namespace → File-QN map built from every indexed file's own `namespace`
 * declaration. The import passes build it to resolve namespace imports; it is
 * published here so the call passes can ask whether a specifier names a
 * namespace the tree itself declares (#1355). Set before resolve starts, read
 * only afterwards — same single-writer contract as the pkgmap above. */
CBMHashTable *cbm_pipeline_get_nsmap(void);
void cbm_pipeline_set_nsmap(CBMHashTable *map);

/* Unified module resolver: relative → pkgmap → fqn_module fallback.
 * Handles bare specifiers via pkgmap lookup with prefix matching.
 * Caller must free() the returned string. */
char *cbm_pipeline_resolve_module(const cbm_pipeline_ctx_t *ctx, const char *source_rel,
                                  const char *module_path);

/* Resolve an import to its in-graph target node, or NULL if unresolvable.
 *
 * Resolution order (first hit wins), after the exact header lookup of a
 * C-family #include:
 *   1. Module-path resolution (relative / pkgmap / fqn_module) → existing node.
 *   2. namespace_map[module_path-prefix] → File/symbol node QN (C# `using` of a
 *      NAMESPACE that the path-based QN cannot express).
 *   3. Symbol-name fallback: the import's last path segment matched against an
 *      in-graph definition node of the same simple name in a different file
 *      (Rust `use crate::util::helper`, ...).
 *
 * `namespace_map` may be NULL (skips step 2).  `source_file_qn` is the importing
 * file's __file__ QN, used to avoid self-imports in step 3. */
const cbm_gbuf_node_t *cbm_pipeline_resolve_import_node(const cbm_pipeline_ctx_t *ctx,
                                                        const char *source_rel,
                                                        const char *source_file_qn,
                                                        CBMLanguage language, const CBMImport *imp,
                                                        CBMHashTable *namespace_map);

/* The import-resolution map of one definitions/registry pass, built after
 * all definition nodes are in the graph buffer:
 *
 *   namespace_map: namespace → '\n'-separated File-node QNs of every file
 *     declaring it (e.g. "App.Utils"), for C# `using`. NULL when no file
 *     declares a namespace.
 *
 * `namespaces[i]` is the clause of files[i] or NULL — a caller that spilled
 * results must still supply it (cbm_result_spill_namespace): a file missing
 * from the map does not fail to resolve, it resolves through the looser
 * fallback, so an incomplete map CHANGES the graph instead of shrinking it.
 * ctx->stored_namespaces complete the map on an incremental run. Each
 * declaring file's clause is also recorded as the `package` property of its
 * File node, which is where a later incremental run reads it from. Free with
 * cbm_pipeline_namespace_map_free. */
void cbm_pipeline_import_maps_build(const cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                                    int file_count, const char *const *namespaces,
                                    CBMHashTable **namespace_map);

/* Build a namespace → File-node-QN map from the files' namespace names. Each
 * file that declared a namespace contributes one entry keyed by the namespace
 * string (e.g. "App.Utils"). A file missing from the map does not fail to
 * resolve -- it resolves through the looser fallback, so an incomplete map
 * CHANGES the graph instead of shrinking it. */
CBMHashTable *cbm_pipeline_namespace_map_build_names(const char *project_name,
                                                     const char *const *namespaces,
                                                     const char *const *rels, int count);
void cbm_pipeline_namespace_map_free(CBMHashTable *map);

/* Parse a manifest file and collect pkg entries. Returns true if basename matched. */
bool cbm_pkgmap_try_parse(const char *basename, const char *rel_path, const char *source,
                          int source_len, cbm_pkg_entries_t *entries);

/* Merge collected entries into a hash table. Returns NULL if no entries. */
CBMHashTable *cbm_pkgmap_build(cbm_pkg_entries_t *worker_entries, int worker_count,
                               const char *project_name);

/* Collect the entries of every manifest under the repository. */
int cbm_pkgmap_scan_repo(const char *repo_path, cbm_pkg_entries_t *entries, char **excluded_dirs,
                         int excluded_count);
/* Build pkgmap by walking the repository for its manifests; NULL without a
 * walk when the run indexes no Rust file, the only language that reads it. */
CBMHashTable *cbm_pkgmap_build_from_repo(const cbm_pipeline_ctx_t *ctx);

/* Free pkgmap and all owned strings. */
void cbm_pkgmap_free(CBMHashTable *pkgmap);

/* Check cancellation. Returns non-zero if cancelled. */
static inline int cbm_pipeline_check_cancel(const cbm_pipeline_ctx_t *ctx) {
    return atomic_load(ctx->cancelled) ? CBM_NOT_FOUND : 0;
}

/* Both semantic passes read the same file facts and write to their own edge buffer. */
typedef struct {
    CBMLanguage lang;
    const char *module_qn;
    const char **imp_keys;
    const char **imp_vals;
    int imp_count;
} cbm_base_scope_t;

int cbm_semantic_base_edges(const cbm_pipeline_ctx_t *ctx, cbm_gbuf_t *edges,
                            const CBMDefinition *def, const cbm_gbuf_node_t *node,
                            const cbm_base_scope_t *scope);

/* Edge type for an explicit base-class relation, keyed off the resolved
 * TARGET node's label: Interface → IMPLEMENTS, anything else → INHERITS.
 * The single decision point for BOTH the sequential semantic pass and the
 * parallel per-file resolve — the two venues must never diverge. */
const char *cbm_semantic_base_edge_type(const cbm_gbuf_node_t *base_node);

/* Explicit-language override detection on the full graph (serial tail).
 * For every IMPLEMENTS/INHERITS edge, matches the source class's
 * DEFINES_METHOD children by name against the base's and creates Method→Method
 * OVERRIDE edges. Returns edge count created. */
int cbm_pipeline_override_explicit(cbm_pipeline_ctx_t *ctx);

/* ── Parallel pipeline prototypes (pass_parallel.c) ─────────────── */

/* Phase 3A: Parallel extract + create definition nodes.
 * Each worker creates nodes in a per-worker gbuf, then merges into ctx->gbuf.
 * Caches CBMFileResult* in result_cache[file_idx] for reuse in Phase 3B/4.
 * shared_ids provides globally unique node/edge IDs across workers. */

/* Source-retention tuning for cbm_parallel_extract_ex. Zero-valued byte caps
 * mean "use the derived default" (RAM-fraction total, clamped to an absolute
 * ceiling; modest per-file cap); CBM_RETAIN_TOTAL_MB / CBM_RETAIN_PER_FILE_MB
 * override those. retain_sources_set=false keeps the default retain policy. */
typedef struct {
    bool retain_sources;
    bool retain_sources_set; /* false keeps the default retain_sources policy */
    size_t retain_total_budget_bytes;
    size_t retain_per_file_max_bytes;
} cbm_parallel_extract_opts_t;

int cbm_parallel_extract_ex(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files, int file_count,
                            CBMFileResult **result_cache, _Atomic int64_t *shared_ids,
                            int worker_count, const cbm_parallel_extract_opts_t *opts);
int cbm_parallel_extract(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files, int file_count,
                         CBMFileResult **result_cache, _Atomic int64_t *shared_ids,
                         int worker_count);

/* Sync the main buffer's id counter after a parallel extract or resolve.
 * Merged worker nodes keep their shared ids, and merged edges take fresh ids
 * from the main counter after the highest of them, so the main counter can
 * end above the shared one. */
void cbm_pipeline_sync_next_id(cbm_gbuf_t *gb, _Atomic int64_t *shared_ids);
/* Test seam: runs on the syncing thread right before each such sync. */
void cbm_pipeline_set_id_sync_hook_for_tests(void (*hook)(cbm_gbuf_t *, void *), void *ctx);

/* Phase 3B: Serial registry build from cached extraction results.
 * Creates DEFINES, DEFINES_METHOD, and IMPORTS edges in ctx->gbuf.
 * Registers callable symbols (Function/Method/Class) in ctx->registry. */
int cbm_build_registry_from_cache(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                                  int file_count, CBMFileResult **result_cache);

/* Phase 4: Parallel call/usage/semantic resolution.
 * Each worker resolves calls, usages, throws, rw, inherits, decorates,
 * and implements edges into per-worker edge bufs, then merges. */
/* Opaque module-def index — defined in pass_lsp_cross.c. Forward-declared
 * here so we can include it in cbm_parallel_resolve's signature without
 * pulling the pass header into every consumer of pipeline_internal.h. */
struct CBMModuleDefIndex;

/* cbm_parallel_resolve's cross_registries param is typed `void*` to avoid
 * pulling the language LSP headers into every TU that includes pipeline_internal.h.
 * Callers cast a CBMCrossLspRegistries* (defined in pass_lsp_cross.h). */

int cbm_parallel_resolve(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files, int file_count,
                         CBMFileResult **result_cache, _Atomic int64_t *shared_ids,
                         int worker_count,
                         /* Cross-file LSP inputs — pre-built once by the caller and
                          * shared read-only across workers (typed non-const to match
                          * the existing cbm_run_X_lsp_cross signatures the resolve
                          * worker forwards them to). Pass NULL/0/NULL to skip. */
                         CBMLSPDef *all_defs, int def_count, char *const *def_modules,
                         /* Optional inverted index module_qn → defs[] — fallback
                          * path when there's no pre-built registry for this lang. */
                         struct CBMModuleDefIndex *module_def_index,
                         /* Optional Tier 2 full: pre-built per-language registries.
                          * For each language with a non-NULL entry, workers use the
                          * cbm_run_X_lsp_cross_with_registry fast path (skip per-
                          * file registry build entirely). Falls back to the filter
                          * + per-file build path when entry is NULL or struct is NULL.
                          * Typed as void* here to dodge the typedef/tag ordering
                          * problem — pass_parallel.c casts back to CBMCrossLspRegistries*. */
                         void *cross_registries);

/* ── Pass function prototypes ────────────────────────────────────── */

int cbm_pipeline_pass_definitions(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                                  int file_count);

int cbm_pipeline_pass_calls(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files, int file_count);

/* Cross-file LSP type-aware call resolution pass. Augments per-file
 * resolved_calls with cross-file resolutions before call edges are emitted.
 * Implementation: src/pipeline/pass_lsp_cross.c. */
int cbm_pipeline_pass_lsp_cross(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                                int file_count, CBMFileResult **cache);

int cbm_pipeline_pass_usages(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files, int file_count);

int cbm_pipeline_pass_semantic(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                               int file_count);

/* ── Incremental pipeline (pipeline_incremental.c) ───────────────── */

/* Run incremental re-index on an existing disk DB.
 * Classifies files by mtime+size, deletes changed nodes, re-parses changed
 * files, merges into disk DB. Returns 0 on success. */
int cbm_pipeline_run_incremental(cbm_pipeline_t *p, const char *db_path, cbm_file_info_t *files,
                                 int file_count, const cbm_file_hash_t *baseline_manifest,
                                 int baseline_count, bool force_full_on_mismatch);

/* The exact no-op test cbm_pipeline_run_incremental routes by, read-only on
 * an already opened generation: true when that generation is current for the
 * pipeline's mode and records exactly the baseline manifest. */
bool cbm_pipeline_incremental_generation_exact(cbm_pipeline_t *p, cbm_store_t *store,
                                               const cbm_file_hash_t *baseline_manifest,
                                               int baseline_count);

/* Exact semantic inputs for no-op/forced-full routing. The manifest contains
 * every discovered source plus repository controls actually consumed by
 * discovery, package mapping, and extension overrides. */
#define CBM_SEMANTIC_INPUT_PREFIX ".codebase-memory/.semantic-input/"
#define CBM_SEMANTIC_INPUT_GIT_CONTEXT CBM_SEMANTIC_INPUT_PREFIX "git-context-v1"
#define CBM_SEMANTIC_INPUT_GLOBAL_CONFIG CBM_SEMANTIC_INPUT_PREFIX "global-extension-config-v1"
#define CBM_SEMANTIC_INPUT_PROJECT_CONFIG CBM_SEMANTIC_INPUT_PREFIX "project-extension-config-v1"
int cbm_pipeline_build_semantic_manifest(const cbm_pipeline_t *p, const char *project,
                                         const char *repo_path, const cbm_file_info_t *files,
                                         int file_count, char **excluded_dirs, int excluded_count,
                                         const cbm_git_context_t *git_ctx,
                                         const cbm_userconfig_t *userconfig, cbm_file_hash_t **out,
                                         int *out_count);
void cbm_pipeline_free_semantic_manifest(cbm_file_hash_t *manifest, int count);
bool cbm_pipeline_semantic_manifests_equal(const cbm_file_hash_t *left, int left_count,
                                           const cbm_file_hash_t *right, int right_count);
/* Re-run discovery and hash its exact semantic inputs. Used at the publication
 * boundary so late additions/deletions cannot escape the discovered file list. */
int cbm_pipeline_build_fresh_semantic_manifest(cbm_pipeline_t *p, const char *project,
                                               cbm_file_hash_t **out, int *out_count);

/* Compatibility contract persisted in coverage metadata. Increment when a
 * graph/manifest semantic change makes prior exact-input indexes unsafe.
 *  29: the C / C++ / C# / Rust symbol and call-graph core. Indexes of earlier
 *      versions hold nodes, edges and tables this build neither writes nor
 *      reads, so they rebuild once on upgrade.
 * The unresolved-call coverage threshold remains independent. */
enum { CBM_SEMANTIC_INDEX_VERSION = 29 };

typedef struct {
    cbm_gbuf_t *gbuf;
    const char *final_db_path;
    const char *project;
    atomic_int *cancelled;
    const cbm_file_hash_t *manifest;
    int manifest_count;
    const cbm_coverage_row_t *coverage;
    int coverage_count;
    cbm_coverage_meta_t coverage_meta;
    /* Per-file LSP surfaces for the generation being published (may be NULL:
     * cross-LSP disabled, or a caller that has none). Written into the
     * staging store alongside the manifest so surface data and graph always
     * belong to the same generation. */
    const cbm_lsp_surface_row_t *surface_rows;
    int surface_row_count;
    /* True when the caller already wrote this generation's surface rows
     * into the staging store (delta patch); publish then skips the
     * wholesale delete+rewrite. */
    bool surfaces_in_place;
} cbm_pipeline_generation_t;

/* Serialize and fully populate a sibling staging database, then atomically
 * replace final_db_path. The old generation is untouched on every failure or
 * cancellation observed before the rename commit point. */
int cbm_pipeline_publish_generation(const cbm_pipeline_generation_t *generation);
/* Final leg shared by the dump-built and delta-patched publication paths:
 * sidecar removal, previous-generation quarantine, atomic rename. The stage
 * must be complete and sealed with its store handle closed. Discards the
 * stage on every failure. Does NOT free stage_path. */
int cbm_pipeline_finalize_staged_generation(char *stage_path, const char *final_db_path,
                                            atomic_int *cancelled, bool destination_known_healthy);
/* Metadata writes + FTS policy + integrity + seal + finalize for an
 * already-materialized staging DB. Takes ownership of stage_path. The dump
 * path passes fts_wholesale=true; the delta path passes false (its patch
 * wrote row-level FTS inserts). generation->gbuf is not read here. */
int cbm_pipeline_publish_staged(char *stage_path, const cbm_pipeline_generation_t *generation,
                                bool fts_wholesale, bool destination_known_healthy);

/* mkstemp-minted staging sibling of final_path (exported for the delta
 * executor; the dump path uses it internally). malloc'd, caller frees. */
char *cbm_pipeline_create_staging_path(const char *final_path);

/* Stage ownership (#1839). Every stage minted by cbm_pipeline_create_staging_path
 * is owned through an exclusive kernel lock on the sidecar "<stage>.lock" for
 * as long as the stage exists; the lock -- and the sidecar -- go away when the
 * stage is discarded or renamed into place, and the kernel drops the lock
 * when the writer dies. Hold/drop are the same primitive, exposed so a test
 * can stand in for a live writer. hold returns a descriptor >= 0, or -1 when
 * another holder is live or the sidecar cannot be created. drop releases the
 * lock and unlinks the sidecar. */
int cbm_pipeline_stage_lock_hold(const char *stage_path);
void cbm_pipeline_stage_lock_drop(const char *stage_path, int lock_fd);

/* ── Delta-repair staging primitives (pipeline_delta.c) ──────────
 * Closure-route-only subsystem: clone the live generation, patch exactly
 * the repaired node/edge set, publish through the shared finalize leg. */
typedef struct {
    char *source_qn;
    char *target_qn;
    char *type;
    char *props;
} cbm_delta_saved_edge_t;

int cbm_delta_stage_clone(const char *final_db_path, char **out_stage_path);
int cbm_delta_snapshot_inbound(cbm_store_t *store, const char *project, const char *const *paths,
                               int path_count, cbm_delta_saved_edge_t **out, int *out_count);
void cbm_delta_free_snapshot(cbm_delta_saved_edge_t *items, int count);
int cbm_delta_purge(cbm_store_t *store, const char *project, const char *const *paths,
                    int path_count);
/* Pre-seed proxy nodes with their REAL database ids and move the gbuf id
 * watermark above MAX(id); returns that max id, or -1 on failure. */
int64_t cbm_delta_preseed(cbm_store_t *store, const char *project, cbm_gbuf_t *gbuf);
int cbm_delta_patch(cbm_store_t *store, const char *project, cbm_gbuf_t *gbuf, int64_t max_db_id,
                    const cbm_delta_saved_edge_t *snapshot, int snapshot_count);
/* discard helper shared with the delta executor (unlink stage + sidecars). */
void cbm_pipeline_discard_stage(const char *stage_path);
/* Hand the pipeline the per-file LSP-surface rows serialized at the
 * collect_all_defs seam (the only moment the result cache is alive).
 * Takes ownership; dump_and_persist_hashes writes them into the staging
 * store and cbm_pipeline_free releases them. Passing NULL/0 clears. */
void cbm_pipeline_set_lsp_surfaces(cbm_pipeline_t *p, cbm_lsp_surface_row_t *rows, int count);
/* One entry per call, owned by the current file's resolve pass. Candidate
 * strings are borrowed from the graph and copied by coverage capture. */
typedef struct {
    const char *candidate_qn;
    bool calls_emitted;
} CBMCallEvidence;
void cbm_pipeline_record_unresolved_calls(cbm_pipeline_t *p, const char *rel_path,
                                          const CBMFileResult *result,
                                          const CBMCallEvidence *evidence);
void cbm_pipeline_mark_unresolved_capture_failed(cbm_pipeline_t *p);
void cbm_pipeline_get_unresolved_calls(cbm_pipeline_t *p, cbm_coverage_row_t **rows, int *count,
                                       bool *complete);

/* Pipeline accessors for incremental use */
const char *cbm_pipeline_repo_path(const cbm_pipeline_t *p);
/* Borrowed checkout identity captured and validated for this pipeline run. */
const char *cbm_pipeline_indexed_checkout_sha(const cbm_pipeline_t *p);
atomic_int *cbm_pipeline_cancelled_ptr(cbm_pipeline_t *p);
/* Record committed graph size (#334 gate axis) from the incremental path,
 * which cannot see the opaque cbm_pipeline struct. Call before the dump. */
void cbm_pipeline_set_committed_counts(cbm_pipeline_t *p, int nodes, int edges);

/* Test seam: invoked after a complete staging DB is sealed and immediately
 * before the cancellation check + atomic replace. Not part of the public API. */
void cbm_pipeline_set_before_publish_hook_for_tests(
    cbm_pipeline_t *p, void (*hook)(cbm_pipeline_t *, const char *, void *), void *ctx);
/* Test seam: invoked with the complete graph buffer just before the full
 * route dumps it (the dump releases the buffer's indexes). */
void cbm_pipeline_set_before_dump_hook_for_tests(cbm_pipeline_t *p,
                                                 void (*hook)(const cbm_gbuf_t *, void *),
                                                 void *ctx);
void cbm_pipeline_set_rename_hook_for_tests(cbm_pipeline_t *p,
                                            int (*hook)(const char *, const char *, void *),
                                            void *ctx);

/* Extraction back-pressure observability (pass_parallel.c): nap-cycle counter
 * for the over-budget collect+nap gate. Test hook — asserts the gate stops
 * re-paying the nap tax once a full cycle failed to reclaim under budget
 * (futile: the resident floor, not transients, holds the memory). */
long cbm_pp_bp_nap_cycles(void);
void cbm_pp_bp_nap_cycles_reset(void);

/* Number of resolved-call rows handed to the parallel resolver's linear LSP
 * fallback since the last reset. Test observability for occurrence-index
 * coverage; deterministic and independent of wall-clock timing. */
uint64_t cbm_pp_lsp_linear_fallback_rows(void);
void cbm_pp_lsp_linear_fallback_rows_reset(void);
/* Index lookups made by cbm_pipeline_lsp_index_find since the last reset of
 * the counter above (the same reset clears both). */
uint64_t cbm_pp_lsp_index_lookups(void);
/* Rows read by a per-call scan of a file's engine rows since that reset,
 * counted inside the scan itself (lsp_resolve.h), whoever called it. */
uint64_t cbm_pp_lsp_scan_rows(void);

/* One file's engine rows (CBMResolvedCall invocations) by caller, leaf and
 * span, built and searched by the same code on both resolvers
 * (pass_parallel.c). cbm_pipeline_lsp_index_find returns what the matcher
 * cbm_pipeline_find_lsp_resolution_in_graph returns, scanning only where the
 * index may not hold the answer. */
typedef struct {
    uint32_t start;
    uint32_t end;
    uint32_t origin;
    int row; /* position in the file's row array */
} cbm_pipeline_lsp_site_row_t;

typedef struct {
    CBMHashTable *exact;  /* caller|leaf|start:end|origin */
    CBMHashTable *legacy; /* caller|leaf|origin, rows without a span */
    bool exact_complete;
    bool legacy_complete;
    /* Every row with a span, sorted by span, origin and array position: the
     * rows at one occurrence are neighbours, in array order. Only such a row
     * ranks for a call that needs the engine, so that call is answered from
     * these alone. */
    cbm_pipeline_lsp_site_row_t *site_rows;
    int site_count;
    bool site_complete;
} cbm_pipeline_lsp_index_t;

void cbm_pipeline_lsp_index_build(cbm_pipeline_lsp_index_t *idx, const CBMResolvedCallArray *arr,
                                  const cbm_gbuf_t *gbuf, const char *project_name);
const CBMResolvedCall *cbm_pipeline_lsp_index_find(const cbm_pipeline_lsp_index_t *idx,
                                                   const CBMResolvedCallArray *arr,
                                                   const CBMCall *call, const cbm_gbuf_t *gbuf,
                                                   const char *project_name);
void cbm_pipeline_lsp_index_free(cbm_pipeline_lsp_index_t *idx);

#if defined(CBM_CALL_REFERENCE_LOOKUP_TEST_API) && CBM_CALL_REFERENCE_LOOKUP_TEST_API
/* Deterministic test-only operation count for the shared semantic-reference
 * matcher used by both sequential and fused-parallel usage materialization. */
void cbm_pipeline_lsp_reference_lookup_test_reset(void);
uint64_t cbm_pipeline_lsp_reference_lookup_test_rows_examined(void);
#endif

#if defined(CBM_INCREMENTAL_TEST_API) && CBM_INCREMENTAL_TEST_API
typedef enum {
    CBM_INCREMENTAL_ROUTE_NONE = 0,
    CBM_INCREMENTAL_ROUTE_NOOP,
    CBM_INCREMENTAL_ROUTE_FORCED_FULL,
    CBM_INCREMENTAL_ROUTE_LEGACY_PARTIAL,
    CBM_INCREMENTAL_ROUTE_CLOSURE_REPAIR,
} cbm_incremental_route_t;

/* Deterministic one-shot fault injection for the incremental-parallel result
 * cache allocation. Reset explicitly so one test cannot affect another. */
void cbm_pipeline_incremental_test_fail_result_cache_alloc_once(void);
void cbm_pipeline_incremental_test_force_legacy_partial_once(void);
void cbm_pipeline_incremental_test_fail_after_stage_dump_once(void);
void cbm_pipeline_incremental_test_cancel_after_predump_once(void);
void cbm_pipeline_incremental_test_cancel_after_destination_prepare_once(void);
typedef void (*cbm_pipeline_test_hook_fn)(void *userdata);
void cbm_pipeline_incremental_test_before_final_manifest_once(cbm_pipeline_test_hook_fn hook,
                                                              void *userdata);
/* Fires from create_staging_path(), right after the stage's main file is
 * created with O_EXCL. In the current lock-before-visible ordering its sidecar
 * lock is already held at this point, so a test hook installed here can run a
 * concurrent sweep (via another cbm_pipeline_run() against the same
 * final_path) and confirm the just-created stage survives it. Under the OLD
 * create-then-lock ordering this was the unlocked window, so the hook also
 * binds RED if that ordering regresses. */
void cbm_pipeline_incremental_test_after_stage_created_once(cbm_pipeline_test_hook_fn hook,
                                                            void *userdata);
cbm_incremental_route_t cbm_pipeline_incremental_test_last_route(void);
void cbm_pipeline_incremental_test_reset_faults(void);
/* The last closure plan: an accepted plan's re-parse set size, surface-changed
 * files and dependents (decline NULL), or a declined plan's reason (counters
 * -1). All -1 / NULL after a reset and when no plan ran. */
typedef struct {
    int files;
    int surface_changed;
    int dependents;
    const char *decline;
} cbm_incremental_closure_plan_t;
cbm_incremental_closure_plan_t cbm_pipeline_incremental_test_last_closure_plan(void);

/* Shared persistence-hook plumbing. Tests use the incremental facade above so
 * one reset covers route, extraction, and publication faults. */
bool cbm_pipeline_persist_test_take_failure_after_stage_dump(void);
bool cbm_pipeline_persist_test_take_cancel_after_predump(void);
bool cbm_pipeline_persist_test_take_cancel_after_destination_prepare(void);
void cbm_pipeline_persist_test_run_before_final_manifest(void);
void cbm_pipeline_persist_test_run_after_stage_created(void);
void cbm_pipeline_persist_test_reset_faults(void);
#endif

#endif /* CBM_PIPELINE_INTERNAL_H */
