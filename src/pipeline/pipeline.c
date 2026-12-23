/*
 * pipeline.c — Indexing pipeline orchestrator.
 *
 * Coordinates multi-pass indexing:
 *   1. Discover files
 *   2. Build structure (Project/Folder/Package/File nodes)
 *   3. Bulk load sources (read + LZ4 HC compress)
 *   4. Extract definitions (fused: extract + write nodes + build registry)
 *   5. Resolve imports, calls, usages, semantic edges
 *   6. Dump graph buffer to SQLite
 */
#include "foundation/arena.h" // FIRST: internal/cbm/arena.h shares the CBM_ARENA_H guard and lacks cbm_arena_total

#include "foundation/constants.h"

enum { CBM_DIR_PERMS = 0755, PL_RING = 4, PL_RING_MASK = 3, PL_SEQ_PASSES = 5 };
#include "pipeline/pipeline.h"
#include "pipeline/pipeline_internal.h"
#include "pipeline/lsp_surface.h"
#include "pipeline/lsp_resolve.h"
#include "pipeline/pass_lsp_cross.h"
#include "pipeline/worker_pool.h"
#include "graph_buffer/graph_buffer.h"
#include "git/git_context.h"
#include "store/store.h"
#include "arena.h"
#include "helpers.h" /* cbm_fqn_module_source_lang */
#include "discover/discover.h"
#include "discover/userconfig.h"
#include "foundation/platform.h"
#include "foundation/compat_fs.h"
#include "foundation/log.h"
#include "foundation/str_util.h"
#include "foundation/hash_table.h"
#include "foundation/compat.h"
#include "foundation/compat_thread.h"
#include "foundation/profile.h"
#include "foundation/mem.h"
#include "foundation/mem_core.h"
#include "result_spill.h"
#include "cbm.h"
#include "foundation/secure_random.h"
/* C11 guarantees stdbool.h; keep yyjson's Boolean types aligned with ours. */
#ifndef YYJSON_HAS_STDBOOL_H
#define YYJSON_HAS_STDBOOL_H 1
#endif
#include "yyjson/yyjson.h"
#include "foundation/json_writer.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <time.h>

static inline void *intptr_to_ptr(intptr_t v) {
    void *p;
    memcpy(&p, &v, sizeof(p));
    return p;
}

/* ── Global index lock ─────────────────────────────────────────── */
/* Prevents concurrent pipeline runs on the same DB file.
 * Atomic spinlock: 0 = free, 1 = locked. */
static atomic_int g_pipeline_busy = 0;

#if defined(CBM_INCREMENTAL_TEST_API) && CBM_INCREMENTAL_TEST_API
static atomic_bool g_persist_test_fail_after_stage_dump = false;
static atomic_bool g_persist_test_cancel_after_predump = false;
static atomic_bool g_persist_test_cancel_after_destination_prepare = false;
static cbm_pipeline_test_hook_fn g_persist_test_before_final_manifest = NULL;
static void *g_persist_test_before_final_manifest_userdata = NULL;
static cbm_pipeline_test_hook_fn g_persist_test_after_stage_created = NULL;
static void *g_persist_test_after_stage_created_userdata = NULL;

void cbm_pipeline_incremental_test_fail_after_stage_dump_once(void) {
    atomic_store(&g_persist_test_fail_after_stage_dump, true);
}

void cbm_pipeline_incremental_test_cancel_after_predump_once(void) {
    atomic_store(&g_persist_test_cancel_after_predump, true);
}

void cbm_pipeline_incremental_test_cancel_after_destination_prepare_once(void) {
    atomic_store(&g_persist_test_cancel_after_destination_prepare, true);
}

void cbm_pipeline_incremental_test_before_final_manifest_once(cbm_pipeline_test_hook_fn hook,
                                                              void *userdata) {
    g_persist_test_before_final_manifest = hook;
    g_persist_test_before_final_manifest_userdata = userdata;
}

void cbm_pipeline_persist_test_run_before_final_manifest(void) {
    cbm_pipeline_test_hook_fn hook = g_persist_test_before_final_manifest;
    void *userdata = g_persist_test_before_final_manifest_userdata;
    g_persist_test_before_final_manifest = NULL;
    g_persist_test_before_final_manifest_userdata = NULL;
    if (hook) {
        hook(userdata);
    }
}

void cbm_pipeline_incremental_test_after_stage_created_once(cbm_pipeline_test_hook_fn hook,
                                                            void *userdata) {
    g_persist_test_after_stage_created = hook;
    g_persist_test_after_stage_created_userdata = userdata;
}

/* Fired by create_staging_path() right after the stage's main file is created
 * with O_EXCL -- and, in the current lock-before-visible ordering, after its
 * sidecar lock is already held. A test hook installed here can run a
 * concurrent sweep (another cbm_pipeline_run() against the same final_path) at
 * this instant to prove the just-created stage survives it. Under the OLD
 * create-then-lock ordering this was the unlocked TOCTOU window, so the same
 * hook binds RED if that ordering ever regresses. */
void cbm_pipeline_persist_test_run_after_stage_created(void) {
    cbm_pipeline_test_hook_fn hook = g_persist_test_after_stage_created;
    void *userdata = g_persist_test_after_stage_created_userdata;
    g_persist_test_after_stage_created = NULL;
    g_persist_test_after_stage_created_userdata = NULL;
    if (hook) {
        hook(userdata);
    }
}

bool cbm_pipeline_persist_test_take_failure_after_stage_dump(void) {
    return atomic_exchange(&g_persist_test_fail_after_stage_dump, false);
}

bool cbm_pipeline_persist_test_take_cancel_after_predump(void) {
    return atomic_exchange(&g_persist_test_cancel_after_predump, false);
}

bool cbm_pipeline_persist_test_take_cancel_after_destination_prepare(void) {
    return atomic_exchange(&g_persist_test_cancel_after_destination_prepare, false);
}

void cbm_pipeline_persist_test_reset_faults(void) {
    atomic_store(&g_persist_test_fail_after_stage_dump, false);
    atomic_store(&g_persist_test_cancel_after_predump, false);
    atomic_store(&g_persist_test_cancel_after_destination_prepare, false);
    g_persist_test_before_final_manifest = NULL;
    g_persist_test_before_final_manifest_userdata = NULL;
    g_persist_test_after_stage_created = NULL;
    g_persist_test_after_stage_created_userdata = NULL;
}
#endif

bool cbm_pipeline_try_lock(void) {
    return atomic_exchange(&g_pipeline_busy, 1) == 0;
}

#define LOCK_SPIN_NS 100000000 /* 100ms between lock retries */

void cbm_pipeline_lock(void) {
    while (atomic_exchange(&g_pipeline_busy, 1) != 0) {
        struct timespec ts = {0, LOCK_SPIN_NS};
        cbm_nanosleep(&ts, NULL);
    }
}

void cbm_pipeline_unlock(void) {
    atomic_store(&g_pipeline_busy, 0);
}

/* ── Internal state ──────────────────────────────────────────────── */

struct cbm_pipeline {
    char *repo_path;
    char *db_path;
    char *project_name;
    cbm_git_context_t git_ctx;
    char *branch_qn;
    cbm_index_mode_t requested_mode;
    cbm_index_mode_t mode;
    atomic_int cancelled_storage;
    atomic_int *cancelled;
    bool background;                         /* reserve CPU headroom when no user is waiting */
    const cbm_source_selection_t *selection; /* NULL: the walk of discover.c decides */
    bool without_c_family;                   /* see cbm_pipeline_leave_out_c_family() */

    /* Indexing state (set during run) */
    cbm_gbuf_t *gbuf;
    cbm_registry_t *registry;

    /* Directory subtrees skipped during discovery (rel paths). Captured from
     * cbm_discover_ex so the MCP layer can report excluded subtrees (#411).
     * Owned by the pipeline; freed in cbm_pipeline_free. */
    char **excluded_dirs;
    int excluded_count;

    /* Individual files dropped by ignore rules during discovery (#963
     * "purposely not indexed" — by design, not failures). Stored entries are
     * capped in discovery; ignored_total keeps the uncapped count so
     * truncation stays explicit. Owned by the pipeline. */
    cbm_ignored_file_t *ignored_files;
    int ignored_count;
    int ignored_total;

    /* Per-file indexing failures (skipped files) surfaced via MCP/CLI/logfile
     * (Stage 2 / Track B). A skip is the expected handled outcome of a bad or
     * oversized file — the run still succeeds ("indexed"). Owned by the
     * pipeline; freed in cbm_pipeline_free. */
    cbm_file_error_t *file_errors;
    int file_errors_count;
    int file_errors_cap;

    /* User-defined extension overrides (loaded once per run) */
    cbm_userconfig_t *userconfig;

    /* Committed graph size at dump time (-1 = dump did not run). #334 gate axis. */
    int committed_nodes;
    int committed_edges;

    /* #769: set when a stale-format index was routed through the one-time
     * full rebuild, so the MCP response can surface the migration. */
    bool format_migration;

    /* Recorded by cbm_pipeline_run for the staged run beneath it: whether
     * the destination existed, and whether it was copied into the stage so
     * that an incremental route has a real previous generation to work
     * from. Without a copy the stage is the run's empty placeholder, and
     * probing THAT for integrity is what reported every first index as
     * "invalid_existing_db" (#1864). */
    bool final_existed;
    bool existing_generation;
    /* The copy into the stage is deferred until routing needs it: an
     * unchanged repository is proven current on the live generation
     * (live_db_path, read-only) and never copies, seals or renames a
     * database. backup_succeeded records the copy once it ran; live_noop
     * marks a run that ended on the live proof with nothing staged. */
    bool stage_backup_pending;
    bool backup_succeeded;
    bool live_noop;
    const char *live_db_path; /* borrowed from cbm_pipeline_run */

    /* Per-file LSP surfaces serialized at the collect_all_defs seam (the only
     * moment the result cache is alive), persisted by dump_and_persist_hashes
     * so the closure-repair incremental route can early-cutoff on surface
     * hashes and rehydrate cross registries without re-parsing. Heap rows,
     * released with cbm_store_free_lsp_surfaces in cbm_pipeline_free. NULL
     * when cross-LSP was disabled for the run — the incremental route then
     * finds no rows and correctly falls back to a full rebuild. */
    cbm_lsp_surface_row_t *surface_rows;
    int surface_row_count;

    /* Per-file unresolved invocation diagnostics, published as coverage rows. */
    cbm_coverage_row_t *unresolved_rows;
    int unresolved_count;
    int unresolved_capacity;
    atomic_bool unresolved_capture_failed;
    cbm_mutex_t unresolved_mutex; /* one append per file, after parallel resolution */

    /* Deterministic test-only seam at the final publication boundary. Kept
     * per pipeline so concurrent test/process activity cannot cross-trigger. */
    void (*before_publish_hook)(cbm_pipeline_t *, const char *, void *);
    void *before_publish_hook_ctx;
    /* Test-only: sees the complete graph buffer before the dump releases its indexes. */
    void (*before_dump_hook)(const cbm_gbuf_t *, void *);
    void *before_dump_hook_ctx;
    int (*rename_hook)(const char *, const char *, void *);
    void *rename_hook_ctx;
};

/* ── Global pkgmap (one active pipeline at a time) ─────────────── */

static CBMHashTable *g_pkgmap = NULL;

CBMHashTable *cbm_pipeline_get_pkgmap(void) {
    return g_pkgmap;
}

void cbm_pipeline_set_pkgmap(CBMHashTable *map) {
    g_pkgmap = map;
}

/* ── Global declared-package map (one active pipeline at a time) ── */

static CBMHashTable *g_nsmap = NULL;

CBMHashTable *cbm_pipeline_get_nsmap(void) {
    return g_nsmap;
}

void cbm_pipeline_set_nsmap(CBMHashTable *map) {
    g_nsmap = map;
}

bool cbm_pipeline_had_format_migration(const cbm_pipeline_t *p) {
    return p && p->format_migration;
}

/* ── Timing helper ──────────────────────────────────────────────── */

static double elapsed_ms(struct timespec start) {
    struct timespec now;
    cbm_clock_gettime(CLOCK_MONOTONIC, &now);
    return ((double)(now.tv_sec - start.tv_sec) * CBM_MS_PER_SEC) +
           ((double)(now.tv_nsec - start.tv_nsec) / CBM_US_PER_SEC_F);
}

/* Format int to string for logging. Thread-safe via TLS rotating buffers. */
static const char *itoa_buf(int val) {
    static CBM_TLS char bufs[PL_RING][CBM_SZ_32];
    static CBM_TLS int idx = 0;
    int i = idx;
    idx = (idx + SKIP_ONE) & PL_RING_MASK;
    snprintf(bufs[i], sizeof(bufs[i]), "%d", val);
    return bufs[i];
}

/* Log current + peak RSS at a pipeline phase boundary (memory profiling). */
static void log_phase_mem(const char *phase) {
    enum { PL_BYTES_PER_MB = 1024 * 1024 };
    /* tracked_mb is what the memory core can account for; rss_mb - tracked_mb
     * is the part of the process no class explains yet. */
    /* itoa_buf is a 4-slot ring: two calls per line, never more. */
    char rss_mb[CBM_SZ_32];
    char footprint_mb[CBM_SZ_32];
    char commit_mb[CBM_SZ_32];
    char tracked_mb[CBM_SZ_32];
    char peak_mb[CBM_SZ_32];
    char peak_charged_mb[CBM_SZ_32];
    snprintf(rss_mb, sizeof(rss_mb), "%zu", cbm_mem_rss() / PL_BYTES_PER_MB);
    snprintf(footprint_mb, sizeof(footprint_mb), "%zu", cbm_mem_footprint() / PL_BYTES_PER_MB);
    snprintf(commit_mb, sizeof(commit_mb), "%zu", cbm_mem_allocator_committed() / PL_BYTES_PER_MB);
    snprintf(tracked_mb, sizeof(tracked_mb), "%zu", cbm_mem_tracked_live_bytes() / PL_BYTES_PER_MB);
    snprintf(peak_mb, sizeof(peak_mb), "%zu", cbm_mem_peak_rss() / PL_BYTES_PER_MB);
    (void)cbm_mem_charged(); /* fold this mark into the high-water mark */
    snprintf(peak_charged_mb, sizeof(peak_charged_mb), "%zu",
             cbm_mem_peak_charged() / PL_BYTES_PER_MB);
    cbm_log_info("mem.phase", "phase", phase, "rss_mb", rss_mb, "footprint_mb", footprint_mb,
                 "commit_mb", commit_mb, "tracked_mb", tracked_mb, "peak_mb", peak_mb,
                 "peak_charged_mb", peak_charged_mb);
    cbm_mem_allocator_stats_log(phase);
}

/* ── Lifecycle ──────────────────────────────────────────────────── */

cbm_pipeline_t *cbm_pipeline_new(const char *repo_path, const char *db_path,
                                 cbm_index_mode_t mode) {
    if (!repo_path) {
        return NULL;
    }

    cbm_pipeline_t *p = calloc(CBM_ALLOC_ONE, sizeof(cbm_pipeline_t));
    if (!p) {
        return NULL;
    }

    p->repo_path = strdup(repo_path);
    p->db_path = db_path ? strdup(db_path) : NULL;
    p->project_name = cbm_project_name_from_path(repo_path);
    /* The Git context is resolved once, when the run starts
     * (pipeline_refresh_git_context): a context resolved here was always
     * replaced before any use, at the cost of seven git subprocesses per
     * index call. Until then the branch QN names the working tree. */
    p->branch_qn = cbm_git_context_branch_qn(p->project_name, &p->git_ctx);
    p->requested_mode = mode;
    p->mode = mode;
    p->committed_nodes = -1;
    p->committed_edges = -1;
    atomic_init(&p->cancelled_storage, 0);
    atomic_init(&p->unresolved_capture_failed, false);
    cbm_mutex_init(&p->unresolved_mutex);
    p->cancelled = &p->cancelled_storage;

    return p;
}

static int pipeline_refresh_git_context(cbm_pipeline_t *p) {
    cbm_git_context_t fresh = {0};
    if (!p || cbm_git_context_resolve(p->repo_path, &fresh) != 0) {
        cbm_git_context_free(&fresh);
        return CBM_NOT_FOUND;
    }
    char *fresh_branch_qn = cbm_git_context_branch_qn(p->project_name, &fresh);
    if (!fresh_branch_qn) {
        cbm_git_context_free(&fresh);
        return CBM_NOT_FOUND;
    }
    cbm_git_context_free(&p->git_ctx);
    free(p->branch_qn);
    p->git_ctx = fresh;
    p->branch_qn = fresh_branch_qn;
    return 0;
}

void cbm_pipeline_set_background(cbm_pipeline_t *p, bool background) {
    if (p) {
        p->background = background;
    }
}

void cbm_pipeline_set_selection(cbm_pipeline_t *p, const cbm_source_selection_t *selection) {
    if (p) {
        p->selection = selection;
    }
}

void cbm_pipeline_leave_out_c_family(cbm_pipeline_t *p) {
    if (p) {
        p->without_c_family = true;
    }
}

static int compare_texts(const void *left, const void *right) {
    return strcmp(*(char *const *)left, *(char *const *)right);
}

int cbm_pipeline_relpath_is_excluded(const char *rel_path, char *const *excluded_dirs,
                                     int excluded_count) {
    char part[CBM_SZ_4K];
    size_t len = rel_path ? strlen(rel_path) : 0;
    if (!len || len >= sizeof(part) || !excluded_dirs || excluded_count <= 0) {
        return 0;
    }
    memcpy(part, rel_path, len + 1);
    for (char *end = part; end; *end++ = '/') {
        end = strchr(end, '/');
        if (end) {
            *end = '\0';
        }
        const char *key = part;
        if (bsearch(&key, excluded_dirs, (size_t)excluded_count, sizeof(*excluded_dirs),
                    compare_texts)) {
            return 1;
        }
        if (!end) {
            break;
        }
    }
    return 0;
}

static void drop_c_family(cbm_file_info_t *files, int *count) {
    int kept = 0;
    for (int i = 0; i < *count; i++) {
        if (files[i].language == CBM_LANG_C || files[i].language == CBM_LANG_CPP) {
            free(files[i].path);
            free(files[i].rel_path);
        } else {
            files[kept++] = files[i];
        }
    }
    *count = kept;
}

