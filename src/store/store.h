/*
 * store.h — Opaque SQLite graph store for code knowledge graphs.
 *
 * All functions are prefixed cbm_store_*. The store handle is opaque —
 * callers never touch SQLite internals directly.
 *
 * Thread safety: a single store handle must not be used concurrently.
 * Use one store per thread or external synchronization.
 */
#ifndef CBM_STORE_H
#define CBM_STORE_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* ── Opaque handle ──────────────────────────────────────────────── */

typedef struct cbm_store cbm_store_t;

/* ── Result codes ───────────────────────────────────────────────── */

#define CBM_STORE_OK 0
#define CBM_STORE_ERR (-1)
#define CBM_STORE_NOT_FOUND (-2)
/* Persisted index format. A bump routes every existing index through one full
 * rebuild (pipeline.c, format_change_reindex).
 *   1-7  the upstream formats.
 *   8    C-family/C#/Rust core: no tables or edge columns of the removed
 *        features (vectors, summaries, observed calls, url_path_gen).
 *   9    without C and C++, which src/refs answers for: a rebuild is much
 *        faster than taking their files out one by one. */
#define CBM_INDEX_FORMAT_VERSION 9
#define CBM_STORE_CANCELLED (-3)
#define CBM_STORE_SCAN_LIMIT (-4)

#define CBM_STORE_FILE_OUTLINE_MAX_LIMIT 200
#define CBM_STORE_FILE_OUTLINE_MAX_LABELS 16
#define CBM_STORE_FILE_OUTLINE_MAX_TEXT_BYTES (256U * 1024U)

/* ── Data structures ────────────────────────────────────────────── */

typedef struct {
    int64_t id;
    const char *project;
    const char *label;          /* Function, Class, Method, Module, File, ... */
    const char *name;           /* short name */
    const char *qualified_name; /* full dotted path */
    const char *file_path;      /* relative file path */
    int start_line;
    int end_line;
    const char *properties_json; /* JSON string, NULL → "{}" */
} cbm_node_t;

/* Compact declaration row returned by the bounded file-outline query. */
typedef struct {
    const char *name;
    const char *label;
    const char *qualified_name;
    int start_line;
    int end_line;
} cbm_file_outline_row_t;

/* Optional cancellation callback for bounded store queries. */
typedef bool (*cbm_store_cancel_fn)(void *context);

typedef struct {
    int64_t id;
    const char *project;
    int64_t source_id;
    int64_t target_id;
    const char *type;            /* CALLS, USAGE, IMPORTS, ... */
    const char *properties_json; /* JSON string, NULL → "{}" */
} cbm_edge_t;

typedef struct {
    const char *name;
    const char *indexed_at; /* ISO 8601 */
    const char *root_path;
} cbm_project_t;

typedef struct {
    const char *project;
    const char *rel_path;
    const char *sha256;
    int64_t mtime_ns;
    int64_t size;
} cbm_file_hash_t;

/* One file's persisted LSP surface: the serialized cross-file definition set
 * (exactly what pass_lsp_cross registration consumes) plus the metadata the
 * closure-repair incremental route needs to decide and bound its work. The
 * store treats defs_json/ref_bloom as opaque; the codec lives with
 * pass_lsp_cross, which is the only writer and reader of their contents. */
typedef struct {
    const char *project;
    const char *rel_path;
    const char *surface_sha; /* sha256 hex of defs_json (the early-cutoff key) */
    const char *defs_json;   /* canonical JSON array of the file's LSP defs */
    const void *ref_bloom;   /* referenced-identifier bloom blob (may be NULL) */
    int ref_bloom_len;
    const char *config_ctx; /* governing-config context hash ("" = none) */
    /* The repository files the file's C-family #include lookup read
     * (CBMFileResult.included_files): sorted, one per line, "" = none. Not part
     * of the surface: an incremental run re-extracts the file when one of
     * them changes. */
    const char *included_files;
} cbm_lsp_surface_row_t;

/* Find nodes whose qualified_name ends with the given suffix (dot-boundary). */
int cbm_store_find_nodes_by_qn_suffix(cbm_store_t *s, const char *project, const char *suffix,
                                      cbm_node_t **out, int *count);

/* Find callables whose signature-qualified QN (#2061) has `base` as its base
 * QN (exact), or a base ending with "." + `base` (suffix_match). QNs without
 * a callable identity suffix never match: this is the tier that lets a bare
 * QN name every overload. */
int cbm_store_find_nodes_by_qn_base(cbm_store_t *s, const char *project, const char *base,
                                    bool suffix_match, cbm_node_t **out, int *count);

/* Get CALLS degree of a node (inbound and outbound). */
void cbm_store_node_degree(cbm_store_t *s, int64_t node_id, int *in_deg, int *out_deg);

/* Persisted index-format identity. Bump when a change alters the QN scheme
 * or node identity of an already-written graph, so an old DB is routed
 * through the full-reindex path instead of producing a mixed graph.
 * 1 = File QNs keep the file extension (#769). */
int cbm_store_get_format_version(cbm_store_t *s, int *out);
int cbm_store_set_format_version(cbm_store_t *s, int version);

/* Get caller/callee names for a node (CALLS edges).
 * Returns 0 on success. Caller must free each out_callers[i]/out_callees[i]
 * and the arrays themselves. */
int cbm_store_node_neighbor_names(cbm_store_t *s, int64_t node_id, int limit, char ***out_callers,
                                  int *caller_count, char ***out_callees, int *callee_count);

/* Upsert file hashes in batch. */
int cbm_store_upsert_file_hash_batch(cbm_store_t *s, const cbm_file_hash_t *hashes, int count);

/* ── LSP surface rows (closure-repair incremental) ───────────────
 * Upsert/get/delete are whole-row, keyed (project, rel_path). get returns
 * heap rows released with cbm_store_free_lsp_surfaces. A project with no
 * rows returns OK with *count == 0 — callers treat that as "no surface
 * data" and route to a full rebuild, which is also the upgrade path for
 * databases written before this table existed. */
int cbm_store_upsert_lsp_surface_batch(cbm_store_t *s, const cbm_lsp_surface_row_t *rows,
                                       int count);
int cbm_store_get_lsp_surfaces(cbm_store_t *s, const char *project, cbm_lsp_surface_row_t **out,
                               int *count);
int cbm_store_delete_lsp_surfaces(cbm_store_t *s, const char *project);
void cbm_store_free_lsp_surfaces(cbm_lsp_surface_row_t *rows, int count);

/* Reverse-dependency lookup for closure-repair routing: the DISTINCT
 * file_paths of nodes with at least one edge INTO a node of any file in
 * target_files, excluding the target files themselves. This is "who consumed
 * these files' definitions" as recorded by the previous generation — served
 * by idx_edges_target + idx_nodes_file, so cost tracks the result size, not
 * the graph size. out gets a malloc'd array of malloc'd strings; free with
 * cbm_store_free_dependent_files. */
int cbm_store_get_dependent_files(cbm_store_t *s, const char *project,
                                  const char *const *target_files, int target_count, char ***out,
                                  int *out_count);
void cbm_store_free_dependent_files(char **files, int count);

/* Variant partners for closure-repair routing: the files that write another
 * variant of a definition written in any of `files` (one node for a
 * definition's platform files, header declaration and source definition, Go
 * build-tagged files; a DEFINES edge from each file's File node). Excludes
 * `files` themselves; served by idx_nodes_file + the edge source/target
 * indexes. Free with cbm_store_free_dependent_files. */
int cbm_store_get_variant_partner_files(cbm_store_t *s, const char *project,
                                        const char *const *files, int count, char ***out,
                                        int *out_count);

/* Copy a transactionally-consistent snapshot, including committed WAL frames,
 * from an existing DB into a same-directory staging path. */
int cbm_store_backup_path(const char *source_path, const char *staging_path);

/* Seal a staging DB into one self-contained main file before atomic publish.
 * The store must have no concurrent users. */
int cbm_store_prepare_for_publish(cbm_store_t *s);

/* Checkpoint and detach sidecars from an existing destination immediately
 * before replacement. Fails closed while another process prevents sealing. */
int cbm_store_prepare_path_for_replace(const char *path);

/* ── Search ─────────────────────────────────────────────────────── */