int cbm_pipeline_discover(const cbm_pipeline_t *p, cbm_index_mode_t mode, cbm_file_info_t **out,
                          int *count, char ***excluded, int *excluded_count,
                          cbm_ignored_file_t **ignored, int *ignored_count, int *ignored_total) {
    cbm_discover_opts_t opts = {.mode = mode};
    int rc = p->selection
                 ? cbm_discover_selected(p->repo_path, p->selection, mode, out, count, excluded,
                                         excluded_count, ignored, ignored_count, ignored_total)
                 : cbm_discover_ex2(p->repo_path, &opts, out, count, excluded, excluded_count,
                                    ignored, ignored_count, ignored_total);
    if (rc == 0 && p->without_c_family) {
        drop_c_family(*out, count);
    }
    if (rc == 0 && *excluded_count > 1) {
        qsort(*excluded, (size_t)*excluded_count, sizeof(**excluded), compare_texts);
    }
    return rc;
}

bool cbm_pipeline_deselects(const cbm_pipeline_t *p, const char *rel_path) {
    const char *slash = strrchr(rel_path, '/');
    CBMLanguage lang = cbm_language_for_filename(slash ? slash + 1 : rel_path);
    if (p->without_c_family && (lang == CBM_LANG_C || lang == CBM_LANG_CPP)) {
        return true;
    }
    return p->selection && !cbm_discover_mode_skips(rel_path, p->requested_mode) &&
           lang != CBM_LANG_COUNT;
}

/* Bad files are left out by the discovery; the report names them as skipped. */
static void report_bad_files(cbm_pipeline_t *p) {
    for (size_t i = 0; p->selection && i < p->selection->bad_file_count; i++) {
        const cbm_bad_file_t *bad = &p->selection->bad_files[i];
        bool hang = strcmp(bad->phase, "hang") == 0;
        cbm_pipeline_add_file_error(p, bad->path,
                                    hang ? "left out of the graph: its analysis did not end"
                                         : "left out of the graph: its analysis crashed",
                                    bad->phase);
    }
}

bool cbm_pipeline_set_project_name(cbm_pipeline_t *p, const char *name) {
    if (!p || !name || !name[0]) {
        return false;
    }

    char *normalized = cbm_project_name_from_path(name);
    if (!normalized) {
        return false;
    }
    if (!cbm_validate_project_name(normalized)) {
        free(normalized);
        return false;
    }

    free(p->project_name);
    p->project_name = normalized;
    free(p->branch_qn);
    p->branch_qn = cbm_git_context_branch_qn(p->project_name, &p->git_ctx);
    return true;
}

CBMHashTable *cbm_pipeline_indexed_files_new(const cbm_file_info_t *files, int file_count) {
    CBMHashTable *set = cbm_ht_create((uint32_t)((size_t)file_count * PAIR_LEN + CBM_SZ_64));
    for (int i = 0; set && i < file_count; i++) {
        cbm_ht_set(set, files[i].rel_path, (void *)&files[i]);
    }
    return set;
}

static bool pipeline_file_is_indexed(const void *userdata, const char *rel_path) {
    return userdata && cbm_ht_get((const CBMHashTable *)userdata, rel_path) != NULL;
}

CBMIncludeScope cbm_pipeline_include_scope(const cbm_pipeline_ctx_t *ctx) {
    CBMIncludeScope scope = {
        .root = ctx ? ctx->repo_path : NULL,
        .is_indexed = pipeline_file_is_indexed,
        .userdata = ctx ? ctx->indexed_files : NULL,
        .resolve_later = true,
    };
    return scope;
}

void cbm_pipeline_set_lsp_surfaces(cbm_pipeline_t *p, cbm_lsp_surface_row_t *rows, int count) {
    if (!p) {
        cbm_store_free_lsp_surfaces(rows, count);
        return;
    }
    cbm_store_free_lsp_surfaces(p->surface_rows, p->surface_row_count);
    p->surface_rows = rows;
    p->surface_row_count = count;
}

static void *unresolved_json_alloc(void *ctx, size_t size) {
    (void)ctx;
    return cbm_alloc(CBM_MEM_CLASS_RESOLVE, size);
}

static void *unresolved_json_realloc(void *ctx, void *ptr, size_t old_size, size_t size) {
    (void)ctx;
    (void)old_size;
    return cbm_realloc(CBM_MEM_CLASS_RESOLVE, ptr, size);
}

static void unresolved_json_free(void *ctx, void *ptr) {
    (void)ctx;
    cbm_free(CBM_MEM_CLASS_RESOLVE, ptr);
}

enum {
    UNRESOLVED_KEY_OVERHEAD = 128,
    UNRESOLVED_INITIAL_ROWS = 64,
    UNRESOLVED_ROW_GROWTH = 2,
    UNRESOLVED_MAX_SITES = 1000,
    UNRESOLVED_MAX_JSON_BYTES = 128 * 1024,
    UNRESOLVED_SITE_OVERHEAD = 256,
    UNRESOLVED_TRUNCATION_RESERVE = 32,
    UNRESOLVED_JSON_ARRAY_BYTES = 2,
    UNRESOLVED_JSON_RAW_CHAR_BYTES = 1,
    UNRESOLVED_JSON_ESCAPE_BYTES = 2,
    UNRESOLVED_JSON_CONTROL_ESCAPE_BYTES = 6,
    UNRESOLVED_JSON_CONTROL_BOUNDARY = 0x20,
    UNRESOLVED_JSON_OVERSIZE = UNRESOLVED_MAX_JSON_BYTES + 1,
    UNRESOLVED_NO_CARRIER = -1,
    UNRESOLVED_AMBIGUOUS_CARRIER = -2
};

static char *unresolved_site_key(const char *caller, const char *leaf, uint32_t start, uint32_t end,
                                 CBMSourceOrigin origin) {
    size_t cn = strlen(caller);
    size_t ln = strlen(leaf);
    size_t cap = cn + ln + UNRESOLVED_KEY_OVERHEAD;
    char *key = cbm_alloc(CBM_MEM_CLASS_RESOLVE, cap);
    if (key) {
        (void)snprintf(key, cap, "%zu:%s|%zu:%s|%u:%u:%u", cn, caller, ln, leaf, start, end,
                       (unsigned)origin);
    }
    return key;
}

typedef struct {
    int call_index;
} unresolved_carrier_t;

typedef struct {
    yyjson_mut_doc *doc;
    yyjson_mut_val *sites;
    CBMHashTable *carriers;
    CBMHashTable *seen;
    const CBMFileResult *result;
    const CBMCallEvidence *evidence;
    const CBMResolvedCall *selected[UNRESOLVED_MAX_SITES];
    int selected_count;
    size_t json_bytes;
    bool truncated;
} unresolved_capture_t;

static void unresolved_carrier_free(const char *key, void *value, void *ctx) {
    (void)ctx;
    cbm_free(CBM_MEM_CLASS_RESOLVE, (void *)key);
    cbm_free(CBM_MEM_CLASS_RESOLVE, value);
}

static void unresolved_key_free(const char *key, void *value, void *ctx) {
    (void)value;
    (void)ctx;
    cbm_free(CBM_MEM_CLASS_RESOLVE, (void *)key);
}

static void unresolved_capture_free(unresolved_capture_t *capture) {
    if (capture->carriers) {
        cbm_ht_foreach(capture->carriers, unresolved_carrier_free, NULL);
        cbm_ht_free(capture->carriers);
    }
    if (capture->seen) {
        cbm_ht_foreach(capture->seen, unresolved_key_free, NULL);
        cbm_ht_free(capture->seen);
    }
    if (capture->doc) {
        yyjson_mut_doc_free(capture->doc);
    }
}

static bool unresolved_call_is_missing(const CBMResolvedCall *rc) {
    return rc->kind == CBM_RESOLVED_INVOCATION && rc->strategy &&
           strcmp(rc->strategy, "lsp_unresolved") == 0 && rc->caller_qn && rc->callee_qn;
}

static bool unresolved_has_missing_calls(const CBMFileResult *result) {
    for (int i = 0; i < result->resolved_calls.count; i++) {
        if (unresolved_call_is_missing(&result->resolved_calls.items[i])) {
            return true;
        }
    }
    return false;
}

static size_t unresolved_json_char_bytes(unsigned char ch) {
    if (ch < UNRESOLVED_JSON_CONTROL_BOUNDARY) {
        return UNRESOLVED_JSON_CONTROL_ESCAPE_BYTES;
    }
    if (ch == '"' || ch == '\\') {
        return UNRESOLVED_JSON_ESCAPE_BYTES;
    }
    return UNRESOLVED_JSON_RAW_CHAR_BYTES;
}

/* Stop at the budget even for one enormous string. Reserve six bytes for each
 * escaped control character; quotes and backslashes use two bytes in JSON. */
static size_t unresolved_string_json_bytes(const char *text) {
    size_t bytes = 0;
    for (const unsigned char *p = (const unsigned char *)text; p && *p; p++) {
        size_t width = unresolved_json_char_bytes(*p);
        if (bytes > UNRESOLVED_MAX_JSON_BYTES - width) {
            return UNRESOLVED_JSON_OVERSIZE;
        }
        bytes += width;
    }
    return bytes;
}

static size_t unresolved_site_json_bytes(const CBMResolvedCall *rc, const char *caller,
                                         const char *leaf, const char *candidate) {
    const char *fields[] = {caller, leaf, rc->reason ? rc->reason : "unresolved", candidate};
    size_t bytes = UNRESOLVED_SITE_OVERHEAD;
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
        size_t field_bytes = unresolved_string_json_bytes(fields[i]);
        if (field_bytes > UNRESOLVED_MAX_JSON_BYTES - bytes) {
            return UNRESOLVED_JSON_OVERSIZE;
        }
        bytes += field_bytes;
    }
    return bytes;
}

/* Hash only the bounded diagnostic subset. Hashing every extracted call
 * would retain unbounded side state. */
static bool unresolved_select_diagnostics(unresolved_capture_t *capture) {
    size_t selected_bytes = UNRESOLVED_JSON_ARRAY_BYTES + UNRESOLVED_TRUNCATION_RESERVE;
    const CBMFileResult *result = capture->result;
    for (int i = 0; i < result->resolved_calls.count; i++) {
        const CBMResolvedCall *rc = &result->resolved_calls.items[i];
        if (!unresolved_call_is_missing(rc)) {
            continue;
        }
        const char *leaf = cbm_lsp_bare_segment(rc->callee_qn);
        size_t site_bytes = unresolved_site_json_bytes(rc, rc->caller_qn, leaf, NULL);
        if (capture->selected_count == UNRESOLVED_MAX_SITES ||
            site_bytes > UNRESOLVED_MAX_JSON_BYTES - selected_bytes) {
            capture->truncated = true;
            break;
        }
        selected_bytes += site_bytes;
        capture->selected[capture->selected_count++] = rc;
        char *key = unresolved_site_key("", leaf, rc->site_start_byte, rc->site_end_byte,
                                        rc->source_origin);
        if (!key) {
            return false;
        }
        if (cbm_ht_has(capture->carriers, key)) {
            cbm_free(CBM_MEM_CLASS_RESOLVE, key);
            continue;
        }
        unresolved_carrier_t *carrier = cbm_alloc(CBM_MEM_CLASS_RESOLVE, sizeof(*carrier));
        if (!carrier) {
            cbm_free(CBM_MEM_CLASS_RESOLVE, key);
            return false;
        }
        carrier->call_index = UNRESOLVED_NO_CARRIER;
        cbm_ht_set(capture->carriers, key, carrier);
        if (!cbm_ht_has(capture->carriers, key)) {
            cbm_free(CBM_MEM_CLASS_RESOLVE, key);
            cbm_free(CBM_MEM_CLASS_RESOLVE, carrier);
            return false;
        }
    }
    return true;
}

static bool unresolved_build_carriers(unresolved_capture_t *capture) {
    if (!unresolved_select_diagnostics(capture)) {
        return false;
    }
    const CBMFileResult *result = capture->result;
    /* Caller names in an LSP walk can denote an outer scope. Join on
     * span, leaf and origin; the extractor owns the enclosing function name. */
    for (int i = 0; i < result->calls.count && capture->selected_count > 0; i++) {
        const CBMCall *call = &result->calls.items[i];
        if (!call->callee_name || call->site_end_byte <= call->site_start_byte) {
            continue;
        }
        const char *leaf = cbm_lsp_bare_segment(call->callee_name);
        if (unresolved_string_json_bytes(leaf) > UNRESOLVED_MAX_JSON_BYTES) {
            continue; /* No bounded diagnostic key can match this leaf. */
        }
        char *key = unresolved_site_key("", leaf, call->site_start_byte, call->site_end_byte,
                                        call->source_origin);
        if (!key) {
            return false;
        }
        unresolved_carrier_t *carrier = cbm_ht_get(capture->carriers, key);
        cbm_free(CBM_MEM_CLASS_RESOLVE, key);
        if (carrier) {
            /* An ambiguous occurrence must never erase a diagnostic. */
            carrier->call_index =
                carrier->call_index == UNRESOLVED_NO_CARRIER ? i : UNRESOLVED_AMBIGUOUS_CARRIER;
        }
    }
    return true;
}

static bool unresolved_append_site(unresolved_capture_t *capture, const CBMResolvedCall *rc,
                                   const CBMCall *call, const CBMCallEvidence *evidence,
                                   const char *caller, const char *leaf) {
    const char *candidate = evidence ? evidence->candidate_qn : NULL;
    size_t site_bytes = unresolved_site_json_bytes(rc, caller, leaf, candidate);
    if (site_bytes > UNRESOLVED_MAX_JSON_BYTES - capture->json_bytes) {
        capture->truncated = true;
        return true;
    }
    yyjson_mut_doc *doc = capture->doc;
    yyjson_mut_val *site = yyjson_mut_obj(doc);
    bool ok =
        site && yyjson_mut_obj_add_strcpy(doc, site, "caller", caller) &&
        yyjson_mut_obj_add_strcpy(doc, site, "leaf", leaf) &&
        yyjson_mut_obj_add_uint(doc, site, "start_byte", rc->site_start_byte) &&
        yyjson_mut_obj_add_uint(doc, site, "end_byte", rc->site_end_byte) &&
        yyjson_mut_obj_add_uint(doc, site, "source_origin", rc->source_origin) &&
        yyjson_mut_obj_add_strcpy(doc, site, "reason", rc->reason ? rc->reason : "unresolved");
    if (ok && call && call->start_line > 0) {
        ok = yyjson_mut_obj_add_int(doc, site, "line", call->start_line);
    }
    if (ok && candidate) {
        ok = yyjson_mut_obj_add_strcpy(doc, site, "candidate", candidate);
    }
    capture->json_bytes += site_bytes;
    return ok && yyjson_mut_arr_add_val(capture->sites, site);
}

static bool unresolved_collect_site(unresolved_capture_t *capture, const CBMResolvedCall *rc) {
    const char *leaf = cbm_lsp_bare_segment(rc->callee_qn);
    char *lookup =
        unresolved_site_key("", leaf, rc->site_start_byte, rc->site_end_byte, rc->source_origin);
    if (!lookup) {
        return false;
    }
    const unresolved_carrier_t *carrier = cbm_ht_get(capture->carriers, lookup);
    int call_index = carrier ? carrier->call_index : UNRESOLVED_NO_CARRIER;
    const CBMCall *call = call_index >= 0 ? &capture->result->calls.items[call_index] : NULL;
    const CBMCallEvidence *evidence =
        call_index >= 0 && capture->evidence ? &capture->evidence[call_index] : NULL;
    cbm_free(CBM_MEM_CLASS_RESOLVE, lookup);
    /* Suppress only this exact occurrence's real CALLS edge, including dedup.
     * A candidate alone never suppresses it. */
    if (evidence && evidence->calls_emitted) {
        return true;
    }
    const char *caller = call && call->enclosing_func_qn ? call->enclosing_func_qn : rc->caller_qn;
    /* Bound both the retained dedup key and copied JSON strings. */
    size_t site_bytes =
        unresolved_site_json_bytes(rc, caller, leaf, evidence ? evidence->candidate_qn : NULL);
    if (site_bytes > UNRESOLVED_MAX_JSON_BYTES - capture->json_bytes) {
        capture->truncated = true;
        return true;
    }
    char *key = unresolved_site_key(caller, leaf, rc->site_start_byte, rc->site_end_byte,
                                    rc->source_origin);
    if (!key) {
        return false;
    }
    if (cbm_ht_has(capture->seen, key)) {
        cbm_free(CBM_MEM_CLASS_RESOLVE, key);
        return true;
    }
    cbm_ht_set(capture->seen, key, key);
    if (!cbm_ht_has(capture->seen, key)) {
        cbm_free(CBM_MEM_CLASS_RESOLVE, key);
        return false;
    }
    return unresolved_append_site(capture, rc, call, evidence, caller, leaf);
}

static bool unresolved_collect_sites(unresolved_capture_t *capture) {
    for (int i = 0; i < capture->selected_count; i++) {
        if (!unresolved_collect_site(capture, capture->selected[i])) {
            return false;
        }
    }
    if (capture->truncated) {
        yyjson_mut_val *marker = yyjson_mut_obj(capture->doc);
        return marker && yyjson_mut_obj_add_bool(capture->doc, marker, "truncated", true) &&
               yyjson_mut_arr_add_val(capture->sites, marker);
    }
    return true;
}

/* Caller holds unresolved_mutex. Ownership transfers only on success. */
static bool unresolved_append_row(cbm_pipeline_t *p, const char *path, const char *detail) {
    if (!detail || !path || p->unresolved_capture_failed) {
        return false;
    }
    if (p->unresolved_count == p->unresolved_capacity) {
        int capacity = p->unresolved_capacity ? p->unresolved_capacity * UNRESOLVED_ROW_GROWTH
                                              : UNRESOLVED_INITIAL_ROWS;
        cbm_coverage_row_t *rows = cbm_realloc(CBM_MEM_CLASS_RESOLVE, p->unresolved_rows,
                                               (size_t)capacity * sizeof(*rows));
        if (!rows) {
            return false;
        }
        p->unresolved_rows = rows;
        p->unresolved_capacity = capacity;
    }
    p->unresolved_rows[p->unresolved_count++] =
        (cbm_coverage_row_t){.rel_path = path, .kind = "unresolved_calls", .detail = detail};
    return true;
}