typedef struct {
    const char *project;
    const char *label;        /* NULL = any label */
    const char *name_pattern; /* regex on name, NULL = any */
    const char *qn_pattern;   /* regex on qualified_name, NULL = any */
    const char *file_pattern; /* glob on file_path, NULL = any */
    const char *relationship; /* edge type filter, NULL = any */
    int min_degree;           /* -1 = no filter (default), 0+ = minimum */
    int max_degree;           /* -1 = no filter (default), 0+ = maximum */
    int limit;                /* 0 = default (10) */
    int offset;
    bool exclude_entry_points;
    const char *sort_by; /* "relevance" / "name" / "degree", NULL = relevance */
    bool case_sensitive;
    const char **exclude_labels; /* NULL-terminated array, or NULL */
    /* Opt-in ordering for callers that show only a handful of rows (#3062):
     * rank callables and type-like definitions first, other labels last. Use
     * (name, id) within each tier, even without other filters. Off by default:
     * plain name order. */
    bool prefer_definitions;
} cbm_search_params_t;

typedef struct {
    cbm_node_t node;
    int in_degree;
    int out_degree;
    /* connected_names: allocated array of strings, count in connected_count */
    const char **connected_names;
    int connected_count;
} cbm_search_result_t;

typedef struct {
    cbm_search_result_t *results;
    int count;
    int total; /* total before pagination */
} cbm_search_output_t;

/* ── Traversal ──────────────────────────────────────────────────── */

typedef struct {
    cbm_node_t node;
    int hop; /* BFS depth from root */
} cbm_node_hop_t;

typedef struct {
    const char *from_name;
    const char *to_name;
    const char *type;
    double confidence;
    int64_t source_id; /* edge endpoints — let callers match an edge to a hop node */
    int64_t target_id;
    const char *properties_json; /* raw edge properties (carries CALLS arg expressions) */
} cbm_edge_info_t;

typedef struct {
    cbm_node_t root;
    cbm_node_hop_t *visited;
    int visited_count;
    cbm_edge_info_t *edges;
    int edge_count;
    /* True when the walk hit the max_results ceiling; counts are lower bounds. */
    bool truncated;
    bool edges_truncated; /* optional edge-data ceiling reached; node counts stay exact */
} cbm_traverse_result_t;

/* ── Lifecycle ──────────────────────────────────────────────────── */

/* Open an in-memory database (for testing). */
cbm_store_t *cbm_store_open_memory(void);

/* Open a file-backed database at the given path. Creates if needed. */
cbm_store_t *cbm_store_open_path(const char *db_path);

/* Open an existing file-backed database read-write without CREATE. Intended
 * for coordinated mutations where a missing/typo path must never materialize
 * a ghost database. Returns NULL when the file does not exist. */
cbm_store_t *cbm_store_open_path_existing(const char *db_path);

/* Open an existing file-backed database for querying only. Opened READ-ONLY
 * (no SQLITE_OPEN_CREATE, no write pragmas) so queries never mutate the DB and
 * work on a read-only file / filesystem. Returns NULL if the file does not
 * exist — never creates a new .db file. */
cbm_store_t *cbm_store_open_path_query(const char *db_path);

#ifdef CBM_ENABLE_TEST_SEAMS
/* Every following query open calls `hook(ctx)` inside its first-access
 * section (after the first read, the process-wide lock still held) until the
 * hook is cleared with NULL. Test builds only. */
void cbm_store_query_first_access_hook_for_testing(void (*hook)(void *ctx), void *ctx);
#endif

/* Validate and seal an existing DB for atomic replacement without creating or
 * migrating its schema. Returns OK when sealed, NOT_FOUND when the bytes are
 * definitely corrupt/incompatible and should be quarantined, or ERR when the
 * file is busy/unavailable and must be left in place. */
int cbm_store_seal_existing_path_for_replace(const char *db_path);

/* On-disk path of a file-backed store, or NULL for an in-memory (:memory:)
 * store. The returned pointer is owned by the store. */
const char *cbm_store_db_path(const cbm_store_t *s);

/* Check database integrity. Returns true if the DB passes basic sanity checks
 * (projects table has correct types, no corruption indicators).
 * Returns false if corruption is detected — caller should delete and re-index. */
bool cbm_store_check_integrity(cbm_store_t *s);
/* Outcome of a quarantine-grade integrity check. Used to decide whether a DB
 * that failed the cheap open-time check should be quarantined (renamed to
 * .corrupt and rebuilt) or left alone. See cbm_store_check_integrity_verdict. */
typedef enum {
    CBM_INTEGRITY_OK = 0,        /* DB is healthy */
    CBM_INTEGRITY_CORRUPT = 1,   /* DB is structurally damaged — safe to quarantine */
    CBM_INTEGRITY_TRANSIENT = 2, /* SQL/busy/IO error — NOT corruption, do NOT quarantine */
} cbm_integrity_verdict_t;

/* Full integrity verdict for the quarantine decision path.
 *
 * The plain cbm_store_check_integrity() returns a single bool and cannot
 * distinguish "the projects table has 99 rows" (real corruption) from
 * "sqlite3_prepare_v2 returned SQLITE_BUSY because another instance held the
 * writer lock" (a transient lock contention, #1206). Quarantining on the latter
 * is what makes concurrent MCP instances destroy each other's healthy DBs.
 *
 * This function runs the shallow check, then PRAGMA quick_check, and classifies
 * the failure mode so the caller can quarantine ONLY on confirmed corruption.
 * O(db size); use only on the recovery/quarantine path, not hot opens. */
cbm_integrity_verdict_t cbm_store_check_integrity_verdict(cbm_store_t *s);

/* Open database for a named project in the default cache dir. */
cbm_store_t *cbm_store_open(const char *project);

/* Close the store and free all resources. NULL-safe. */
void cbm_store_close(cbm_store_t *s);

/* Get the underlying sqlite3 handle (for testing only). */
struct sqlite3 *cbm_store_get_db(cbm_store_t *s);

/* Get the last error message (static string, valid until next call). */
const char *cbm_store_error(cbm_store_t *s);

/* ── Transaction ────────────────────────────────────────────────── */

/* Begin a transaction. Returns CBM_STORE_OK on success. */
int cbm_store_begin(cbm_store_t *s);

/* Commit the current transaction. */
int cbm_store_commit(cbm_store_t *s);

/* Rollback the current transaction. */
int cbm_store_rollback(cbm_store_t *s);

/* Read batch: run the reads that follow in one deferred read transaction,
 * renewed every 100 ms so a writer is never held back longer, instead of one
 * lock round trip per statement. Begin returns false (and does nothing) when
 * a transaction is already open. For read-only work only; end it before any
 * write, transaction or read scope on the same store. Close ends it. */
bool cbm_store_read_batch_begin(cbm_store_t *s);
void cbm_store_read_batch_end(cbm_store_t *s);
/* Test seam: make an open read batch due for renewal at its next statement. */
void cbm_store_read_batch_expire_for_test(cbm_store_t *s);

/* ── WAL / Checkpoint ───────────────────────────────────────────── */

/* Force WAL checkpoint + PRAGMA optimize. */
int cbm_store_checkpoint(cbm_store_t *s);

/* Advance the pagination-cursor generation atomically. Seeds a genuinely
 * legacy database with a fresh per-file uid, preserves that uid thereafter,
 * and increments its canonical uint64 mutation counter. Safe inside an
 * existing transaction (implemented with a nested savepoint); malformed or
 * partial metadata fails closed without committing a partial advance. */
int cbm_store_generation_advance(cbm_store_t *s);

/* Opaque store generation for pagination-cursor staleness detection:
 * "u<16-lower-hex-db_uid>g<canonical-uint64-mutation_gen>". Returns "legacy"
 * only when store_meta is genuinely absent; malformed or missing metadata is
 * an error. */
int cbm_store_generation(cbm_store_t *s, char *buf, size_t bufsz);

/* Seal a fully-written staging database before atomic publication.
 * Raises synchronous to FULL, requires an exclusive TRUNCATE checkpoint to
 * complete, then leaves the database in verified DELETE journal mode so the
 * main file is self-contained (no required -wal/-shm sidecars). This is a
 * fail-closed operation: SQLITE_BUSY and an unconfirmed mode transition are
 * errors. The caller must own the staging database exclusively. */
int cbm_store_seal_for_atomic_publish(cbm_store_t *s);

/* Resolve the mmap_size pragma value applied to on-disk stores from the
 * CBM_SQLITE_MMAP_SIZE environment variable. Defaults to 67108864 (64 MB)
 * when the variable is unset, malformed, or partially numeric. Negative
 * values clamp to 0 (which disables mmap and reverts to file reads).
 * Exposed for testability. */
int64_t cbm_store_resolve_mmap_size(void);

/* ── Project CRUD ───────────────────────────────────────────────── */

int cbm_store_upsert_project(cbm_store_t *s, const char *name, const char *root_path);
int cbm_store_get_project(cbm_store_t *s, const char *name, cbm_project_t *out);
int cbm_store_list_projects(cbm_store_t *s, cbm_project_t **out, int *count);