void cbm_pipeline_record_unresolved_calls(cbm_pipeline_t *p, const char *rel_path,
                                          const CBMFileResult *result,
                                          const CBMCallEvidence *evidence) {
    if (!p || !rel_path || !result || p->unresolved_capture_failed) {
        return;
    }
    if (!unresolved_has_missing_calls(result)) {
        return;
    }
    yyjson_alc allocator = {.malloc = unresolved_json_alloc,
                            .realloc = unresolved_json_realloc,
                            .free = unresolved_json_free};
    unresolved_capture_t capture = {.doc = yyjson_mut_doc_new(&allocator),
                                    .carriers = cbm_ht_create_in(CBM_MEM_CLASS_RESOLVE, 0),
                                    .seen = cbm_ht_create_in(CBM_MEM_CLASS_RESOLVE, 0),
                                    .result = result,
                                    .evidence = evidence,
                                    .json_bytes = UNRESOLVED_JSON_ARRAY_BYTES +
                                                  UNRESOLVED_TRUNCATION_RESERVE};
    capture.sites = capture.doc ? yyjson_mut_arr(capture.doc) : NULL;
    bool ok = capture.doc && capture.carriers && capture.seen && capture.sites;
    if (capture.doc) {
        yyjson_mut_doc_set_root(capture.doc, capture.sites);
    }
    ok = ok && unresolved_build_carriers(&capture) && unresolved_collect_sites(&capture);
    if (ok && yyjson_mut_arr_size(capture.sites) > 0) {
        char *detail = cbm_json_write_text(capture.doc, &allocator, NULL);
        char *path = cbm_mem_strdup(CBM_MEM_CLASS_RESOLVE, rel_path);
        /* The estimate reserves overhead and escaping. Enforce the serialized
         * limit as well, before any detail is transferred to persistence. */
        ok = detail && strlen(detail) <= UNRESOLVED_MAX_JSON_BYTES;
        if (ok) {
            cbm_mutex_lock(&p->unresolved_mutex);
            ok = unresolved_append_row(p, path, detail);
            cbm_mutex_unlock(&p->unresolved_mutex);
        }
        if (!ok) {
            cbm_free(CBM_MEM_CLASS_RESOLVE, detail);
            cbm_free(CBM_MEM_CLASS_RESOLVE, path);
        }
    }
    if (!ok) {
        p->unresolved_capture_failed = true;
    }
    unresolved_capture_free(&capture);
}

void cbm_pipeline_mark_unresolved_capture_failed(cbm_pipeline_t *p) {
    if (p)
        p->unresolved_capture_failed = true;
}

void cbm_pipeline_get_unresolved_calls(cbm_pipeline_t *p, cbm_coverage_row_t **rows, int *count,
                                       bool *complete) {
    if (rows)
        *rows = p ? p->unresolved_rows : NULL;
    if (count)
        *count = p ? p->unresolved_count : 0;
    if (complete)
        *complete = p && !p->unresolved_capture_failed;
}

static void pipeline_release_userconfig(cbm_pipeline_t *p) {
    if (p->userconfig && cbm_get_user_lang_config() == p->userconfig) {
        cbm_set_user_lang_config(NULL);
    }
    cbm_userconfig_free(p->userconfig);
    p->userconfig = NULL;
}

void cbm_pipeline_free(cbm_pipeline_t *p) {
    if (!p) {
        return;
    }
    free(p->repo_path);
    free(p->db_path);
    free(p->project_name);
    cbm_discover_free_excluded(p->excluded_dirs, p->excluded_count);
    p->excluded_dirs = NULL;
    p->excluded_count = 0;
    cbm_discover_free_ignored(p->ignored_files, p->ignored_count);
    p->ignored_files = NULL;
    p->ignored_count = 0;
    p->ignored_total = 0;
    for (int i = 0; i < p->file_errors_count; i++) {
        cbm_free(CBM_MEM_CLASS_OTHER, p->file_errors[i].path);
        cbm_free(CBM_MEM_CLASS_OTHER, p->file_errors[i].reason);
        cbm_free(CBM_MEM_CLASS_OTHER, p->file_errors[i].phase);
    }
    cbm_free(CBM_MEM_CLASS_OTHER, p->file_errors);
    p->file_errors = NULL;
    p->file_errors_count = 0;
    p->file_errors_cap = 0;
    free(p->branch_qn);
    cbm_store_free_lsp_surfaces(p->surface_rows, p->surface_row_count);
    p->surface_rows = NULL;
    p->surface_row_count = 0;
    for (int i = 0; i < p->unresolved_count; i++) {
        cbm_free(CBM_MEM_CLASS_RESOLVE, (char *)p->unresolved_rows[i].rel_path);
        cbm_free(CBM_MEM_CLASS_RESOLVE, (char *)p->unresolved_rows[i].detail);
    }
    cbm_free(CBM_MEM_CLASS_RESOLVE, p->unresolved_rows);
    cbm_mutex_destroy(&p->unresolved_mutex);

    cbm_git_context_free(&p->git_ctx);
    /* gbuf, store, registry freed during/after run */
    /* Defensive owner cleanup; a run releases it when its workers are done. */
    pipeline_release_userconfig(p);
    free(p);
}

void cbm_pipeline_cancel(cbm_pipeline_t *p) {
    if (p && p->cancelled) {
        atomic_store(p->cancelled, 1);
    }
}

void cbm_pipeline_bind_cancel_flag(cbm_pipeline_t *p, atomic_int *cancelled) {
    if (p && cancelled) {
        p->cancelled = cancelled;
    }
}

void cbm_pipeline_set_before_publish_hook_for_tests(
    cbm_pipeline_t *p, void (*hook)(cbm_pipeline_t *, const char *, void *), void *ctx) {
    if (p) {
        p->before_publish_hook = hook;
        p->before_publish_hook_ctx = ctx;
    }
}

void cbm_pipeline_set_before_dump_hook_for_tests(cbm_pipeline_t *p,
                                                 void (*hook)(const cbm_gbuf_t *, void *),
                                                 void *ctx) {
    if (p) {
        p->before_dump_hook = hook;
        p->before_dump_hook_ctx = ctx;
    }
}

static CBM_TLS void (*g_id_sync_hook)(cbm_gbuf_t *, void *);
static CBM_TLS void *g_id_sync_hook_ctx;

void cbm_pipeline_set_id_sync_hook_for_tests(void (*hook)(cbm_gbuf_t *, void *), void *ctx) {
    g_id_sync_hook = hook;
    g_id_sync_hook_ctx = ctx;
}

void cbm_pipeline_sync_next_id(cbm_gbuf_t *gb, _Atomic int64_t *shared_ids) {
    if (g_id_sync_hook) {
        g_id_sync_hook(gb, g_id_sync_hook_ctx);
    }
    /* Raise only: lowering it to the shared value handed the merged edges'
     * ids out a second time. */
    cbm_gbuf_raise_next_id(gb, atomic_load(shared_ids));
}

void cbm_pipeline_set_rename_hook_for_tests(cbm_pipeline_t *p,
                                            int (*hook)(const char *, const char *, void *),
                                            void *ctx) {
    if (p) {
        p->rename_hook = hook;
        p->rename_hook_ctx = ctx;
    }
}

const char *cbm_pipeline_project_name(const cbm_pipeline_t *p) {
    return p ? p->project_name : NULL;
}

const char *cbm_pipeline_repo_path(const cbm_pipeline_t *p) {
    return p ? p->repo_path : NULL;
}

const char *cbm_pipeline_indexed_checkout_sha(const cbm_pipeline_t *p) {
    return p ? p->git_ctx.head_sha : NULL;
}

atomic_int *cbm_pipeline_cancelled_ptr(cbm_pipeline_t *p) {
    return p ? p->cancelled : NULL;
}

int cbm_pipeline_get_mode(const cbm_pipeline_t *p) {
    return p ? (int)p->mode : 0;
}

void cbm_pipeline_get_excluded(const cbm_pipeline_t *p, char ***out, int *count) {
    if (out) {
        *out = p ? p->excluded_dirs : NULL;
    }
    if (count) {
        *count = p ? p->excluded_count : 0;
    }
}

/* NULL-safe heap strdup (avoids a strdup dependency + guards NULL inputs). */
static char *fe_strdup(const char *s) {
    if (!s) {
        return NULL;
    }
    size_t n = strlen(s) + 1;
    char *d = (char *)cbm_alloc(CBM_MEM_CLASS_OTHER, n);
    if (d) {
        memcpy(d, s, n);
    }
    return d;
}

void cbm_pipeline_add_file_error(cbm_pipeline_t *p, const char *path, const char *reason,
                                 const char *phase) {
    if (!p) {
        return;
    }
    if (p->file_errors_count >= p->file_errors_cap) {
        int ncap = p->file_errors_cap ? p->file_errors_cap * 2 : 16;
        cbm_file_error_t *grown = (cbm_file_error_t *)cbm_realloc(
            CBM_MEM_CLASS_OTHER, p->file_errors, (size_t)ncap * sizeof(*grown));
        if (!grown) {
            /* Never abort indexing just to record a skip — drop this record. */
            return;
        }
        p->file_errors = grown;
        p->file_errors_cap = ncap;
    }
    cbm_file_error_t *e = &p->file_errors[p->file_errors_count];
    e->path = fe_strdup(path);
    e->reason = fe_strdup(reason);
    e->phase = fe_strdup(phase);
    p->file_errors_count++;
    bool failed = phase && (!strcmp(phase, "read") || !strcmp(phase, "extract"));
    cbm_log(failed ? CBM_LOG_ERROR : CBM_LOG_WARN,
            failed ? "index.file.failed" : "index.file.diagnostic", "project", p->project_name,
            "path", path ? path : "", "phase", phase ? phase : "", "reason", reason ? reason : "",
            NULL);
}

void cbm_pipeline_get_file_errors(const cbm_pipeline_t *p, cbm_file_error_t **out, int *count) {
    if (out) {
        *out = p ? p->file_errors : NULL;
    }
    if (count) {
        *count = p ? p->file_errors_count : 0;
    }
}

void cbm_pipeline_get_ignored(const cbm_pipeline_t *p, cbm_ignored_file_t **out, int *count,
                              int *total) {
    if (out) {
        *out = p ? p->ignored_files : NULL;
    }
    if (count) {
        *count = p ? p->ignored_count : 0;
    }
    if (total) {
        *total = p ? p->ignored_total : 0;
    }
}

void cbm_pipeline_get_committed_counts(const cbm_pipeline_t *p, int *nodes, int *edges) {
    if (nodes) {
        *nodes = p ? p->committed_nodes : -1;
    }
    if (edges) {
        *edges = p ? p->committed_edges : -1;
    }
}

void cbm_pipeline_set_committed_counts(cbm_pipeline_t *p, int nodes, int edges) {
    if (p) {
        p->committed_nodes = nodes;
        p->committed_edges = edges;
    }
}

/* Two workers is the smallest width that takes the parallel route. */
enum { PL_PARALLEL_MIN_WORKERS = 2 };

/* Background refreshes leave CPU headroom, but never drop below two workers
 * while the foreground width is two or more. WHY: one worker sends the indexer
 * down the sequential route, which still builds a different graph than the
 * parallel route (churned CALLS). Until the two routes agree, an automatic refresh must not change
 * the graph only because the host has two or fewer performance cores. */
int cbm_pipeline_background_worker_width(int foreground, int headroom) {
    if (foreground >= PL_PARALLEL_MIN_WORKERS && headroom < PL_PARALLEL_MIN_WORKERS) {
        return PL_PARALLEL_MIN_WORKERS;
    }
    return headroom;
}

/* Effective worker count; drives the parallel/sequential decision. */
int cbm_pipeline_worker_count(const cbm_pipeline_t *p) {
    int workers;
    if (p && p->background) {
        workers = cbm_pipeline_background_worker_width(cbm_default_worker_count(true),
                                                       cbm_default_worker_count(false));
    } else {
        workers = cbm_default_worker_count(true);
    }
    return workers;
}

/* Resolve the DB path for this pipeline. Caller must free(). */
static char *resolve_db_path(const cbm_pipeline_t *p) {
    if (!p) {
        return NULL;
    }
    if (p->db_path) {
        return strdup(p->db_path);
    }

    const char *cache_dir = cbm_resolve_cache_dir();
    cache_dir = cache_dir ? cache_dir : cbm_tmpdir();
    if (!cache_dir || !p->project_name) {
        return NULL;
    }
    size_t cache_len = strlen(cache_dir);
    size_t project_len = strlen(p->project_name);
    if (project_len > SIZE_MAX - cache_len) {
        return NULL;
    }
    size_t stem_len = cache_len + project_len;
    if (stem_len > SIZE_MAX - sizeof("/.db")) {
        return NULL;
    }
    size_t path_size = stem_len + sizeof("/.db");
    char *path = malloc(path_size);
    if (!path) {
        return NULL;
    }
    int n = snprintf(path, path_size, "%s/%s.db", cache_dir, p->project_name);
    if (n < 0 || (size_t)n >= path_size) {
        free(path);
        return NULL;
    }
    return path;
}

static int check_cancel(const cbm_pipeline_t *p) {
    return atomic_load(p->cancelled) ? CBM_NOT_FOUND : 0;
}

/* ── Hash table cleanup callback ─────────────────────────────────── */

static void free_seen_dir_key(const char *key, void *val, void *ud) {
    (void)val;
    (void)ud;
    free((void *)key);
}

/* ── Pass 1: Structure ──────────────────────────────────────────── */

/* Each file's Module QN, computed as extraction computes it. */
void cbm_stem_marks_init(cbm_stem_marks_t *m, const char *project, const cbm_file_info_t *files,
                         int file_count) {
    cbm_arena_init(&m->arena);
    m->module_qns = cbm_ht_create(CBM_SZ_256);
    for (int i = 0; i < file_count; i++) {
        if (!files[i].rel_path) {
            continue;
        }
        char *qn =
            cbm_fqn_module_source_lang(&m->arena, project, files[i].rel_path, files[i].language);
        if (qn) {
            cbm_ht_set(m->module_qns, qn, qn);
        }
    }
}

void cbm_stem_marks_free(cbm_stem_marks_t *m) {
    cbm_ht_free(m->module_qns);
    cbm_arena_destroy(&m->arena);
}

const char *cbm_stem_marks_folder_qn(const cbm_stem_marks_t *m, const char *project,
                                     const char *rel_dir, char *buf, size_t buf_size) {
    char *qn = cbm_pipeline_fqn_folder(project, rel_dir);
    bool mark = qn && m && cbm_ht_get(m->module_qns, qn);
    int n = qn ? snprintf(buf, buf_size, "%s%s", qn, mark ? "/" : "") : -1;
    free(qn);
    return n >= 0 && (size_t)n < buf_size ? buf : NULL;
}

/* Create Project, Folder/Package, and File nodes in the graph buffer. */
/* Walk directory chain upward, creating Folder nodes and CONTAINS_FOLDER edges. */
static void create_folder_chain(cbm_pipeline_t *p, const cbm_stem_marks_t *marks, const char *dir,
                                CBMHashTable *seen_dirs) {
    char *walk = strdup(dir);
    while (walk[0] != '\0' && !cbm_ht_get(seen_dirs, walk)) {
        cbm_ht_set(seen_dirs, strdup(walk), intptr_to_ptr(SKIP_ONE));
        char folder_buf[CBM_SZ_8K];
        const char *folder_qn =
            cbm_stem_marks_folder_qn(marks, p->project_name, walk, folder_buf, sizeof(folder_buf));
        const char *dir_base = strrchr(walk, '/');
        dir_base = dir_base ? dir_base + SKIP_ONE : walk;
        cbm_gbuf_upsert_node(p->gbuf, "Folder", dir_base, folder_qn, walk, 0, 0, "{}");

        char *pdir = strdup(walk);
        char *ps = strrchr(pdir, '/');
        if (ps) {
            *ps = '\0';
        } else {
            free(pdir);
            pdir = strdup("");
        }
        const char *pqn;
        char pqn_buf[CBM_SZ_8K];
        if (pdir[0] == '\0') {
            pqn = p->branch_qn ? p->branch_qn : p->project_name;
        } else {
            pqn = cbm_stem_marks_folder_qn(marks, p->project_name, pdir, pqn_buf, sizeof(pqn_buf));
        }
        const cbm_gbuf_node_t *fn = folder_qn ? cbm_gbuf_find_by_qn(p->gbuf, folder_qn) : NULL;
        const cbm_gbuf_node_t *pn = pqn ? cbm_gbuf_find_by_qn(p->gbuf, pqn) : NULL;
        if (fn && pn) {
            cbm_gbuf_insert_edge(p->gbuf, pn->id, fn->id, "CONTAINS_FOLDER", "{}");
        }
        char *up = strrchr(walk, '/');
        if (up) {
            *up = '\0';
        } else {
            walk[0] = '\0';
        }
        free(pdir);
    }
    free(walk);
}