/* ── Node CRUD ──────────────────────────────────────────────────── */

/* Upsert a single node. Returns node ID (>0) or CBM_STORE_ERR. */
int64_t cbm_store_upsert_node(cbm_store_t *s, const cbm_node_t *n);

/* Find node by primary key. Returns CBM_STORE_OK or CBM_STORE_NOT_FOUND. */
int cbm_store_find_node_by_id(cbm_store_t *s, int64_t id, cbm_node_t *out);

/* Find node by project + qualified_name. */
int cbm_store_find_node_by_qn(cbm_store_t *s, const char *project, const char *qn, cbm_node_t *out);

/* Find nodes by name (exact match). Returns allocated array, caller frees. */
int cbm_store_find_nodes_by_name(cbm_store_t *s, const char *project, const char *name,
                                 cbm_node_t **out, int *count);

/* Find nodes by label. */
int cbm_store_find_nodes_by_label(cbm_store_t *s, const char *project, const char *label,
                                  cbm_node_t **out, int *count);

/* Find nodes by file path. */
int cbm_store_find_nodes_by_file(cbm_store_t *s, const char *project, const char *file_path,
                                 cbm_node_t **out, int *count);

/* Return a stable, paginated outline for one exact repository-relative file.
 * File/folder/container nodes are excluded. labels may be NULL when
 * label_count is zero; otherwise labels are exact-match filters. The query is
 * capped by CBM_STORE_FILE_OUTLINE_MAX_LIMIT and a fixed aggregate text-byte
 * budget, and fails without partial rows when cancelled or over budget.
 * total is the exact filtered count before pagination. */
int cbm_store_get_file_outline(cbm_store_t *s, const char *project, const char *file_path,
                               const char *const *labels, int label_count, int limit, int offset,
                               cbm_store_cancel_fn cancel, void *cancel_context,
                               cbm_file_outline_row_t **out, int *count, int *total);
void cbm_store_free_file_outline(cbm_file_outline_row_t *rows, int count);

/* Count nodes in project. Returns count or CBM_STORE_ERR. */
int cbm_store_count_nodes(cbm_store_t *s, const char *project);

/* ── Edge CRUD ──────────────────────────────────────────────────── */

/* Insert or update edge. Returns edge ID (>0) or CBM_STORE_ERR. */
int64_t cbm_store_insert_edge(cbm_store_t *s, const cbm_edge_t *e);

/* Find edges by source + type. */
int cbm_store_find_edges_by_source_type(cbm_store_t *s, int64_t source_id, const char *type,
                                        cbm_edge_t **out, int *count);

/* Find edges by target + type. */
int cbm_store_find_edges_by_target_type(cbm_store_t *s, int64_t target_id, const char *type,
                                        cbm_edge_t **out, int *count);

/* Find all edges of a type in project. */
int cbm_store_find_edges_by_type(cbm_store_t *s, const char *project, const char *type,
                                 cbm_edge_t **out, int *count);

/* Count all edges in project. */
int cbm_store_count_edges(cbm_store_t *s, const char *project);

/* Count edges of given type. */
int cbm_store_count_edges_by_type(cbm_store_t *s, const char *project, const char *type);

/* ── File hash CRUD ─────────────────────────────────────────────── */

int cbm_store_upsert_file_hash(cbm_store_t *s, const char *project, const char *rel_path,
                               const char *sha256, int64_t mtime_ns, int64_t size);

int cbm_store_get_file_hashes(cbm_store_t *s, const char *project, cbm_file_hash_t **out,
                              int *count);

/* Fetch one exact file-hash record. The returned strings are heap-owned and
 * must be released with cbm_store_clear_file_hash(). */
int cbm_store_get_file_hash(cbm_store_t *s, const char *project, const char *rel_path,
                            cbm_file_hash_t *out);

/* Free heap-owned fields in one exact file-hash record and zero it. */
void cbm_store_clear_file_hash(cbm_file_hash_t *hash);

int cbm_store_delete_file_hashes(cbm_store_t *s, const char *project);

/* ── Index coverage (#963) ──────────────────────────────────────── */

/* One best-effort coverage row: a file the indexer could not fully cover.
 * kind "parse_partial" = indexed but the parse tree had ERROR/MISSING regions
 * (detail = 1-based line ranges "12-40,88-90"); skip kinds "read"/"extract"/
 * "oversized" = not indexed at all (detail = reason). "unresolved_calls" is
 * indexed source whose invocation targets were not resolved (detail = JSON
 * array of caller, leaf, source byte span, and reason). Stored in the separate
 * index_coverage table — coverage is metadata ABOUT the graph, never mixed
 * into the graph itself. */
typedef struct {
    const char *rel_path;
    const char *kind;
    const char *detail;
} cbm_coverage_row_t;

/* Older generations lack precise caller attribution and resolver candidates,
 * so their exact trace totals cannot be trusted until the project is reindexed. */
enum { CBM_UNRESOLVED_CALL_COVERAGE_VERSION = 5 };

/* Metadata describing how completely one index run recorded the best-effort
 * coverage signal. `recording_status` is "complete", "truncated", or
 * "unavailable"; it is deliberately separate from hash_records_complete.
 * unresolved_calls_complete describes only unresolved invocation capture;
 * false keeps CALLS totals conservative without voiding other coverage.
 * Strings returned by cbm_store_coverage_meta_get are heap-owned. */
typedef struct {
    const char *project;
    const char *generation;
    const char *index_mode;
    const char *recorded_at;
    const char *recording_status;
    int ignored_files_stored;
    int ignored_files_total;
    int coverage_version;
    bool hash_records_complete;
    bool unresolved_calls_complete;
    /* Git checkout identity frozen at the successful staged-generation
     * boundary (BT-240), stored in the index_checkout table. NULL/"" when the
     * run had no git context (non-git repo) or the DB predates that table.
     * Owned by the row: meta_get allocates it, meta_clear frees it. */
    const char *indexed_checkout_sha;
} cbm_coverage_meta_t;

/* Replace the project's coverage rows in one transaction, then prune rows for
 * files absent from file_hashes (deleted from the repo). Call AFTER hashes
 * were persisted for the run. */
int cbm_store_coverage_replace(cbm_store_t *s, const char *project, const cbm_coverage_row_t *rows,
                               int count);

/* Replace coverage rows and their run metadata atomically. Passing NULL meta
 * clears any older metadata so it cannot be mistaken for the new row set. */
int cbm_store_coverage_replace_ex(cbm_store_t *s, const char *project,
                                  const cbm_coverage_row_t *rows, int count,
                                  const cbm_coverage_meta_t *meta);

/* Fetch all coverage rows (ordered by rel_path). Caller frees via
 * cbm_store_free_coverage. */
int cbm_store_coverage_get(cbm_store_t *s, const char *project, cbm_coverage_row_t **out,
                           int *count);

/* Fetch coverage rows for one path. Exact rows are returned together with any
 * not_indexed_dir ancestor that covers the path. */
int cbm_store_coverage_get_path(cbm_store_t *s, const char *project, const char *rel_path,
                                cbm_coverage_row_t **out, int *count);

/* Fetch coverage rows at/below a directory scope, plus a not_indexed_dir
 * ancestor that covers the scope. Prefix matching is segment-boundary safe. */
int cbm_store_coverage_get_scope(cbm_store_t *s, const char *project, const char *scope,
                                 cbm_coverage_row_t **out, int *count);
/* Fetch bounded unresolved invocation diagnostics for one exact caller file. */
int cbm_store_coverage_get_unresolved_path(cbm_store_t *s, const char *project,
                                           const char *rel_path, cbm_coverage_row_t **out,
                                           int *count);
/* Indexed candidate existence; truncated/malformed evidence also returns true
 * because omitted candidates cannot prove an exact inbound total. */
int cbm_store_coverage_has_unresolved_candidate(cbm_store_t *s, const char *project,
                                                const char *candidate, bool *out);

/* Fetch/free the metadata paired with the current coverage row set. */
int cbm_store_coverage_meta_get(cbm_store_t *s, const char *project, cbm_coverage_meta_t *out);

void cbm_store_coverage_meta_clear(cbm_coverage_meta_t *meta);

void cbm_store_free_coverage(cbm_coverage_row_t *rows, int count);

/* ── Search ─────────────────────────────────────────────────────── */

int cbm_store_search(cbm_store_t *s, const cbm_search_params_t *params, cbm_search_output_t *out);

/* Free a search output's allocated memory. */
void cbm_store_search_free(cbm_search_output_t *out);