static int pass_structure(cbm_pipeline_t *p, const cbm_stem_marks_t *marks,
                          const cbm_file_info_t *files, int file_count) {
    cbm_log_info("pass.start", "pass", "structure", "files", itoa_buf(file_count));

    /* Project node */
    cbm_gbuf_upsert_node(p->gbuf, "Project", p->project_name, p->project_name, NULL, 0, 0, "{}");
    const char *branch_qn = p->branch_qn ? p->branch_qn : p->project_name;
    const char *branch_name = p->git_ctx.branch ? p->git_ctx.branch : "working-tree";
    char branch_props[CBM_SZ_2K];
    const char *branch_props_json = "{}";
    if (cbm_git_context_props_json(&p->git_ctx, branch_props, sizeof(branch_props)) > 0) {
        branch_props_json = branch_props;
    }
    if (p->branch_qn) {
        int64_t branch_id = cbm_gbuf_upsert_node(p->gbuf, "Branch", branch_name, branch_qn, NULL, 0,
                                                 0, branch_props_json);
        const cbm_gbuf_node_t *project_node = cbm_gbuf_find_by_qn(p->gbuf, p->project_name);
        if (project_node && branch_id > 0) {
            cbm_gbuf_insert_edge(p->gbuf, project_node->id, branch_id, "HAS_BRANCH",
                                 branch_props_json);
        }
    }

    /* Collect unique directories and create Folder/Package nodes */
    CBMHashTable *seen_dirs = cbm_ht_create(CBM_SZ_256);

    for (int i = 0; i < file_count; i++) {
        const char *rel = files[i].rel_path;
        if (!rel) {
            continue;
        }

        /* Create File node */
        char *file_qn = cbm_pipeline_fqn_compute(p->project_name, rel, "__file__");
        /* Extract basename */
        const char *slash = strrchr(rel, '/');
        const char *basename = slash ? slash + SKIP_ONE : rel;

        /* The extension is repository text: escape it before it goes into JSON. */
        char ext_esc[CBM_SZ_128];
        const char *ext = strrchr(basename, '.');
        cbm_json_escape(ext_esc, (int)sizeof(ext_esc), ext ? ext : "");
        char props[CBM_SZ_256];
        snprintf(props, sizeof(props), "{\"extension\":\"%s\"}", ext_esc);

        const char *qualified_name = file_qn;
        const char *file_path = rel;
        cbm_gbuf_upsert_node(p->gbuf, "File", basename, qualified_name, file_path, 0, 0, props);

        /* CONTAINS_FILE edge: parent dir -> file */
        char *dir = strdup(rel);
        char *last_slash = strrchr(dir, '/');
        if (last_slash) {
            {
                *last_slash = '\0';
            }
        } else {
            free(dir);
            dir = strdup("");
        }

        const char *parent_qn;
        char parent_buf[CBM_SZ_8K];
        if (dir[0] == '\0') {
            parent_qn = branch_qn;
        } else {
            parent_qn = cbm_stem_marks_folder_qn(marks, p->project_name, dir, parent_buf,
                                                 sizeof(parent_buf));
        }

        /* Walk up directory chain, creating Folder nodes */
        create_folder_chain(p, marks, dir, seen_dirs);

        /* Now create the CONTAINS_FILE edge */
        const cbm_gbuf_node_t *fnode = cbm_gbuf_find_by_qn(p->gbuf, file_qn);
        const cbm_gbuf_node_t *pnode = parent_qn ? cbm_gbuf_find_by_qn(p->gbuf, parent_qn) : NULL;
        if (fnode && pnode) {
            cbm_gbuf_insert_edge(p->gbuf, pnode->id, fnode->id, "CONTAINS_FILE", "{}");
        }

        free(file_qn);
        free(dir);
    }

    /* Free seen_dirs keys */
    cbm_ht_foreach(seen_dirs, free_seen_dir_key, NULL);
    cbm_ht_free(seen_dirs);

    cbm_log_info("pass.done", "pass", "structure", "nodes", itoa_buf(cbm_gbuf_node_count(p->gbuf)),
                 "edges", itoa_buf(cbm_gbuf_edge_count(p->gbuf)));
    return 0;
}

/* Phase boundary for memory attribution: cbm_mem_class_log prints the mem_core
 * class table, so the log answers WHICH class grew in WHICH pass. Logs nothing
 * until a class has activity. */
static void pipeline_phase_mark(const char *pass) {
    /* A phase boundary is where memory is genuinely idle (the results after
     * resolve, the semantic transient): hand it back before reading the
     * numbers. Measured 2026-09-13 with the mimalloc-backed core: the Go worker
     * floor went 15.8 -> 1.0 GB RSS. Milliseconds per phase. */
    cbm_mem_release_to_os();
    log_phase_mem(pass);
    cbm_mem_class_log(pass);
}

/* Adapter that lets cbm_pipeline_pass_lsp_cross slot into the seq_passes
 * dispatch table. The cross-file LSP needs the per-file CBMFileResult cache
 * to read defs/imports without re-extracting; in the sequential path that
 * cache is ctx->result_cache (set up by run_sequential_pipeline before
 * launching the dispatch loop). When the cache is unavailable (e.g. if the
 * pipeline opted out of caching), the pass becomes a no-op since there are
 * no extracted results to feed cross-file resolution. */
static int seq_pass_lsp_cross_dispatch(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                                       int file_count) {
    if (!ctx) {
        return 0;
    }
    if (!ctx->result_cache) {
        return 0;
    }
    /* Cross-file LSP runs in every mode. */
    return cbm_pipeline_pass_lsp_cross(ctx, files, file_count, ctx->result_cache);
}

static int run_sequential_pipeline(cbm_pipeline_t *p, cbm_pipeline_ctx_t *ctx,
                                   const cbm_file_info_t *files, int file_count,
                                   struct timespec *t) {
    cbm_log_info("pipeline.mode", "mode", "sequential", "files", itoa_buf(file_count));

    /* Build the package map from the repository's manifests. */
    cbm_pipeline_set_pkgmap(cbm_pkgmap_build_from_repo(ctx));

    CBMFileResult **seq_cache = (CBMFileResult **)calloc(file_count, sizeof(CBMFileResult *));
    if (seq_cache) {
        ctx->result_cache = seq_cache;
    }

    typedef int (*seq_pass_fn)(cbm_pipeline_ctx_t *, const cbm_file_info_t *, int);
    static const struct {
        seq_pass_fn fn;
        const char *name;
        bool ignore_err;
    } seq_passes[] = {
        {cbm_pipeline_pass_definitions, "definitions", false},
        {seq_pass_lsp_cross_dispatch, "lsp_cross", true},
        {cbm_pipeline_pass_calls, "calls", false},
        {cbm_pipeline_pass_usages, "usages", false},
        {cbm_pipeline_pass_semantic, "semantic", false},
    };
    int rc = 0;
    for (int si = 0; si < PL_SEQ_PASSES && rc == 0; si++) {
        cbm_clock_gettime(CLOCK_MONOTONIC, t);
        int pr = seq_passes[si].fn(ctx, files, file_count);
        if (pr == CBM_PIPELINE_ABORT_OVER_BUDGET) {
            rc = pr;
        } else if (pr == CBM_PIPELINE_ABORT_PRESERVE_DB) {
            rc = pr;
        } else if (pr != 0 && !seq_passes[si].ignore_err) {
            rc = pr;
        }
        cbm_log_info("pass.timing", "pass", seq_passes[si].name, "elapsed_ms",
                     itoa_buf((int)elapsed_ms(*t)));
        pipeline_phase_mark(seq_passes[si].name);
        if (rc != CBM_PIPELINE_ABORT_PRESERVE_DB && check_cancel(p)) {
            rc = CBM_NOT_FOUND;
        }
    }
    if (seq_cache) {
        for (int i = 0; i < file_count; i++) {
            if (seq_cache[i]) {
                cbm_free_result(seq_cache[i]);
            }
        }
        free(seq_cache);
        ctx->result_cache = NULL;
    }
    /* Release the lsp_cross pass's shared registries only now: resolved_calls
     * borrowed registry-owned strings that the calls pass read above. The
     * module-QN strings the registries borrow (parked on the ctx by the pass
     * for exactly this lifetime) go with them. */
    if (ctx->seq_cross_arena_live) {
        cbm_arena_destroy(&ctx->seq_cross_arena);
        ctx->seq_cross_arena_live = false;
    }
    if (ctx->seq_cross_def_modules) {
        for (int i = 0; i < ctx->seq_cross_def_module_count; i++) {
            free(ctx->seq_cross_def_modules[i]);
        }
        free(ctx->seq_cross_def_modules);
        ctx->seq_cross_def_modules = NULL;
        ctx->seq_cross_def_module_count = 0;
    }
    /* Destroy this thread's TLS parser: the sequential path parses on the
     * CALLING thread (usually main), and a parser left alive here was
     * allocated in the current tree-sitter allocator epoch. A later
     * parallel run switches the global ts allocator to the slab
     * (cbm_slab_install); destroying the stale parser then frees
     * mimalloc-epoch memory through slab_free -> plain free() and libmalloc
     * aborts — the #773 second-index SIGABRT. */
    cbm_destroy_thread_parser();
    return rc;
}

/* Run the parallel pipeline path: extract, registry, resolve. */
static int run_parallel_pipeline(cbm_pipeline_t *p, cbm_pipeline_ctx_t *ctx,
                                 const cbm_file_info_t *files, int file_count, int worker_count,
                                 struct timespec *t) {
    cbm_log_info("pipeline.mode", "mode", "parallel", "workers", itoa_buf(worker_count), "files",
                 itoa_buf(file_count));
    _Atomic int64_t shared_ids;
    atomic_init(&shared_ids, cbm_gbuf_next_id(p->gbuf));
    CBMFileResult **cache = (CBMFileResult **)calloc(file_count, sizeof(CBMFileResult *));
    if (!cache) {
        cbm_log_error("pipeline.err", "phase", "cache_alloc");
        return CBM_NOT_FOUND;
    }
    cbm_clock_gettime(CLOCK_MONOTONIC, t);
    /* This driver is the spill owner: every consumer below reads the cache
     * through cbm_pipeline_result_acquire() and the store is closed here. */
    ctx->spill_allowed = true;
    int rc = cbm_parallel_extract(ctx, files, file_count, cache, &shared_ids, worker_count);
    cbm_log_info("pass.timing", "pass", "parallel_extract", "elapsed_ms",
                 itoa_buf((int)elapsed_ms(*t)));
    pipeline_phase_mark("parallel_extract");
    if (rc != 0 || check_cancel(p)) {
        for (int i = 0; i < file_count; i++) {
            cbm_free_result(cache[i]);
        }
        free(cache);
        cbm_pipeline_spill_close(ctx);
        return rc != 0 ? rc : CBM_NOT_FOUND;
    }
    cbm_pipeline_sync_next_id(p->gbuf, &shared_ids);
    /* extract -> registry handoff: return the extract phase's freed-but-retained
     * allocator pages to the OS before registry_build allocates. On a 2x Linux
     * index the extract peak holds ~13 GB of reclaimable pages (peak_mb 20.7 vs
     * live rss_mb 7); not returning them pushed the process over the system
     * memory-pressure threshold and got it SIGKILLed at registry entry. */
    cbm_mem_collect();
    cbm_log_info("mem.collect", "phase", "post_extract", "rss_mb",
                 itoa_buf((int)(cbm_mem_rss() / (1024 * 1024))));
    cbm_clock_gettime(CLOCK_MONOTONIC, t);
    rc = cbm_build_registry_from_cache(ctx, files, file_count, cache);
    cbm_log_info("pass.timing", "pass", "registry_build", "elapsed_ms",
                 itoa_buf((int)elapsed_ms(*t)));
    pipeline_phase_mark("registry_build");
    if (rc != 0 || check_cancel(p)) {
        for (int i = 0; i < file_count; i++) {
            if (cache[i]) {
                cbm_free_result(cache[i]);
            }
        }
        free(cache);
        cbm_pipeline_spill_close(ctx);
        return rc != 0 ? rc : CBM_NOT_FOUND;
    }
    /* Registry consumers may materialize serial nodes after parallel
     * extraction established the shared allocator watermark. Advance the atomic allocator before
     * resolve workers resume; otherwise their IDs and the later next-id reset
     * can collide with those nodes and orphan freshly inserted edges. */
    int64_t registry_next_id = cbm_gbuf_next_id(p->gbuf);
    if (registry_next_id > atomic_load(&shared_ids)) {
        atomic_store(&shared_ids, registry_next_id);
    }
    /* Cross-file LSP precondition: build a project-wide CBMLSPDef[]
     * once. The fused resolve_worker invokes cbm_pxc_run_one(_ts) per
     * file using these defs + the file's IMPORTS map, so cross-file
     * type-resolved CALLS land in result->resolved_calls before the
     * CALLS-edge emission. This replaces the old sequential
     * cbm_pipeline_pass_lsp_cross pass which re-read every source from
     * disk and re-parsed every tree on a single thread. Soft-failure: NULL all_defs / NULL
     * def_modules just mean cross-file LSP no-ops; per-file LSP already ran during extract. */
    cbm_clock_gettime(CLOCK_MONOTONIC, t);
    /* Cross-file LSP (type-aware call/usage resolution across files) — the
     * most expensive phase. CBM_DISABLE_LSP_CROSS=1 opts out; with cross-LSP off, all_defs
     * stays NULL and the fused resolver simply no-ops cross-file resolution
     * (per-file LSP already ran during extract). */
    char cbm_lsp_cross_env[CBM_SZ_16];
    const bool run_cross_lsp = cbm_safe_getenv("CBM_DISABLE_LSP_CROSS", cbm_lsp_cross_env,
                                               sizeof(cbm_lsp_cross_env), NULL) == NULL;
    if (!run_cross_lsp) {
        cbm_log_info("lsp_cross.skipped", "reason", "CBM_DISABLE_LSP_CROSS env set");
    }
    char **def_modules = NULL;
    int def_count = 0;
    CBMLSPDef *all_defs = NULL;
    int *def_starts = NULL;
    CBMModuleDefIndex *module_def_index = NULL;
    /* The collected defs own their strings in this arena (results may be on
     * disk by now); the per-language cross registries share it. */
    CBMArena cross_lsp_arena;
    cbm_arena_init(&cross_lsp_arena);
    CBM_PROF_START(t_collect_defs);
    if (run_cross_lsp) {
        def_modules = (char **)calloc((size_t)file_count, sizeof(char *));
        def_starts = (int *)calloc((size_t)file_count + 1, sizeof(int));
        all_defs = def_modules ? cbm_pxc_collect_all_defs(ctx, &cross_lsp_arena, cache, files,
                                                          file_count, ctx->project_name,
                                                          def_modules, &def_count, def_starts)
                               : NULL;
    }
    if (def_count == CBM_PXC_DEFS_OVER_BUDGET) {
        rc = CBM_PIPELINE_ABORT_OVER_BUDGET;
        goto cross_lsp_cleanup;
    }
    CBM_PROF_END_N("lsp_cross_prepare", "1_collect_all_defs", t_collect_defs, def_count);
    /* Serialize per-file LSP surfaces NOW — the result cache dies with this
     * pass, and the rows are what lets an incremental run detect body-only
     * edits and rehydrate cross registries without re-parsing the world.
     * Failure only degrades: no rows → the incremental route full-rebuilds. */
    CBM_PROF_START(t_surfaces);
    if (ctx->pipeline && all_defs && def_starts) {
        cbm_lsp_surface_row_t *surface_rows = NULL;
        int surface_count = 0;
        if (cbm_lsp_surface_build_rows(ctx, ctx->project_name, cache, files, file_count, all_defs,
                                       def_starts, &surface_rows, &surface_count) == 0) {
            cbm_pipeline_set_lsp_surfaces(ctx->pipeline, surface_rows, surface_count);
        } else {
            cbm_log_warn("lsp_surface.serialize_failed", "files", itoa_buf(file_count));
        }
    }
    CBM_PROF_END_N("lsp_cross_prepare", "2_surface_rows", t_surfaces, file_count);
    /* Build inverted index: module_qn → defs. The fused resolve_worker
     * uses this to filter the global all_defs[] down to just the defs
     * each file actually needs (own_module + imported modules) — the
     * gopls "package summary" pattern. Drops per-file registry build
     * cost from O(all_defs) to O(relevant_defs), typically 50-100×
     * smaller per file. */
    CBM_PROF_START(t_module_index);
    module_def_index = all_defs ? cbm_pxc_build_module_def_index(all_defs, def_count) : NULL;
    CBM_PROF_END_N("lsp_cross_prepare", "3_module_def_index", t_module_index, def_count);
    /* Tier 2 full: pre-build each engine's shared cross-LSP registry (the
     * engine table, pass_lsp_cross.c). Built ONCE here; shared READ-ONLY
     * across all files of that engine's languages during resolve. Per-file
     * work is then: parse + AST walk + O(1) lookups — no registry build, no
     * Phase 1b mutations. An engine without one takes the per-file
     * path. Rust's is lazy: built on the first NULL-filter rust file (the
     * amplifier files) inside cbm_parallel_resolve — repos whose rust files
     * all filter to subsets never pay the build/RSS. */
    CBMCrossLspRegistries cross_registries;
    memset(&cross_registries, 0, sizeof(cross_registries));
    if (all_defs) {
        /* Per-builder split of lsp_cross_prepare — attributes a slow prepare to
         * ONE engine instead of re-diagnosing the whole pass (the cs builder
         * hid ~140 s behind the pass total, #1669 follow-up). */
        for (int engine = 0; engine < cbm_pxc_engine_count(); engine++) {
            struct timespec t_b;
            cbm_clock_gettime(CLOCK_MONOTONIC, &t_b);
            if (cbm_pxc_build_engine_registry(engine, &cross_lsp_arena, all_defs, def_count,
                                              &cross_registries)) {
                cbm_log_info("lsp_cross_prepare.builder", "engine", cbm_pxc_engine_name(engine),
                             "elapsed_ms", itoa_buf((int)elapsed_ms(t_b)));
            }
        }
    }
    cbm_log_info("pass.timing", "pass", "lsp_cross_prepare", "elapsed_ms",
                 itoa_buf((int)elapsed_ms(*t)));
    pipeline_phase_mark("lsp_cross_prepare");
    cbm_clock_gettime(CLOCK_MONOTONIC, t);
    rc = cbm_parallel_resolve(ctx, files, file_count, cache, &shared_ids, worker_count, all_defs,
                              def_count, def_modules, module_def_index, &cross_registries);
    cbm_log_info("pass.timing", "pass", "parallel_resolve", "elapsed_ms",
                 itoa_buf((int)elapsed_ms(*t)));
    pipeline_phase_mark("parallel_resolve");
cross_lsp_cleanup:
    if (rc == CBM_PIPELINE_ABORT_OVER_BUDGET) {
        cbm_log_error("mem.budget.exceeded", "phase", "lsp_cross_prepare", "action", "fail_whole");
    }
    free(def_starts);
    cbm_pxc_free_module_def_index(module_def_index);
    cbm_arena_destroy(&cross_lsp_arena); /* releases all per-lang registries */
    free(all_defs);
    if (def_modules) {
        for (int i = 0; i < file_count; i++) {
            free(def_modules[i]);
        }
        free(def_modules);
    }
    cbm_pipeline_sync_next_id(p->gbuf, &shared_ids);
    for (int i = 0; i < file_count; i++) {
        if (cache[i]) {
            cbm_free_result(cache[i]);
        }
    }
    free(cache);
    cbm_pipeline_spill_close(ctx);
    if (rc != 0) {
        return rc;
    }
    return check_cancel(p) ? CBM_NOT_FOUND : 0;
}

static size_t stage_root_length(const char *path);

static void remove_stage_files(const char *stage_path);

/* Copy the live generation into this run's stage: every route except the
 * live no-op works on that copy. A failed copy behaves as the eager copy it
 * replaces did: the stage files go (the name and its lock stay this run's,
 * the rebuilt generation is renamed over it later) and the run has no
 * previous generation, so it rebuilds in full. */
static void materialize_stage_backup(cbm_pipeline_t *p) {
    p->stage_backup_pending = false;
    p->backup_succeeded = cbm_store_backup_path(p->live_db_path, p->db_path) == CBM_STORE_OK;
    if (!p->backup_succeeded) {
        cbm_log_warn("pipeline.stage", "action", "backup_failed_full_rebuild", "path",
                     p->live_db_path);
        remove_stage_files(p->db_path);
    }
    p->existing_generation = p->backup_succeeded;
}

/* The live generation is provably current: read-only, it passes the shallow
 * integrity and format checks the staged route applies to its copy, and the
 * exact semantic-manifest test the staged route would answer no-op with. A
 * copy of it would route to that no-op and publish the same database again,
 * so the run ends here with nothing copied, sealed or renamed. Any doubt
 * answers false and the run copies and routes exactly as before. */
static bool live_generation_current(cbm_pipeline_t *p, const cbm_file_hash_t *baseline_manifest,
                                    int baseline_count) {
    struct stat db_st;
    if (!p->live_db_path || stat(p->live_db_path, &db_st) != 0) {
        return false;
    }
    cbm_store_t *store = cbm_store_open_path_query(p->live_db_path);
    if (!store) {
        return false;
    }
    int fmt = 0;
    bool current = cbm_store_check_integrity(store);
    if (current) {
        cbm_store_get_format_version(store, &fmt);
        current =
            fmt == CBM_INDEX_FORMAT_VERSION &&
            cbm_pipeline_incremental_generation_exact(p, store, baseline_manifest, baseline_count);
    }
    cbm_store_close(store);
    return current;
}

/* Route an existing generation. Full rebuilds never delete the live DB here:
 * publication owns the eventual atomic replacement after every pass and
 * metadata write has succeeded. */
static int try_incremental_or_delete_db(cbm_pipeline_t *p, cbm_file_info_t *files, int file_count,
                                        const cbm_file_hash_t *baseline_manifest,
                                        int baseline_count, bool force_full_on_mismatch) {
    if (p->stage_backup_pending) {
        if (live_generation_current(p, baseline_manifest, baseline_count)) {
            p->stage_backup_pending = false;
            p->live_noop = true;
            cbm_log_info("pipeline.route", "path", "incremental_manifest", "generation", "live");
            cbm_log_info("incremental.noop", "reason", "semantic_manifest_equal", "generation",
                         "live");
            return 0;
        }
        materialize_stage_backup(p);
    }
    if (!p->existing_generation) {
        /* Nothing to be incremental against: a first index, or a
         * destination that could not be copied (already reported as
         * backup_failed_full_rebuild). The stage is an empty placeholder,
         * not a database, so it is not probed -- "invalid_existing_db"
         * stays reserved for a real copy that fails its integrity check. */
        cbm_log_info("pipeline.route", "path", "full", "reason",
                     p->final_existed ? "existing_db_backup_failed" : "no_existing_db");
        return CBM_PIPELINE_FORCE_FULL_REINDEX;
    }
    char *db_path = resolve_db_path(p);
    if (!db_path) {
        return CBM_PIPELINE_FORCE_FULL_REINDEX;
    }
    struct stat db_st;
    if (stat(db_path, &db_st) != 0) {
        free(db_path);
        return CBM_PIPELINE_FORCE_FULL_REINDEX;
    }
    cbm_store_t *check_store = cbm_store_open_path_query(db_path);
    bool valid = check_store && cbm_store_check_integrity(check_store);
    if (check_store) {
        cbm_store_close(check_store);
    }
    if (!valid) {
        cbm_log_warn("pipeline.route", "path", "full", "reason", "invalid_existing_db");
        free(db_path);
        return CBM_PIPELINE_FORCE_FULL_REINDEX;
    }

    cbm_store_t *fmt_store = cbm_store_open_path_query(db_path);
    int fmt = 0;
    if (fmt_store) {
        cbm_store_get_format_version(fmt_store, &fmt);
        cbm_store_close(fmt_store);
    }
    if (fmt != CBM_INDEX_FORMAT_VERSION) {
        cbm_log_info("pipeline.route", "path", "format_change_reindex", "stored_format",
                     itoa_buf(fmt));
        p->format_migration = true;
        (void)cbm_unlink(db_path);
        (void)cbm_remove_db_sidecars(db_path);
        free(db_path);
        return CBM_PIPELINE_FORCE_FULL_REINDEX;
    }

    cbm_log_info("pipeline.route", "path", "incremental_manifest");
    int rc = cbm_pipeline_run_incremental(p, db_path, files, file_count, baseline_manifest,
                                          baseline_count, force_full_on_mismatch);
    /* Delete the existing generation ONLY when we are about to rebuild it.
     * On main this was guarded by an early `return rc` for the incremental
     * path; this function has no such early return, so the delete must be
     * conditional. Unconditionally removing it destroys the database on the
     * no-op and successful-incremental routes -- the pipeline reports success
     * while every later reader finds no store. */
    if (rc == CBM_PIPELINE_FORCE_FULL_REINDEX) {
        (void)cbm_unlink(db_path);
        (void)cbm_remove_db_sidecars(db_path);
    }
    free(db_path);
    return rc;
}

static const char *pipeline_mode_name(cbm_index_mode_t mode) {
    switch (mode) {
    case CBM_MODE_FULL:
        return "full";
    case CBM_MODE_MODERATE:
        return "moderate";
    case CBM_MODE_FAST:
        return "fast";
    default:
        return "unknown";
    }
}

static int pipeline_mode_coverage_rank(cbm_index_mode_t mode) {
    switch (mode) {
    case CBM_MODE_FULL:
        return 3;
    case CBM_MODE_MODERATE:
        return 2;
    case CBM_MODE_FAST:
        return 1;
    default:
        return 0;
    }
}

/* Index modes are additive: a cheaper run may refresh a fuller graph, but it
 * must never erase files that the cheaper discovery intentionally skips. The
 * exact-manifest pipeline therefore keeps the most comprehensive successfully
 * published mode and performs any changed rebuild at that coverage level. */
static bool promote_mode_to_existing_coverage(cbm_pipeline_t *p) {
    if (!p || !p->project_name) {
        return false;
    }
    /* Until routing copies it, the stage is an empty placeholder: the
     * coverage the copy would carry is read from the live generation. */
    char *resolved = p->stage_backup_pending ? NULL : resolve_db_path(p);
    const char *db_path = p->stage_backup_pending ? p->live_db_path : resolved;
    if (!db_path) {
        return false;
    }
    cbm_store_t *store = cbm_store_open_path_query(db_path);
    free(resolved);
    if (!store) {
        return false;
    }
    bool promoted = false;
    cbm_coverage_meta_t meta = {0};
    if (cbm_store_coverage_meta_get(store, p->project_name, &meta) == CBM_STORE_OK &&
        meta.index_mode) {
        cbm_index_mode_t stored_mode = p->mode;
        if (strcmp(meta.index_mode, "full") == 0) {
            stored_mode = CBM_MODE_FULL;
        } else if (strcmp(meta.index_mode, "moderate") == 0) {
            stored_mode = CBM_MODE_MODERATE;
        } else if (strcmp(meta.index_mode, "fast") == 0) {
            stored_mode = CBM_MODE_FAST;
        }
        if (pipeline_mode_coverage_rank(stored_mode) > pipeline_mode_coverage_rank(p->mode)) {
            cbm_log_info("pipeline.mode", "requested", pipeline_mode_name(p->mode), "effective",
                         pipeline_mode_name(stored_mode), "reason", "preserve_existing_coverage");
            p->mode = stored_mode;
            promoted = true;
        }
    }
    cbm_store_coverage_meta_clear(&meta);
    cbm_store_close(store);
    return promoted;
}

/* Defined below, next to the other publication helpers. */
static char *create_staging_path(const char *final_path);
/* ── Stage ownership (#1839) ─────────────────────────────────────
 *
 * A stage used to be recognisable only by its name: the mkstemp descriptor
 * was closed at once and nothing marked who was writing it. A process killed
 * mid-run left its full-size stage behind forever, and no later run could tell a dead stage
 * from a live one -- so none tried.
 *
 * Ownership is now an exclusive kernel lock on the sidecar "<stage>.lock",
 * held from minting until the stage is discarded or renamed into place. The
 * kernel releases it on any death, so "can I take this lock?" is exactly
 * "is this stage dead?" -- no pid, no mtime, no grace period.
 *
 * The stage path is passed around as a plain string through publish and
 * finalize, so the descriptor is kept in this per-process registry keyed by
 * path, and released by the same helpers that remove the file. */
typedef struct stage_owner {
    char *stage_path;
    int lock_fd;
    struct stage_owner *next;
} stage_owner_t;

static stage_owner_t *g_stage_owners = NULL;
static atomic_flag g_stage_owners_spin = ATOMIC_FLAG_INIT;

static void stage_owners_lock(void) {
    while (atomic_flag_test_and_set_explicit(&g_stage_owners_spin, memory_order_acquire)) {}
}

static void stage_owners_unlock(void) {
    atomic_flag_clear_explicit(&g_stage_owners_spin, memory_order_release);
}

static char *stage_lock_sidecar_path(const char *stage_path) {
    static const char suffix[] = ".lock";
    size_t len = strlen(stage_path);
    if (len > SIZE_MAX - sizeof(suffix)) {
        return NULL;
    }
    char *sidecar = (char *)cbm_alloc(CBM_MEM_CLASS_OTHER, len + sizeof(suffix));
    if (!sidecar) {
        return NULL;
    }
    memcpy(sidecar, stage_path, len);
    memcpy(sidecar + len, suffix, sizeof(suffix));
    return sidecar;
}

int cbm_pipeline_stage_lock_hold(const char *stage_path) {
    if (!stage_path) {
        return -1;
    }
    char *sidecar = stage_lock_sidecar_path(stage_path);
    if (!sidecar) {
        return -1;
    }
    int fd = cbm_lockfile_open(sidecar, true);
    cbm_free(CBM_MEM_CLASS_OTHER, sidecar);
    return fd;
}

void cbm_pipeline_stage_lock_drop(const char *stage_path, int lock_fd) {
    if (!stage_path || lock_fd < 0) {
        return;
    }
    char *sidecar = stage_lock_sidecar_path(stage_path);
    /* Close before unlinking: Windows refuses to delete an open file. The
     * sidecar exists unlocked for that instant, but by every drop the stage
     * itself is already gone (discarded or renamed), so there is nothing a
     * sweeper could take from us. */
    cbm_lockfile_close(lock_fd);
    if (sidecar) {
        (void)cbm_unlink(sidecar);
        cbm_free(CBM_MEM_CLASS_OTHER, sidecar);
    }
}

/* Record an already-held stage lock in the per-process owner table, keyed by
 * path so publish/finalize/discard can release it later. On success the table
 * owns lock_fd; on failure the caller still does and must drop it.
 *
 * The lock must ALREADY be held: create_staging_path() takes it before the
 * stage's main file is created (so the file is never visible on disk without
 * its lock), then hands the descriptor here. Re-taking the lock in this helper
 * would self-conflict -- _SH_DENYRW denies a second
 * acquire of the same sidecar even from this same process. */
static bool stage_owner_adopt(const char *stage_path, int lock_fd) {
    stage_owner_t *owner = (stage_owner_t *)malloc(sizeof(*owner));
    char *path_copy = strdup(stage_path);
    if (!owner || !path_copy) {
        free(owner);
        free(path_copy);
        return false;
    }
    owner->stage_path = path_copy;
    owner->lock_fd = lock_fd;
    stage_owners_lock();
    owner->next = g_stage_owners;
    g_stage_owners = owner;
    stage_owners_unlock();
    return true;
}

/* Release ownership of a stage that no longer exists under this name. A path
 * this process never registered is a no-op. */
static void stage_owner_release(const char *stage_path) {
    if (!stage_path)
        return;
    stage_owner_t *found = NULL;
    stage_owners_lock();
    for (stage_owner_t **link = &g_stage_owners; *link; link = &(*link)->next) {
        if (strcmp((*link)->stage_path, stage_path) == 0) {
            found = *link;
            *link = found->next;
            break;
        }
    }
    stage_owners_unlock();
    if (!found)
        return;
    cbm_pipeline_stage_lock_drop(found->stage_path, found->lock_fd);
    free(found->stage_path);
    free(found);
}

/* Remove only owned stage files. */
static void remove_stage_files(const char *stage_path) {
    (void)cbm_unlink(stage_path);
    (void)cbm_remove_db_sidecars(stage_path);
}

void cbm_pipeline_discard_stage(const char *stage_path) {
    if (!stage_path)
        return;
    remove_stage_files(stage_path);
    stage_owner_release(stage_path);
}

typedef struct {
    bool quarantined;
    char backup_path[CBM_SZ_4K];
} cbm_replacement_prepare_t;

static int replacement_sidecar_path(char *out, size_t out_size, const char *base,
                                    const char *suffix) {
    int n = snprintf(out, out_size, "%s%s", base, suffix);
    return n > 0 && (size_t)n < out_size ? 0 : CBM_PIPELINE_PERSIST_FAILED;
}

static bool replacement_path_exists(const char *path) {
    cbm_path_info_t info;
    return cbm_path_info_utf8(path, &info) == 0;
}

static int rollback_quarantined_generation(const char *db_path,
                                           cbm_replacement_prepare_t *prepared) {
    if (!prepared || !prepared->quarantined) {
        return 0;
    }
    static const char *const suffixes[] = {"-wal", "-shm"};
    if (cbm_rename_noreplace(prepared->backup_path, db_path) != 0) {
        return CBM_PIPELINE_PERSIST_FAILED;
    }
    for (size_t i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); i++) {
        char source[CBM_SZ_4K];
        char destination[CBM_SZ_4K];
        if (replacement_sidecar_path(source, sizeof(source), prepared->backup_path, suffixes[i]) !=
                0 ||
            replacement_sidecar_path(destination, sizeof(destination), db_path, suffixes[i]) != 0) {
            return CBM_PIPELINE_PERSIST_FAILED;
        }
        if (replacement_path_exists(source) && cbm_rename_noreplace(source, destination) != 0) {
            return CBM_PIPELINE_PERSIST_FAILED;
        }
    }
    prepared->quarantined = false;
    prepared->backup_path[0] = '\0';
    return 0;
}

static int quarantine_existing_generation(const char *db_path,
                                          cbm_replacement_prepare_t *prepared) {
    if (!db_path || !prepared) {
        return CBM_PIPELINE_PERSIST_FAILED;
    }
    static const char *const suffixes[] = {"-wal", "-shm"};
    char candidate[CBM_SZ_4K];
    for (int attempt = 0; attempt < 10000; attempt++) {
        int n = attempt == 0
                    ? snprintf(candidate, sizeof(candidate), "%s.corrupt", db_path)
                    : snprintf(candidate, sizeof(candidate), "%s.corrupt.%d", db_path, attempt);
        if (n <= 0 || (size_t)n >= sizeof(candidate)) {
            return CBM_PIPELINE_PERSIST_FAILED;
        }
        bool available = !replacement_path_exists(candidate);
        for (size_t i = 0; available && i < sizeof(suffixes) / sizeof(suffixes[0]); i++) {
            char candidate_sidecar[CBM_SZ_4K];
            if (replacement_sidecar_path(candidate_sidecar, sizeof(candidate_sidecar), candidate,
                                         suffixes[i]) != 0) {
                return CBM_PIPELINE_PERSIST_FAILED;
            }
            available = !replacement_path_exists(candidate_sidecar);
        }
        if (!available) {
            continue;
        }
        if (cbm_rename_noreplace(db_path, candidate) != 0) {
            if (replacement_path_exists(candidate)) {
                continue;
            }
            return CBM_PIPELINE_PERSIST_FAILED;
        }

        snprintf(prepared->backup_path, sizeof(prepared->backup_path), "%s", candidate);
        prepared->quarantined = true;
        for (size_t i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); i++) {
            char source[CBM_SZ_4K];
            char destination[CBM_SZ_4K];
            if (replacement_sidecar_path(source, sizeof(source), db_path, suffixes[i]) != 0 ||
                replacement_sidecar_path(destination, sizeof(destination), candidate,
                                         suffixes[i]) != 0) {
                (void)rollback_quarantined_generation(db_path, prepared);
                return CBM_PIPELINE_PERSIST_FAILED;
            }
            if (replacement_path_exists(source) && cbm_rename_noreplace(source, destination) != 0) {
                (void)rollback_quarantined_generation(db_path, prepared);
                return CBM_PIPELINE_PERSIST_FAILED;
            }
        }
        return 0;
    }
    return CBM_PIPELINE_PERSIST_FAILED;
}

/* `quarantine_invalid` separates the two callers, which own very different
 * destinations. The publishing wrapper passes true: its destination is the
 * user's live database, and bytes that are not a readable database are the only
 * evidence of what went wrong, so they are moved aside rather than overwritten.
 * publish_generation passes false: its destination is a private staging file
 * this process created moments ago, so an unreadable one is our own debris --
 * parking that under a .corrupt name leaves a file in the database directory
 * that nothing ever collects and that no one can interpret. */