/* ── Traversal ──────────────────────────────────────────────────── */

int cbm_store_bfs(cbm_store_t *s, int64_t start_id, const char *direction, const char **edge_types,
                  int edge_type_count, int max_depth, int max_results, cbm_traverse_result_t *out);

/* BFS with an explicit edge-data budget. max_edges=0 skips the secondary
 * all-pairs edge lookup; max_edges>0 collects at most that many edges and
 * raises out->edges_truncated on saturation. Node traversal is unchanged.
 * This is intended for lean callers that need nodes but not edge properties. */
int cbm_store_bfs_with_edge_limit(cbm_store_t *s, int64_t start_id, const char *direction,
                                  const char **edge_types, int edge_type_count, int max_depth,
                                  int max_results, int max_edges, cbm_traverse_result_t *out);

/* Free a traverse result's allocated memory. */
void cbm_store_traverse_free(cbm_traverse_result_t *out);

/* ── Impact analysis ────────────────────────────────────────────── */

typedef enum {
    CBM_RISK_CRITICAL = 0,
    CBM_RISK_HIGH = 1,
    CBM_RISK_MEDIUM = 2,
    CBM_RISK_LOW = 3,
} cbm_risk_level_t;

/* Map BFS hop depth to risk level. */
cbm_risk_level_t cbm_hop_to_risk(int hop);

/* String representation of risk level. */
const char *cbm_risk_label(cbm_risk_level_t level);

/* ── Search helpers (exposed for testing) ───────────────────────── */

/* Convert a glob pattern to SQL LIKE pattern. Caller must free result. */
char *cbm_glob_to_like(const char *pattern);

/* Extract literal substrings (>= 3 chars) from a regex pattern for LIKE pre-filtering.
 * Bails on alternation (|). Returns count of hints written to out[].
 * Each out[i] is malloc'd — caller must free each string. */
int cbm_extract_like_hints(const char *pattern, char **out, int max_out);

/* Literal prefix every match of an anchored POSIX ERE must begin with: the
 * plain printable-ASCII run after a leading '^', minus its last character when
 * a quantifier or escape follows it. Returns its length (written NUL-terminated
 * to out); 0 when the pattern is not anchored, contains '|', or starts with an
 * operator. Case is kept as written. */
int cbm_regex_anchored_prefix(const char *pattern, char *out, int out_sz);

/* ── Memory management helpers ──────────────────────────────────── */

/* Free heap-allocated strings in a stack-allocated node (does NOT free the node itself). */
void cbm_node_free_fields(cbm_node_t *n);

/* Free heap-allocated strings in a stack-allocated project (does NOT free the project itself). */
void cbm_project_free_fields(cbm_project_t *p);

/* Free an array of nodes returned by find_nodes_by_* functions. */
void cbm_store_free_nodes(cbm_node_t *nodes, int count);

/* Free an array of edges returned by find_edges_by_* functions. */
void cbm_store_free_edges(cbm_edge_t *edges, int count);

/* Free an array of projects. */
void cbm_store_free_projects(cbm_project_t *projects, int count);

/* Free an array of file hashes. */
void cbm_store_free_file_hashes(cbm_file_hash_t *hashes, int count);

/* Execute an arbitrary SQL statement (pragmas, FTS5 maintenance, etc).
 * Returns CBM_STORE_OK on success. */
int cbm_store_exec(cbm_store_t *s, const char *sql);

/* Populate nodes_fts from the `nodes` table — the single writer for the BM25
 * index.  Every backfill site routes through it so the column list is decided
 * in exactly ONE place: a hand-written INSERT that names only the identifier
 * columns silently leaves `body` NULL for every node it writes, which looks
 * perfect after a full reindex and de-indexes prose on the warm path.
 *
 *   project == NULL → wholesale rebuild: clears the index, then reindexes
 *                     every node in the database.
 *   project != NULL → incremental: indexes only that project's nodes with
 *                     id > after_id and leaves existing rows untouched.
 *
 * Returns CBM_STORE_OK on success; CBM_STORE_NOT_FOUND when nodes_fts cannot
 * be written at all (FTS5 compiled out — the caller decides whether that is
 * fatal); CBM_STORE_ERR on a genuine write failure. */
int cbm_store_fts_rebuild(cbm_store_t *s, const char *project, int64_t after_id);

#endif /* CBM_STORE_H */