static int prepare_existing_generation_for_replace(const char *db_path,
                                                   cbm_replacement_prepare_t *prepared,
                                                   bool quarantine_invalid) {
    if (!prepared) {
        return CBM_PIPELINE_PERSIST_FAILED;
    }
    memset(prepared, 0, sizeof(*prepared));
    /* Every failure edge below logs before returning: a silent PERSIST_FAILED
     * surfaces to the user as "Pipeline failed. Check repo_path ..." -- blaming
     * a repo that indexed perfectly for a destination-side replacement fault. */
    cbm_path_info_t info;
    if (cbm_path_info_utf8(db_path, &info) == 0) {
        if (!info.is_regular || info.is_symlink) {
            cbm_log_error("finalize.prepare_failed", "reason", "destination_not_regular", "path",
                          db_path);
            return CBM_PIPELINE_PERSIST_FAILED;
        }
        int seal_rc = cbm_store_seal_existing_path_for_replace(db_path);
        if (seal_rc == CBM_STORE_NOT_FOUND) {
            if (!quarantine_invalid) {
                (void)cbm_unlink(db_path);
                if (cbm_remove_db_sidecars(db_path) != 0) {
                    cbm_log_error("finalize.prepare_failed", "reason",
                                  "invalid_destination_sidecar_cleanup", "path", db_path);
                    return CBM_PIPELINE_PERSIST_FAILED;
                }
                return 0;
            }
            return quarantine_existing_generation(db_path, prepared);
        }
        if (seal_rc != CBM_STORE_OK) {
            char seal_text[16];
            (void)snprintf(seal_text, sizeof(seal_text), "%d", seal_rc);
            cbm_log_error("finalize.prepare_failed", "reason", "seal_existing", "rc", seal_text,
                          "path", db_path);
            return CBM_PIPELINE_PERSIST_FAILED;
        }
    }
    if (cbm_remove_db_sidecars(db_path) != 0) {
        char errno_text[16];
        (void)snprintf(errno_text, sizeof(errno_text), "%d", errno);
        cbm_log_error("finalize.prepare_failed", "reason", "sidecar_cleanup", "errno", errno_text,
                      "path", db_path);
        return CBM_PIPELINE_PERSIST_FAILED;
    }
    return 0;
}

int cbm_pipeline_publish_generation(const cbm_pipeline_generation_t *generation) {
    if (!generation || !generation->gbuf || !generation->final_db_path || !generation->project ||
        generation->manifest_count < 0 ||
        (generation->manifest_count > 0 && !generation->manifest) ||
        generation->coverage_count < 0 ||
        (generation->coverage_count > 0 && !generation->coverage)) {
        return CBM_PIPELINE_PERSIST_FAILED;
    }
    if (generation->cancelled && atomic_load(generation->cancelled)) {
        return CBM_PIPELINE_ABORT_PRESERVE_DB;
    }

    /* The staging name must be unpredictable and created exclusively. It used
     * to be "<db>.stage.<pid>.<counter>", which any other process can compute
     * in advance; this path is then unlinked and written, so in a
     * world-writable database directory an attacker could land a symlink in
     * the window between the two and have us clobber the target. Sharing the
     * mkstemp-based helper the other staging site already uses closes that:
     * O_EXCL creation means we only ever write a file we made ourselves.
     *
     * The old unlink-first step goes with it. It existed to clear a leftover
     * file at a name we might reuse; a freshly minted name cannot collide,
     * and its sidecars cannot pre-exist either. */
    char *stage_path = create_staging_path(generation->final_db_path);
    if (!stage_path) {
        return CBM_PIPELINE_PERSIST_FAILED;
    }

    int dump_rc = cbm_gbuf_dump_to_sqlite(generation->gbuf, stage_path);
    if (dump_rc != 0) {
        cbm_pipeline_discard_stage(stage_path);
        free(stage_path);
        return CBM_PIPELINE_PERSIST_FAILED;
    }
#if defined(CBM_INCREMENTAL_TEST_API) && CBM_INCREMENTAL_TEST_API
    if (cbm_pipeline_persist_test_take_failure_after_stage_dump()) {
        cbm_pipeline_discard_stage(stage_path);
        free(stage_path);
        return CBM_PIPELINE_PERSIST_FAILED;
    }
#endif
    if (generation->cancelled && atomic_load(generation->cancelled)) {
        cbm_pipeline_discard_stage(stage_path);
        free(stage_path);
        return CBM_PIPELINE_ABORT_PRESERVE_DB;
    }

    return cbm_pipeline_publish_staged(stage_path, generation, true, false);
}

/* Complete and publish an already-materialized staging database: metadata
 * writes, FTS policy, integrity, seal, then the shared finalize leg. Takes
 * ownership of stage_path (frees it on every path). fts_wholesale selects
 * the dump path's delete-all-and-rebuild; the delta path passes false
 * because its patch step already wrote row-level FTS inserts for exactly
 * the nodes it created. */
int cbm_pipeline_publish_staged(char *stage_path, const cbm_pipeline_generation_t *generation,
                                bool fts_wholesale, bool destination_known_healthy) {
    struct timespec t_pub;
    cbm_clock_gettime(CLOCK_MONOTONIC, &t_pub);
    cbm_store_t *store = cbm_store_open_path(stage_path);
    if (!store) {
        cbm_pipeline_discard_stage(stage_path);
        free(stage_path);
        return CBM_PIPELINE_PERSIST_FAILED;
    }
    /* No synchronous=FULL for these writes (#1419): the stage is private until
     * the atomic rename and a crash discards it, so an fsync per WAL commit
     * protects nothing here. The store's NORMAL level is SQLite's
     * corruption-safe setting under WAL, and cbm_store_seal_for_atomic_publish()
     * raises this connection to FULL for the checkpoint that makes the
     * published file durable. */
    bool ok = cbm_store_delete_file_hashes(store, generation->project) == CBM_STORE_OK &&
              cbm_store_upsert_file_hash_batch(store, generation->manifest,
                                               generation->manifest_count) == CBM_STORE_OK;
    /* LSP surfaces belong to the generation: written inside the same staging
     * store, before the atomic rename, so graph and surface data can never
     * publish separately. The delete guards the incremental path, whose
     * staging DB starts as a copy of the previous generation. */
    /* surfaces_in_place: the delta patch already upserted exactly the
     * repaired files' rows and deleted the purged ones inside its own
     * transaction; rewriting every row here would be the single largest
     * block of a delta publish at scale. */
    if (ok && !generation->surfaces_in_place) {
        ok = cbm_store_delete_lsp_surfaces(store, generation->project) == CBM_STORE_OK &&
             cbm_store_upsert_lsp_surface_batch(store, generation->surface_rows,
                                                generation->surface_row_count) == CBM_STORE_OK;
    }
    if (ok) {
        ok = cbm_store_set_format_version(store, CBM_INDEX_FORMAT_VERSION) == CBM_STORE_OK;
    }

    cbm_log_info("publish.timing", "block", "writes", "elapsed_ms",
                 itoa_buf((int)elapsed_ms(t_pub)));
    cbm_clock_gettime(CLOCK_MONOTONIC, &t_pub);

    cbm_project_t project_info = {0};
    bool have_project_info =
        cbm_store_get_project(store, generation->project, &project_info) == CBM_STORE_OK;
    cbm_log_info("publish.timing", "block", "get_project", "elapsed_ms",
                 itoa_buf((int)elapsed_ms(t_pub)));
    cbm_clock_gettime(CLOCK_MONOTONIC, &t_pub);
    cbm_coverage_meta_t meta = generation->coverage_meta;
    meta.generation = have_project_info ? project_info.indexed_at : NULL;
    meta.coverage_version = CBM_SEMANTIC_INDEX_VERSION;
    meta.hash_records_complete = true;
    if (!have_project_info ||
        cbm_store_coverage_replace_ex(store, generation->project, generation->coverage,
                                      generation->coverage_count, &meta) != CBM_STORE_OK) {
        ok = false;
    }
    if (have_project_info) {
        cbm_project_free_fields(&project_info);
    }
    cbm_log_info("publish.timing", "block", "coverage_replace", "elapsed_ms",
                 itoa_buf((int)elapsed_ms(t_pub)));
    cbm_clock_gettime(CLOCK_MONOTONIC, &t_pub);
    /* The column list lives in cbm_store_fts_rebuild() alone — see the delta
     * merge, which must index the SAME columns or prose goes missing on the
     * warm path while a full reindex looks perfect. */
    if (fts_wholesale && cbm_store_fts_rebuild(store, NULL, 0) != CBM_STORE_OK) {
        ok = false;
    }
    cbm_log_info("publish.timing", "block", "fts", "elapsed_ms", itoa_buf((int)elapsed_ms(t_pub)));
    cbm_clock_gettime(CLOCK_MONOTONIC, &t_pub);
    /* This is the shared commit tail for complete rebuilds and isolated
     * deltas. Stamp only after every graph/metadata/FTS mutation: a fresh
     * staging file receives a new uid, while a cloned delta keeps its uid and
     * advances the mutation counter. A failure discards the private stage. */
    if (ok && cbm_store_generation_advance(store) != CBM_STORE_OK) {
        ok = false;
    }
    cbm_log_info("publish.timing", "block", "generation", "elapsed_ms",
                 itoa_buf((int)elapsed_ms(t_pub)));
    cbm_clock_gettime(CLOCK_MONOTONIC, &t_pub);
    if (ok && !cbm_store_check_integrity(store)) {
        ok = false;
    }
    cbm_log_info("publish.timing", "block", "integrity", "elapsed_ms",
                 itoa_buf((int)elapsed_ms(t_pub)));
    cbm_clock_gettime(CLOCK_MONOTONIC, &t_pub);
    if (ok && cbm_store_seal_for_atomic_publish(store) != CBM_STORE_OK) {
        ok = false;
    }
    cbm_log_info("publish.timing", "block", "seal", "elapsed_ms", itoa_buf((int)elapsed_ms(t_pub)));
    cbm_store_close(store);
    if (!ok) {
        cbm_pipeline_discard_stage(stage_path);
        free(stage_path);
        return CBM_PIPELINE_PERSIST_FAILED;
    }
    int fin_rc = cbm_pipeline_finalize_staged_generation(
        stage_path, generation->final_db_path, generation->cancelled, destination_known_healthy);
    free(stage_path);
    return fin_rc;
}

char *cbm_pipeline_create_staging_path(const char *final_path) {
    return create_staging_path(final_path);
}

/* Shared final leg of every publication, dump-built or delta-patched: the
 * staging file is complete and sealed; remove its sidecars, quarantine the
 * previous generation, and atomically rename. Owns discarding the stage on
 * every failure path. The store handle must already be CLOSED — sidecar
 * removal and rename act on the bare file. */
int cbm_pipeline_finalize_staged_generation(char *stage_path, const char *final_db_path,
                                            atomic_int *cancelled, bool destination_known_healthy) {
    struct timespec t_fin;
    cbm_clock_gettime(CLOCK_MONOTONIC, &t_fin);
    if (cbm_remove_db_sidecars(stage_path) != 0) {
        /* This returned PERSIST_FAILED with no log at all, which is how #1620
         * presented: every pass succeeded, the worker exited 0, no error-level
         * line was emitted anywhere, and the user was told "Pipeline failed.
         * Check repo_path exists and contains source files" — pointed at their
         * repository for a filesystem permission problem. A publish that fails
         * must say so. */
        char errno_text[16];
        (void)snprintf(errno_text, sizeof(errno_text), "%d", errno);
        cbm_log_error("finalize.sidecar_removal_failed", "errno", errno_text, "stage", stage_path);
        cbm_pipeline_discard_stage(stage_path);
        return CBM_PIPELINE_PERSIST_FAILED;
    }
    if (cancelled && atomic_load(cancelled)) {
        cbm_pipeline_discard_stage(stage_path);
        return CBM_PIPELINE_ABORT_PRESERVE_DB;
    }
    cbm_log_info("finalize.timing", "block", "stage_sidecars", "elapsed_ms",
                 itoa_buf((int)elapsed_ms(t_fin)));
    cbm_clock_gettime(CLOCK_MONOTONIC, &t_fin);
    cbm_replacement_prepare_t prepared = {0};
    /* destination_known_healthy: the delta route CLONED this same file and
     * ran complete transactions against the clone minutes ago -- reaching
     * this point is structural-health evidence, and the quick_check the
     * prepare would run is a full-database page scan (measured 35.5s on a
     * kernel-scale generation). A corrupt live DB can never take the delta
     * route: every earlier step fails it into the dump path, whose
     * finalize keeps the check and the quarantine semantics. Sidecars are
     * still removed either way: a replaced DB must never inherit the old
     * generation's WAL. */
    if (destination_known_healthy) {
        if (cbm_remove_db_sidecars(final_db_path) != 0) {
            char errno_text[16];
            (void)snprintf(errno_text, sizeof(errno_text), "%d", errno);
            cbm_log_error("finalize.prepare_failed", "reason", "healthy_sidecar_cleanup", "errno",
                          errno_text, "path", final_db_path);
            cbm_pipeline_discard_stage(stage_path);
            return CBM_PIPELINE_PERSIST_FAILED;
        }
    } else if (prepare_existing_generation_for_replace(final_db_path, &prepared, false) != 0) {
        cbm_pipeline_discard_stage(stage_path);
        return CBM_PIPELINE_PERSIST_FAILED;
    }
#if defined(CBM_INCREMENTAL_TEST_API) && CBM_INCREMENTAL_TEST_API
    if (cbm_pipeline_persist_test_take_cancel_after_destination_prepare() && cancelled) {
        atomic_store(cancelled, true);
    }
#endif
    if (cancelled && atomic_load(cancelled)) {
        int rollback_rc = rollback_quarantined_generation(final_db_path, &prepared);
        cbm_pipeline_discard_stage(stage_path);
        return rollback_rc == 0 ? CBM_PIPELINE_ABORT_PRESERVE_DB : CBM_PIPELINE_PERSIST_FAILED;
    }
    cbm_log_info("finalize.timing", "block", "prepare_live", "elapsed_ms",
                 itoa_buf((int)elapsed_ms(t_fin)));
    cbm_clock_gettime(CLOCK_MONOTONIC, &t_fin);
    if (cbm_rename_replace(stage_path, final_db_path) != 0) {
        char errno_text[16];
        (void)snprintf(errno_text, sizeof(errno_text), "%d", errno);
        cbm_log_error("finalize.rename_failed", "errno", errno_text, "stage", stage_path, "dest",
                      final_db_path);
        (void)rollback_quarantined_generation(final_db_path, &prepared);
        cbm_pipeline_discard_stage(stage_path);
        return CBM_PIPELINE_PERSIST_FAILED;
    }
    stage_owner_release(stage_path);
    cbm_log_info("finalize.timing", "block", "rename", "elapsed_ms",
                 itoa_buf((int)elapsed_ms(t_fin)));
    return 0;
}

static bool pipeline_unresolved_capture_complete(const cbm_pipeline_t *p,
                                                 bool coverage_rows_available) {
    return coverage_rows_available && !p->unresolved_capture_failed;
}

/* Dump graph to SQLite and persist file hashes for incremental indexing. */
typedef struct {
    cbm_pipeline_t *p;
    cbm_file_hash_t *manifest;
    int count;
    int rc;
} fresh_check_t;

static void *fresh_check_run(void *context) {
    fresh_check_t *check = context;
    check->rc = cbm_pipeline_build_fresh_semantic_manifest(check->p, check->p->project_name, &check->manifest,
                                                           &check->count);
    return NULL;
}

static int dump_and_persist_hashes(cbm_pipeline_t *p, const cbm_file_hash_t *baseline_manifest,
                                   int baseline_count, struct timespec *t) {
    cbm_clock_gettime(CLOCK_MONOTONIC, t);
    char *db_path = resolve_db_path(p);
    if (!db_path) {
        return CBM_NOT_FOUND;
    }
    char *db_dir = strdup(db_path);
    if (!db_dir) {
        free(db_path);
        return CBM_NOT_FOUND;
    }
    char *last_slash = strrchr(db_dir, '/');
    char *last_backslash = strrchr(db_dir, '\\');
    if (last_backslash && (!last_slash || last_backslash > last_slash)) {
        last_slash = last_backslash;
    }
    if (last_slash) {
        *last_slash = '\0';
        cbm_mkdir_p(db_dir, CBM_DIR_PERMS);
    }

#if defined(CBM_INCREMENTAL_TEST_API) && CBM_INCREMENTAL_TEST_API
    cbm_pipeline_persist_test_run_before_final_manifest();
#endif
    /* The sources are read once more while the stage is written; it is published only if they are the same. */
    fresh_check_t check = {.p = p};
    cbm_thread_t check_thread;
    bool checking = cbm_thread_create(&check_thread, CBM_WORKER_STACK_SIZE, fresh_check_run, &check) == 0;

    int cov_total =
        p->file_errors_count + p->excluded_count + p->ignored_count + p->unresolved_count;
    cbm_coverage_row_t *cov = NULL;
    int cov_count = 0;
    bool coverage_rows_available = cov_total == 0;
    if (cov_total > 0) {
        cov = malloc((size_t)cov_total * sizeof(*cov));
        if (cov) {
            coverage_rows_available = true;
            for (int i = 0; i < p->unresolved_count; i++) {
                cov[cov_count++] = p->unresolved_rows[i];
            }
            for (int i = 0; i < p->file_errors_count; i++) {
                cov[cov_count++] = (cbm_coverage_row_t){.rel_path = p->file_errors[i].path,
                                                        .kind = p->file_errors[i].phase,
                                                        .detail = p->file_errors[i].reason};
            }
            for (int i = 0; i < p->excluded_count; i++) {
                cov[cov_count++] = (cbm_coverage_row_t){.rel_path = p->excluded_dirs[i],
                                                        .kind = "not_indexed_dir",
                                                        .detail = "excluded subtree"};
            }
            for (int i = 0; i < p->ignored_count; i++) {
                cov[cov_count++] = (cbm_coverage_row_t){.rel_path = p->ignored_files[i].rel_path,
                                                        .kind = "not_indexed_file",
                                                        .detail = p->ignored_files[i].reason};
            }
        }
    }
    cbm_pipeline_generation_t generation = {
        .gbuf = p->gbuf,
        .final_db_path = db_path,
        .project = p->project_name,
        .cancelled = p->cancelled,
        .manifest = baseline_manifest,
        .manifest_count = baseline_count,
        .coverage = cov,
        .coverage_count = cov_count,
        .coverage_meta =
            {
                .index_mode = pipeline_mode_name(p->mode),
                .recording_status =
                    !coverage_rows_available
                        ? "unavailable"
                        : (p->ignored_total > p->ignored_count ? "truncated" : "complete"),
                .ignored_files_stored = p->ignored_count,
                .ignored_files_total = p->ignored_total,
                .coverage_version = CBM_SEMANTIC_INDEX_VERSION,
                .hash_records_complete = true,
                .unresolved_calls_complete =
                    pipeline_unresolved_capture_complete(p, coverage_rows_available),
                .indexed_checkout_sha = p->git_ctx.head_sha,
            },
        .surface_rows = p->surface_rows,
        .surface_row_count = p->surface_row_count,
    };

    free(db_dir);
    /* Capture committed counts BEFORE the dump. cbm_gbuf_dump_to_sqlite calls
     * release_gbuf_indexes(), which frees node_by_qn (graph_buffer.c), after
     * which cbm_gbuf_node_count() returns 0. Reading these post-dump left
     * committed_nodes at 0, so the #334 plausibility gate never fired. */
    if (p->before_dump_hook) {
        p->before_dump_hook(p->gbuf, p->before_dump_hook_ctx);
    }
    p->committed_nodes = cbm_gbuf_node_count(p->gbuf);
    p->committed_edges = cbm_gbuf_edge_count(p->gbuf);
    int rc = cbm_pipeline_publish_generation(&generation);
    free(cov);
    if (checking) {
        cbm_thread_join(&check_thread);
    } else {
        fresh_check_run(&check);
    }
    bool same = check.rc == 0 && cbm_pipeline_semantic_manifests_equal(baseline_manifest, baseline_count,
                                                                       check.manifest, check.count);
    cbm_pipeline_free_semantic_manifest(check.manifest, check.count);
    if (rc == 0 && !same) {
        if (check.rc != 0) {
            cbm_log_error("pipeline.err", "phase", "semantic_manifest");
        } else {
            cbm_log_warn("pipeline.abort", "reason", "semantic_inputs_changed");
        }
        free(db_path);
        return CBM_PIPELINE_ABORT_PRESERVE_DB;
    }
    if (rc != 0) {
        /* db_path is this function's strdup (resolve_db_path); every return
         * must release it. LSan on the Linux leg caught exactly this pair of
         * exits leaking. */
        free(db_path);
        return rc;
    }
    cbm_log_info("pass.timing", "pass", "dump_and_persist", "elapsed_ms",
                 itoa_buf((int)elapsed_ms(*t)), "files", itoa_buf(baseline_count));
    pipeline_phase_mark("dump_and_persist");
    if (p->ignored_total > p->ignored_count) {
        cbm_log_warn("index.ignored_capped", "stored", itoa_buf(p->ignored_count), "total",
                     itoa_buf(p->ignored_total));
    }

    free(db_path);
    return 0;
}

/* ── Pipeline run ────────────────────────────────────────────────── */

static int run_post_extraction(cbm_pipeline_t *p, const cbm_file_hash_t *baseline_manifest,
                               int baseline_count) {
#if defined(CBM_INCREMENTAL_TEST_API) && CBM_INCREMENTAL_TEST_API
    if (cbm_pipeline_persist_test_take_cancel_after_predump()) {
        atomic_store(p->cancelled, 1);
    }
#endif

    if (check_cancel(p)) {
        return CBM_PIPELINE_ABORT_PRESERVE_DB;
    }

    struct timespec t;
    CBM_PROF_START(t_dump);
    int rc = dump_and_persist_hashes(p, baseline_manifest, baseline_count, &t);
    CBM_PROF_END("pipeline", "4_dump_and_persist", t_dump);
    return rc;
}

#define MIN_FILES_FOR_PARALLEL 50

/* Run structure + extraction passes (parallel or sequential). */
static int run_structure_and_extraction(cbm_pipeline_t *p, cbm_pipeline_ctx_t *ctx,
                                        const cbm_file_info_t *files, int file_count) {
    struct timespec t;
    cbm_clock_gettime(CLOCK_MONOTONIC, &t);
    CBM_PROF_START(t_struct);
    /* The stem collisions decide Folder QNs. */
    cbm_stem_marks_t marks;
    cbm_stem_marks_init(&marks, p->project_name, files, file_count);
    pass_structure(p, &marks, files, file_count);
    cbm_stem_marks_free(&marks);
    CBM_PROF_END_N("pipeline", "pass_structure", t_struct, file_count);
    cbm_log_info("pass.timing", "pass", "structure", "elapsed_ms", itoa_buf((int)elapsed_ms(t)));
    pipeline_phase_mark("structure");
    if (check_cancel(p)) {
        return CBM_NOT_FOUND;
    }

    int worker_count = cbm_pipeline_worker_count(p);
    CBM_PROF_START(t_extract_total);
    int rc = (worker_count > SKIP_ONE && file_count > MIN_FILES_FOR_PARALLEL)
                 ? run_parallel_pipeline(p, ctx, files, file_count, worker_count, &t)
                 : run_sequential_pipeline(p, ctx, files, file_count, &t);
    CBM_PROF_END_N("pipeline", "2_extraction_total", t_extract_total, file_count);
    if (rc == CBM_PIPELINE_ABORT_PRESERVE_DB) {
        return rc;
    }
    if (check_cancel(p)) {
        return CBM_NOT_FOUND;
    }
    return rc;
}

static int cbm_pipeline_run_staged(cbm_pipeline_t *p) {
    if (!p) {
        return CBM_NOT_FOUND;
    }

    CBM_PROF_START(t_pipeline_total);
    struct timespec t0;
    cbm_clock_gettime(CLOCK_MONOTONIC, &t0);
    CBMHashTable *indexed_files = NULL;
    cbm_file_hash_t *baseline_manifest = NULL;
    int baseline_count = 0;
    char **requested_excluded_dirs = NULL;
    int requested_excluded_count = 0;
    cbm_ignored_file_t *requested_ignored_files = NULL;
    int requested_ignored_count = 0;
    int requested_ignored_total = 0;
    bool restore_requested_discovery = false;

    p->mode = p->requested_mode;
    cbm_log_debug("pipeline.setup", "step", "coverage");
    bool mode_promoted = promote_mode_to_existing_coverage(p);

    /* cbm_pipeline_new() may precede the actual run by an arbitrary interval.
     * Refresh once here, then use this exact snapshot for both Branch graph
     * construction and the baseline semantic manifest. */
    cbm_log_debug("pipeline.setup", "step", "git_context");
    if (pipeline_refresh_git_context(p) != 0) {
        return CBM_NOT_FOUND;
    }

    /* C/C++ #define Macro nodes (#375) dominate extraction on macro-dense repos
     * (≈49% of nodes on the Linux kernel), so gate them to full mode — moderate
     * and fast skip them entirely. Set before any extraction dispatch. */
    cbm_set_macro_extraction(p->mode == CBM_MODE_FULL);

    /* The user-defined extension overrides of this run. */
    cbm_log_debug("pipeline.setup", "step", "userconfig");
    CBM_PROF_START(t_userconfig);
    p->userconfig = cbm_userconfig_load(p->repo_path);
    cbm_set_user_lang_config(p->userconfig);
    CBM_PROF_END("pipeline", "0_userconfig_load", t_userconfig);

    /* Phase 1: Discover files */
    cbm_log_debug("pipeline.setup", "step", "discover");
    CBM_PROF_START(t_discover);
    cbm_file_info_t *files = NULL;
    int file_count = 0;
    /* Capture skipped subtrees on the pipeline so the MCP layer can report
     * which directories were excluded (#411), plus the individually-ignored
     * files (#963 "purposely not indexed"). Replace any prior lists (e.g. a
     * re-run on the same pipeline) to avoid leaking the previous ones. */
    cbm_discover_free_excluded(p->excluded_dirs, p->excluded_count);
    p->excluded_dirs = NULL;
    p->excluded_count = 0;
    cbm_discover_free_ignored(p->ignored_files, p->ignored_count);
    p->ignored_files = NULL;
    p->ignored_count = 0;
    p->ignored_total = 0;
    int rc = cbm_pipeline_discover(p, p->requested_mode, &files, &file_count, &p->excluded_dirs,
                                   &p->excluded_count, &p->ignored_files, &p->ignored_count,
                                   &p->ignored_total);
    report_bad_files(p);
    if (rc != 0) {
        cbm_log_error("pipeline.err", "phase", "discover", "rc", itoa_buf(rc));
    }
    CBM_PROF_END_N("pipeline", "1_discover", t_discover, file_count);
    cbm_log_info("pipeline.discover", "files", itoa_buf(file_count), "elapsed_ms",
                 itoa_buf((int)elapsed_ms(t0)));
    if (rc != 0 || check_cancel(p)) {
        rc = CBM_NOT_FOUND;
        goto cleanup;
    }

    /* Snapshot every semantic input once before routing/extraction. The same
     * bytes drive exact no-op comparison and are checked against a fresh
     * rediscovery immediately before any replacement is published. */
    rc = mode_promoted
             ? cbm_pipeline_build_fresh_semantic_manifest(p, p->project_name, &baseline_manifest,
                                                          &baseline_count)
             : cbm_pipeline_build_semantic_manifest(p, p->project_name, p->repo_path, files,
                                                    file_count, p->excluded_dirs, p->excluded_count,
                                                    &p->git_ctx, p->userconfig, &baseline_manifest,
                                                    &baseline_count);
    if (rc != 0) {
        rc = CBM_PIPELINE_ABORT_PRESERVE_DB;
        goto cleanup;
    }

    /* Check for existing DB → try incremental or delete for reindex */
    rc = try_incremental_or_delete_db(p, files, file_count, baseline_manifest, baseline_count,
                                      mode_promoted);
    if (rc == CBM_PIPELINE_ABORT_PRESERVE_DB || rc == CBM_PIPELINE_PERSIST_FAILED) {
        goto cleanup;
    }
    if (rc >= 0) {
        goto cleanup;
    }
    if (rc != CBM_PIPELINE_FORCE_FULL_REINDEX) {
        goto cleanup;
    }

    /* A changed downgrade rebuilds the complete graph at the stored effective
     * mode. Keep the requested discovery lists to report the caller's scope. */
    if (mode_promoted) {
        cbm_discover_free(files, file_count);
        files = NULL;
        file_count = 0;

        requested_excluded_dirs = p->excluded_dirs;
        requested_excluded_count = p->excluded_count;
        requested_ignored_files = p->ignored_files;
        requested_ignored_count = p->ignored_count;
        requested_ignored_total = p->ignored_total;
        restore_requested_discovery = true;

        p->excluded_dirs = NULL;
        p->excluded_count = 0;
        p->ignored_files = NULL;
        p->ignored_count = 0;
        p->ignored_total = 0;

        rc = cbm_pipeline_discover(p, p->mode, &files, &file_count, &p->excluded_dirs,
                                   &p->excluded_count, &p->ignored_files, &p->ignored_count,
                                   &p->ignored_total);
        cbm_log_info("pipeline.rediscover", "requested_mode", pipeline_mode_name(p->requested_mode),
                     "effective_mode", pipeline_mode_name(p->mode), "files", itoa_buf(file_count));
        if (rc != 0 || check_cancel(p)) {
            rc = CBM_NOT_FOUND;
            goto cleanup;
        }
    }
    cbm_log_info("pipeline.route", "path", "full");

    /* Phase 2: Create graph buffer and registry */
    p->gbuf = cbm_gbuf_new(p->project_name, p->repo_path);
    p->registry = cbm_registry_new();
    indexed_files = cbm_pipeline_indexed_files_new(files, file_count);
    if (!indexed_files) {
        rc = CBM_NOT_FOUND;
        goto cleanup;
    }

    /* Build shared context for pass functions */
    cbm_pipeline_ctx_t ctx = {
        .project_name = p->project_name,
        .repo_path = p->repo_path,
        .indexed_files = indexed_files,
        .gbuf = p->gbuf,
        .registry = p->registry,
        .cancelled = p->cancelled,
        .pipeline = p, /* so passes can record per-file skips (Track B) */
        .mode = (int)p->mode,
        .excluded_dirs = p->excluded_dirs,
        .excluded_count = p->excluded_count,
    };

    rc = run_structure_and_extraction(p, &ctx, files, file_count);
    if (rc != 0) {
        goto cleanup;
    }

    rc = run_post_extraction(p, baseline_manifest, baseline_count);
    if (rc != 0) {
        goto cleanup;
    }

    cbm_log_info("pipeline.done", "nodes", itoa_buf(p->committed_nodes), "edges",
                 itoa_buf(p->committed_edges), "elapsed_ms", itoa_buf((int)elapsed_ms(t0)));
    CBM_PROF_END("pipeline", "TOTAL", t_pipeline_total);

cleanup:
    cbm_pkgmap_free(cbm_pipeline_get_pkgmap());
    cbm_pipeline_set_pkgmap(NULL);
    cbm_pipeline_namespace_map_free(cbm_pipeline_get_nsmap());
    cbm_pipeline_set_nsmap(NULL);
    cbm_discover_free(files, file_count);
    cbm_pipeline_free_semantic_manifest(baseline_manifest, baseline_count);
    cbm_gbuf_free(p->gbuf);
    p->gbuf = NULL;
    cbm_registry_free(p->registry);
    p->registry = NULL;
    cbm_ht_free(indexed_files); /* keys borrowed from files */
    if (restore_requested_discovery) {
        cbm_discover_free_excluded(p->excluded_dirs, p->excluded_count);
        cbm_discover_free_ignored(p->ignored_files, p->ignored_count);
        p->excluded_dirs = requested_excluded_dirs;
        p->excluded_count = requested_excluded_count;
        p->ignored_files = requested_ignored_files;
        p->ignored_count = requested_ignored_count;
        p->ignored_total = requested_ignored_total;
    }
    /* Workers have joined. */
    pipeline_release_userconfig(p);
    return rc;
}

static bool ensure_db_parent(const char *path) {
    if (!path) {
        return false;
    }
    char *dir = strdup(path);
    if (!dir) {
        return false;
    }
    char *slash = strrchr(dir, '/');
    char *backslash = strrchr(dir, '\\');
    if (backslash && (!slash || backslash > slash)) {
        slash = backslash;
    }
    if (!slash) {
        free(dir);
        return true;
    }
    *slash = '\0';
    bool ok = dir[0] == '\0' || cbm_mkdir_p(dir, CBM_DIR_PERMS);
    free(dir);
    return ok;
}

/* Length of the path a stage was minted for: the input itself unless its
 * basename has exactly the minted shape "<name>.stage.<6 alphanumerics>", in
 * which case the root is <name>. The outer run rewrites the pipeline's db_path
 * to its stage, so the inner publication (dump and delta clone) used to mint
 * ITS stage from that stage: <db>.stage.A.stage.B, with -wal/-shm beside it
 * (#1839). Minting from the root keeps every generation's stage a sibling of
 * the live database. Only the exact minted shape is recognised: a database
 * named "x.stage.y.db" is not a stage and keeps its full name. */
enum { CBM_STAGE_SUFFIX_RANDOM_CHARS = 6 };
static const char cbm_stage_marker[] = ".stage.";

static bool stage_suffix_at(const char *tail) {
    if (strncmp(tail, cbm_stage_marker, sizeof(cbm_stage_marker) - 1) != 0) {
        return false;
    }
    const char *random = tail + sizeof(cbm_stage_marker) - 1;
    for (int i = 0; i < CBM_STAGE_SUFFIX_RANDOM_CHARS; i++) {
        if (!isalnum((unsigned char)random[i])) {
            return false;
        }
    }
    return random[CBM_STAGE_SUFFIX_RANDOM_CHARS] == '\0';
}

static size_t stage_root_length(const char *path) {
    size_t len = strlen(path);
    const size_t suffix_len = sizeof(cbm_stage_marker) - 1 + CBM_STAGE_SUFFIX_RANDOM_CHARS;
    if (len <= suffix_len) {
        return len;
    }
    size_t root_len = len - suffix_len;
    /* The marker must sit inside the basename, never span a separator. */
    for (size_t i = root_len; i < len; i++) {
        if (path[i] == '/' || path[i] == '\\') {
            return len;
        }
    }
    return stage_suffix_at(path + root_len) ? root_len : len;
}

static char *stage_allocate_template(const char *final_path) {
    if (!final_path)
        return NULL;
    static const char suffix[] = ".stage.XXXXXX";
    size_t final_len = stage_root_length(final_path);
    if (final_len > SIZE_MAX - sizeof(suffix))
        return NULL;
    if (final_len + sizeof(suffix) > CBM_SZ_4K)
        return NULL;
    char *path = malloc(CBM_SZ_4K);
    if (path) {
        memcpy(path, final_path, final_len);
        memcpy(path + final_len, suffix, sizeof(suffix));
    }
    return path;
}

static int stage_abandon_creation(const char *path, int fd) {
    cbm_pipeline_stage_lock_drop(path, fd);
    (void)cbm_unlink(path);
    return -1;
}

/* 1: adopted; 0: collision/retry; -1: stop. Lock precedes O_EXCL visibility. */
static int stage_create_attempt(char *path, char *random_at) {
    unsigned char random[CBM_STAGE_SUFFIX_RANDOM_CHARS];
    if (!cbm_secure_random(random, sizeof(random))) {
        errno = EIO;
        return -1;
    }
    static const char alphabet[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    for (size_t i = 0; i < sizeof(random); i++)
        random_at[i] = alphabet[random[i] % (sizeof(alphabet) - 1)];
    errno = 0;
    int fd = cbm_pipeline_stage_lock_hold(path);
    if (fd < 0) {
        return 0;
    }
    FILE *file = cbm_fopen(path, "wbx");
    if (!file) {
        cbm_pipeline_stage_lock_drop(path, fd);
        return 0;
    }
    (void)fclose(file);
#if defined(CBM_INCREMENTAL_TEST_API) && CBM_INCREMENTAL_TEST_API
    cbm_pipeline_persist_test_run_after_stage_created();
#endif
    if (!stage_owner_adopt(path, fd))
        return stage_abandon_creation(path, fd);
    return 1;
}

static char *create_staging_path(const char *final_path) {
    char *path = stage_allocate_template(final_path);
    if (!path)
        return NULL;
    char *random_at = path + stage_root_length(final_path) + sizeof(cbm_stage_marker) - 1;
    for (int attempt = 0; attempt < 128; attempt++) {
        int rc = stage_create_attempt(path, random_at);
        if (rc > 0)
            return path;
        if (rc < 0) {
            free(path);
            return NULL;
        }
    }
    char errno_text[16];
    (void)snprintf(errno_text, sizeof(errno_text), "%d", errno);
    cbm_log_warn("pipeline.stage", "action", "lock_failed", "errno", errno_text, "path", path);
    free(path);
    errno = EEXIST;
    return NULL;
}

/* A backup-failed destination may still have the only recoverable WAL or
 * rollback journal. Publication may replace its main file only when no
 * sidecar exists; otherwise fail without mutating the old generation. */
static bool db_sidecars_absent(const char *db_path) {
    if (!db_path || !db_path[0]) {
        return false;
    }
    enum { SIDECAR_PATH_MAX = 4096 };
    char side[SIDECAR_PATH_MAX];
    if (strlen(db_path) > sizeof(side) - sizeof("-journal")) {
        return false;
    }
    static const char *const suffixes[] = {"-wal", "-shm", "-journal"};
    for (size_t i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); i++) {
        int n = snprintf(side, sizeof(side), "%s%s", db_path, suffixes[i]);
        if (n <= 0 || (size_t)n >= sizeof(side)) {
            return false;
        }
        struct stat side_st;
        if (stat(side, &side_st) == 0 || errno != ENOENT) {
            return false;
        }
    }
    return true;
}

/* Ready the real destination to receive the staged generation. Returns 0, or a
 * CBM_PIPELINE_* code the caller propagates.
 *
 * `prepared` records whether the previous destination was moved aside, so a
 * failed rename can put it back. It is zeroed here and is only meaningful on a
 * 0 return. */
static int prepare_publish_destination(const char *final_path, bool final_existed,
                                       bool backup_succeeded, cbm_replacement_prepare_t *prepared) {
    memset(prepared, 0, sizeof(*prepared));
    struct stat current_st;
    bool final_exists_now = stat(final_path, &current_st) == 0;
    if (final_exists_now != final_existed) {
        /* The destination appeared or vanished while we were indexing. Someone
         * else owns it now; leave whatever is there alone. */
        return CBM_PIPELINE_ABORT_PRESERVE_DB;
    }
    if (!final_exists_now) {
        /* A crashed generation can leave sidecars without a main file. */
        return cbm_remove_db_sidecars(final_path) == 0 ? 0 : CBM_PIPELINE_PERSIST_FAILED;
    }
    if (!backup_succeeded) {
        /* Sidecars alongside an un-copyable destination may hold the only
         * committed pages; refuse rather than drop them. */
        if (!db_sidecars_absent(final_path)) {
            cbm_log_error("pipeline.err", "phase", "publish", "reason",
                          "backup_failed_sidecars_preserved", "path", final_path);
            return CBM_PIPELINE_PERSIST_FAILED;
        }
        /* The destination could not be copied. If it is not a readable SQLite
         * database it is corrupt, and the publishing rename would destroy the
         * only copy of those bytes -- so move it aside under a fresh .corrupt
         * name first, never overwriting an earlier quarantine. A destination
         * that IS valid (the backup failed for some other reason) is sealed and
         * replaced as usual, never renamed away. */
        return prepare_existing_generation_for_replace(final_path, prepared, true);
    }
    return cbm_store_prepare_path_for_replace(final_path) == CBM_STORE_OK &&
                   cbm_remove_db_sidecars(final_path) == 0
               ? 0
               : CBM_PIPELINE_PERSIST_FAILED;
}

static int seal_staging_db(const char *staging_path) {
    cbm_store_t *store = cbm_store_open_path(staging_path);
    if (!store) {
        return CBM_NOT_FOUND;
    }
    int rc =
        cbm_store_check_integrity(store) && cbm_store_prepare_for_publish(store) == CBM_STORE_OK
            ? 0
            : CBM_NOT_FOUND;
    cbm_store_close(store);
    if (rc == 0 && cbm_remove_db_sidecars(staging_path) != 0) {
        rc = CBM_NOT_FOUND;
    }
    return rc;
}

/* ── Orphan sweep (#1839) ────────────────────────────────────────
 *
 * Nothing on the worker-death path ever cleaned a stage up, so the sweep
 * runs at the start of every run, before this run mints its own stage. It
 * considers ONLY names of the exact minted shape for THIS database --
 * "<basename>.stage.<6 alphanumerics>" plus that stage's -wal/-shm/-journal
 * and .lock sidecars -- never the live database, a quarantined .corrupt, or
 * another project's files. A stage is removed when its ownership lock can be
 * taken (its writer is dead, or the stage predates ownership) and kept when
 * a live writer holds the lock. The pre-ownership case is the one honest
 * gap: a stage an OLDER binary is still writing against this database has
 * no lock and is swept; that writer's final rename then fails and it
 * discards. The live database is never named here on either path. */

static const char *const cbm_stage_sidecar_tails[] = {"", "-wal", "-shm", "-journal", ".lock"};

/* If `name` is "<base>.stage.<6 alphanumerics><known tail>", return the
 * length of the stage name proper (without the tail); 0 otherwise. */
static size_t stage_entry_stage_length(const char *name, const char *base, size_t base_len);

/* The same test with the base taken from the name itself, so a sweep reclaims
 * stages belonging to ANY project in this cache directory.
 *
 * Why it must not be per-project: a run killed outright (OOM killer, SIGKILL)
 * cleans nothing up, and until 2026-09-18 its staging database was only removed
 * when THAT project was indexed again — a kernel index killed once left 15 GB
 * parked until someone re-indexed the kernel, and forever if nobody did. The
 * per-stage lock probe still decides safety, so a live writer's stage is kept
 * whichever project it belongs to. */
static size_t stage_entry_stage_length_any_base(const char *name) {
    const char *marker = strstr(name, cbm_stage_marker);
    if (!marker) {
        return 0;
    }
    return stage_entry_stage_length(name, name, (size_t)(marker - name));
}

static size_t stage_entry_stage_length(const char *name, const char *base, size_t base_len) {
    if (strncmp(name, base, base_len) != 0) {
        return 0;
    }
    const char *at = name + base_len;
    if (strncmp(at, cbm_stage_marker, sizeof(cbm_stage_marker) - 1) != 0) {
        return 0;
    }
    at += sizeof(cbm_stage_marker) - 1;
    for (int i = 0; i < CBM_STAGE_SUFFIX_RANDOM_CHARS; i++) {
        /* NUL is not alphanumeric, so a short name fails here too. */
        if (!isalnum((unsigned char)at[i])) {
            return 0;
        }
    }
    at += CBM_STAGE_SUFFIX_RANDOM_CHARS;
    for (size_t i = 0; i < sizeof(cbm_stage_sidecar_tails) / sizeof(cbm_stage_sidecar_tails[0]);
         i++) {
        if (strcmp(at, cbm_stage_sidecar_tails[i]) == 0) {
            return (size_t)(at - name);
        }
    }
    return 0;
}

typedef struct {
    char **names;
    int count;
    int cap;
} stage_name_list_t;

/* Add a stage name once, however many of its files were listed. */
static void stage_name_list_add(stage_name_list_t *list, const char *name, size_t len) {
    for (int i = 0; i < list->count; i++) {
        if (strlen(list->names[i]) == len && strncmp(list->names[i], name, len) == 0) {
            return;
        }
    }
    if (list->count == list->cap) {
        int cap = list->cap ? list->cap * 2 : 8;
        char **grown = (char **)realloc(list->names, (size_t)cap * sizeof(*grown));
        if (!grown) {
            return;
        }
        list->names = grown;
        list->cap = cap;
    }
    char *copy = (char *)malloc(len + 1);
    if (!copy) {
        return;
    }
    memcpy(copy, name, len);
    copy[len] = '\0';
    list->names[list->count++] = copy;
}

static int64_t stage_bytes_on_disk(const char *stage_path) {
    static const char *const files[] = {"", "-wal", "-shm", "-journal"};
    int64_t total = 0;
    char side[CBM_SZ_4K];
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        int n = snprintf(side, sizeof(side), "%s%s", stage_path, files[i]);
        if (n <= 0 || (size_t)n >= sizeof(side)) {
            continue;
        }
        cbm_path_info_t info;
        if (cbm_path_info_utf8(side, &info) == CBM_PATH_INFO_OK && info.is_regular) {
            total += info.size;
        }
    }
    return total;
}

static void sweep_one_stage(const char *stage_path) {
    char *sidecar = stage_lock_sidecar_path(stage_path);
    if (!sidecar) {
        return;
    }
    errno = 0;
    int lock_fd = cbm_lockfile_open(sidecar, false);
    int probe_errno = errno;
    cbm_free(CBM_MEM_CLASS_OTHER, sidecar);
    if (lock_fd < 0 && probe_errno != ENOENT) {
        bool live = probe_errno == EAGAIN || probe_errno == EACCES;
        if (live) {
            cbm_log_info("pipeline.stage", "action", "orphan_kept", "reason", "live_writer", "path",
                         stage_path);
            return;
        }
        char errno_text[16];
        (void)snprintf(errno_text, sizeof(errno_text), "%d", probe_errno);
        cbm_log_warn("pipeline.stage", "action", "orphan_kept", "reason", "lock_probe_failed",
                     "errno", errno_text, "path", stage_path);
        return;
    }
    /* No owner: absent sidecar (an ENOENT probe) or a lock the kernel released
     * with its writer. Ours now, from the lock down.
     *
     * The absent-sidecar (ENOENT) case is exactly a pre-lock-era orphan: a
     * stage an OLDER binary minted with no sidecar at all (#1839 pins that
     * these ARE swept). It is NOT an in-flight stage of a current run: since
     * create_staging_path() now takes the sidecar lock BEFORE the stage's main
     * file becomes visible on disk, a live stage always has its sidecar, so a
     * concurrent sweep landing here for one would instead find the lock held
     * above and keep it. Removing on ENOENT therefore reclaims genuine orphans
     * without ever deleting a live stage (the create->register race behind
     * #2111's windows-guards red is closed at the source). */
    int64_t bytes = stage_bytes_on_disk(stage_path);
    remove_stage_files(stage_path);
    if (lock_fd >= 0) {
        cbm_pipeline_stage_lock_drop(stage_path, lock_fd);
    }
    char bytes_text[32];
    (void)snprintf(bytes_text, sizeof(bytes_text), "%lld", (long long)bytes);
    cbm_log_info("pipeline.stage", "action", "orphan_removed", "bytes", bytes_text, "path",
                 stage_path);
}

static void sweep_orphan_stages(const char *final_path) {
    /* Directory part INCLUDING its trailing separator, so the stage paths
     * are joined exactly as the final path was spelled. */
    size_t prefix_len = 0;
    for (const char *c = final_path; *c; c++) {
        if (*c == '/' || *c == '\\') {
            prefix_len = (size_t)(c - final_path) + 1;
        }
    }
    const char *base = final_path + prefix_len;
    size_t base_len = strlen(base);
    if (base_len == 0) {
        return;
    }
    char *dir_path = prefix_len ? (char *)malloc(prefix_len + 1) : strdup(".");
    if (!dir_path) {
        return;
    }
    if (prefix_len) {
        memcpy(dir_path, final_path, prefix_len);
        dir_path[prefix_len] = '\0';
    }
    cbm_dir_t *dir = cbm_opendir(dir_path);
    if (!dir) {
        free(dir_path);
        return;
    }
    stage_name_list_t list = {0};
    cbm_dirent_t *entry;
    while ((entry = cbm_readdir(dir)) != NULL) {
        /* Any project's orphan, not just this one's: see
         * stage_entry_stage_length_any_base. `base` still anchors the log line
         * and the path rebuild below. */
        size_t stage_len = stage_entry_stage_length_any_base(entry->name);
        if (stage_len) {
            stage_name_list_add(&list, entry->name, stage_len);
        }
    }
    cbm_closedir(dir);
    for (int i = 0; i < list.count; i++) {
        size_t name_len = strlen(list.names[i]);
        char *stage_path = (char *)malloc(prefix_len + name_len + 1);
        if (stage_path) {
            memcpy(stage_path, final_path, prefix_len);
            memcpy(stage_path + prefix_len, list.names[i], name_len + 1);
            sweep_one_stage(stage_path);
            free(stage_path);
        }
        free(list.names[i]);
    }
    free(list.names);
    free(dir_path);
}

/* End a run whose exact no-op was proven on the live generation. Nothing was
 * staged, so nothing is sealed or renamed and the live database stays the
 * current generation. */
static int finish_live_noop(const char *final_path) {
    struct stat final_st;
    /* The destination vanished during the run: someone else owns it. */
    return stat(final_path, &final_st) == 0 ? 0 : CBM_PIPELINE_ABORT_PRESERVE_DB;
}

int cbm_pipeline_run(cbm_pipeline_t *p) {
    /* Per-index attribution: peaks and phase totals are about THIS index, not
     * the process history, so they start clean here. The first mark opens
     * the labelled path; every pass.timing site below closes a phase. */
    cbm_mem_class_reset_peaks();
    if (!p) {
        return CBM_NOT_FOUND;
    }
    /* Debug-level setup markers up to discovery, the first info line: a run
     * that stops before it is named by the last step printed. */
    cbm_log_debug("pipeline.setup", "step", "stage");
    char *final_path = resolve_db_path(p);
    if (!final_path || !ensure_db_parent(final_path)) {
        free(final_path);
        return CBM_NOT_FOUND;
    }
    struct stat final_st;
    bool final_existed = stat(final_path, &final_st) == 0;
    sweep_orphan_stages(final_path);
    char *staging_path = create_staging_path(final_path);
    if (!staging_path) {
        free(final_path);
        return CBM_NOT_FOUND;
    }

    /* The existing generation is copied into the stage only when routing
     * needs a copy (materialize_stage_backup): an exact no-op is proven on
     * the live generation and copies nothing -- on a kernel-scale index the
     * copy alone was a 19 GB write per unchanged re-index. */
    p->final_existed = final_existed;
    p->existing_generation = final_existed;
    char *configured_db_path = p->db_path;
    p->db_path = strdup(staging_path);
    if (!p->db_path) {
        p->db_path = configured_db_path;
        cbm_pipeline_discard_stage(staging_path);
        free(staging_path);
        free(final_path);
        return CBM_NOT_FOUND;
    }
    p->stage_backup_pending = final_existed;
    p->backup_succeeded = false;
    p->live_noop = false;
    p->live_db_path = final_path;
    cbm_log_debug("pipeline.setup", "step", "staged");
    int rc = cbm_pipeline_run_staged(p);
    free(p->db_path);
    p->db_path = configured_db_path;
    bool backup_succeeded = p->backup_succeeded;
    bool live_noop = p->live_noop;
    p->stage_backup_pending = false;
    p->live_noop = false;
    p->live_db_path = NULL;

    /* Report WHY the run stopped. Everything below happens before the final
     * rename, so the live database is still the previous generation and an
     * abort is genuinely non-destructive -- a caller that cannot tell an
     * aborted run from a failed persist cannot tell whether its data survived.
     * The staging file is discarded on every one of these paths. */
    if (rc != 0) {
        cbm_pipeline_discard_stage(staging_path);
        free(staging_path);
        free(final_path);
        return rc;
    }
    /* A cancelled run and a live no-op both end here without publishing:
     * the stage placeholder is discarded, and only the no-op goes on to
     * finish on the live generation. */
    bool cancelled = check_cancel(p);
    if (cancelled || live_noop) {
        cbm_pipeline_discard_stage(staging_path);
        free(staging_path);
        rc = cancelled ? CBM_PIPELINE_ABORT_PRESERVE_DB : finish_live_noop(final_path);
        free(final_path);
        return rc;
    }
    if (seal_staging_db(staging_path) != 0) {
        cbm_pipeline_discard_stage(staging_path);
        free(staging_path);
        free(final_path);
        return CBM_PIPELINE_PERSIST_FAILED;
    }

    if (p->before_publish_hook) {
        p->before_publish_hook(p, staging_path, p->before_publish_hook_ctx);
    }
    if (check_cancel(p)) {
        cbm_pipeline_discard_stage(staging_path);
        free(staging_path);
        free(final_path);
        return CBM_PIPELINE_ABORT_PRESERVE_DB;
    }

    /* A test hook may inspect the DB through SQLite and re-enable WAL mode;
     * seal once more before installing the standalone main file. */
    if (seal_staging_db(staging_path) != 0) {
        cbm_pipeline_discard_stage(staging_path);
        free(staging_path);
        free(final_path);
        return CBM_PIPELINE_PERSIST_FAILED;
    }

    cbm_replacement_prepare_t prepared = {0};
    int prepare_rc =
        prepare_publish_destination(final_path, final_existed, backup_succeeded, &prepared);
    if (prepare_rc != 0) {
        cbm_log_error("pipeline.err", "phase", "publish", "path", final_path);
        cbm_pipeline_discard_stage(staging_path);
        free(staging_path);
        free(final_path);
        return prepare_rc;
    }
    if ((p->rename_hook ? p->rename_hook(staging_path, final_path, p->rename_hook_ctx)
                        : cbm_rename_replace(staging_path, final_path)) != 0) {
        cbm_log_error("pipeline.err", "phase", "publish", "path", final_path);
        /* Put a quarantined destination back: the publish did not happen, so
         * leaving the previous generation parked under .corrupt would present
         * the caller with no database at all. */
        (void)rollback_quarantined_generation(final_path, &prepared);
        cbm_pipeline_discard_stage(staging_path);
        free(staging_path);
        free(final_path);
        return CBM_PIPELINE_PERSIST_FAILED;
    }

    stage_owner_release(staging_path);
    free(staging_path);
    free(final_path);
    return 0;
}
