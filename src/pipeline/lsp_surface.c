/*
 * lsp_surface.c — per-file LSP-surface codec (closure-repair incremental).
 *
 * See lsp_surface.h for the contract. Two invariants carry the feature:
 *
 *  1. ROUND-TRIP FIDELITY: defs_from_json(build_json(defs)) must hand the
 *     per-language registrars the same values collect_all_defs would have
 *     built from a real parse — a lossy field here silently degrades
 *     cross-file resolution only on the incremental path, the exact class
 *     of divergence this feature exists to eliminate.
 *
 *  2. CANONICAL BYTES: every field is written, in fixed order, with an
 *     explicit JSON null for absent strings (NULL and "" are different
 *     values in the CBMLSPDef contract — receiver_type NULL means "not a
 *     method", and several registrars branch on that). Byte equality of the
 *     serialization therefore IS surface equality, and the sha over the
 *     bytes is the early-cutoff key: a body edit reserializes identically.
 */
#include "pipeline/lsp_surface.h"
#include "foundation/constants.h"
#include "pipeline/pipeline_internal.h"

#include <limits.h>
#include <stdio.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "cbm.h"
#include "foundation/json_writer.h"
#include "foundation/log.h"
#include "foundation/mem_core.h"
#include "foundation/sha256.h"
#include "pipeline/worker_pool.h"
#include "yyjson/yyjson.h"

/* Bump on every change of the row's shape or of what a field holds: a row of
 * another version must be re-extracted, since a dependent re-resolved against
 * it would diverge from a full index. "tp" of a C or C++ def is its template
 * header's parameter names ('|'-joined, "?" for an unnamed or non-type one). */
enum { SURFACE_CODEC_VERSION = 13 };

/* Labels the incremental name registry serves that pxc_map_label does NOT
 * carry into the CBMLSPDef set. Their (name, qn, label) triple must still
 * participate in the surface hash, or renaming one would slip past the
 * early cutoff while stale references to it survive in dependent files. KEEP
 * IN SYNC with pxc_map_label (pass_lsp_cross.c) and incr_label_is_registry_symbol
 * (pipeline_incremental.c); the codec unit test cross-checks the three. */
static bool surface_reg_only_label(const char *label) {
    return label && strcmp(label, "Field") == 0;
}

static void add_str_or_null(yyjson_mut_doc *doc, yyjson_mut_val *obj, const char *key,
                            const char *val) {
    if (val) {
        yyjson_mut_obj_add_str(doc, obj, key, val);
    } else {
        yyjson_mut_obj_add_null(doc, obj, key);
    }
}

static void add_str_array_or_null(yyjson_mut_doc *doc, yyjson_mut_val *obj, const char *key,
                                  const char **items, int count) {
    if (!items) {
        yyjson_mut_obj_add_null(doc, obj, key);
        return;
    }
    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    for (int i = 0; i < count; i++) {
        yyjson_mut_arr_add_str(doc, arr, items[i] ? items[i] : "?");
    }
    yyjson_mut_obj_add_val(doc, obj, key, arr);
}

/* Reject duplicate fields rather than letting object lookup choose one. */
static yyjson_val *surface_unique_field(yyjson_val *obj, const char *name) {
    if (!yyjson_is_obj(obj)) {
        return NULL;
    }
    yyjson_val *found = NULL;
    yyjson_obj_iter it = yyjson_obj_iter_with(obj);
    yyjson_val *key;
    while ((key = yyjson_obj_iter_next(&it))) {
        const char *text = yyjson_get_str(key);
        if (text && yyjson_get_len(key) == strlen(name) && strcmp(text, name) == 0) {
            if (found) {
                return NULL;
            }
            found = yyjson_obj_iter_get_val(key);
        }
    }
    return found;
}

static bool surface_uint(yyjson_val *value, uint32_t maximum, uint32_t *out) {
    if (!yyjson_is_int(value)) {
        return false;
    }
    int64_t n = yyjson_get_sint(value);
    if (n < 0 || (uint64_t)n > maximum) {
        return false;
    }
    *out = (uint32_t)n;
    return true;
}

/* The "lsp" array of a row this codec version wrote, or NULL. */
static yyjson_val *surface_row_defs(yyjson_val *root) {
    uint32_t version = 0;
    uint32_t language = 0;
    if (!surface_uint(surface_unique_field(root, "v"), UINT32_MAX, &version) ||
        version != SURFACE_CODEC_VERSION ||
        !surface_uint(surface_unique_field(root, "lang"), CBM_LANG_COUNT - 1, &language)) {
        return NULL;
    }
    yyjson_val *lsp = surface_unique_field(root, "lsp");
    return yyjson_is_arr(lsp) ? lsp : NULL;
}

/* Serialize one file's surface: its slice of all_defs plus the registry-only
 * symbols from its raw extraction defs. Returns the malloc'd JSON string and
 * its length. */
static char *surface_file_to_json(const CBMFileResult *result, CBMLanguage language,
                                  const CBMLSPDef *defs, int def_count, size_t *out_len) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        return NULL;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    if ((unsigned)language >= CBM_LANG_COUNT ||
        !yyjson_mut_obj_add_int(doc, root, "v", SURFACE_CODEC_VERSION) ||
        !yyjson_mut_obj_add_int(doc, root, "lang", (int)language)) {
        yyjson_mut_doc_free(doc);
        return NULL;
    }

    yyjson_mut_val *lsp = yyjson_mut_arr(doc);
    for (int i = 0; i < def_count; i++) {
        const CBMLSPDef *d = &defs[i];
        yyjson_mut_val *o = yyjson_mut_obj(doc);
        add_str_or_null(doc, o, "qn", d->qualified_name);
        add_str_or_null(doc, o, "sn", d->short_name);
        add_str_or_null(doc, o, "lb", d->label);
        add_str_or_null(doc, o, "rt", d->receiver_type);
        add_str_or_null(doc, o, "dm", d->def_module_qn);
        add_str_or_null(doc, o, "ret", d->return_types);
        add_str_or_null(doc, o, "emb", d->embedded_types);
        add_str_or_null(doc, o, "fd", d->field_defs);
        add_str_array_or_null(doc, o, "spt", d->signature_param_types, d->signature_param_count);
        yyjson_mut_obj_add_bool(doc, o, "ii", d->is_interface);
        yyjson_mut_obj_add_int(doc, o, "lg", (int)d->lang);
        add_str_or_null(doc, o, "ns", d->namespace_name);
        add_str_or_null(doc, o, "tq", d->trait_qn);
        yyjson_mut_obj_add_bool(doc, o, "ir", d->is_rust_impl_relation);
        yyjson_mut_obj_add_bool(doc, o, "ab", d->is_abstract);
        if (d->type_params) {
            yyjson_mut_obj_add_str(doc, o, "tp", d->type_params);
        }
        yyjson_mut_arr_add_val(lsp, o);
    }
    yyjson_mut_obj_add_val(doc, root, "lsp", lsp);

    yyjson_mut_val *reg = yyjson_mut_arr(doc);
    if (result) {
        for (int i = 0; i < result->defs.count; i++) {
            const CBMDefinition *d = &result->defs.items[i];
            if (!surface_reg_only_label(d->label) || !d->name || !d->qualified_name) {
                continue;
            }
            yyjson_mut_val *o = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_str(doc, o, "n", d->name);
            yyjson_mut_obj_add_str(doc, o, "q", d->qualified_name);
            yyjson_mut_obj_add_str(doc, o, "k", d->label);
            yyjson_mut_arr_add_val(reg, o);
        }
    }
    yyjson_mut_obj_add_val(doc, root, "reg", reg);

    /* Names, types and strings come from source text, which need not be UTF-8:
     * one such byte must not cost the repository every surface row. */
    char *json = cbm_json_write_text(doc, NULL, out_len);
    yyjson_mut_doc_free(doc);
    return json;
}

/* One file's row, written in place: files are independent (their own result,
 * their own def slice), so the pass runs them in parallel. */
typedef struct {
    const cbm_pipeline_ctx_t *ctx;
    const char *project;
    CBMFileResult **cache;
    const cbm_file_info_t *files;
    const CBMLSPDef *all_defs;
    const int *def_starts;
    cbm_lsp_surface_row_t *rows;
    int file_count;
    _Atomic int next_file;
    _Atomic bool failed;
} surface_job_t;

/* Row strings are released with cbm_store_free_lsp_surfaces (free), so they
 * come from the C heap: one place allocates them. */
static char *surface_row_alloc(size_t n) {
    return malloc(n);
}

static char *surface_row_strdup(const char *s) {
    size_t n = strlen(s);
    char *copy = surface_row_alloc(n + 1);
    if (copy) {
        memcpy(copy, s, n + 1);
    }
    return copy;
}

/* CBMFileResult.included_files, one file per line ("" when none). */
static char *surface_row_included_files(const CBMFileResult *fr) {
    size_t len = 0;
    for (const char *const *f = fr->included_files; f && *f; f++) {
        len += strlen(*f) + 1;
    }
    char *out = surface_row_alloc(len + 1);
    if (!out) {
        return NULL;
    }
    size_t at = 0;
    for (const char *const *f = fr->included_files; f && *f; f++) {
        size_t n = strlen(*f);
        memcpy(out + at, *f, n);
        at += n;
        out[at++] = '\n';
    }
    out[at] = '\0';
    return out;
}

static void surface_row_build(int i, void *arg) {
    surface_job_t *job = (surface_job_t *)arg;
    if (atomic_load_explicit(&job->failed, memory_order_relaxed)) {
        return;
    }
    bool loaded = false;
    CBMFileResult *fr = cbm_pipeline_result_acquire(job->ctx, job->cache, i, NULL, &loaded);
    if (!fr) {
        /* Never parsed this run (read/extract skip): no surface claim.
         * The routing layer treats a missing row as "must full-rebuild
         * before this file can be reasoned about", which is the correct
         * fail-closed default for an unreadable file. */
        return;
    }
    int start = job->def_starts ? job->def_starts[i] : 0;
    int end = job->def_starts ? job->def_starts[i + 1] : 0;
    const CBMLSPDef *slice = job->all_defs ? job->all_defs + start : NULL;
    size_t json_len = 0;
    char *json = surface_file_to_json(fr, job->files[i].language, slice, end - start, &json_len);
    char sha[CBM_SHA256_HEX_LEN + 1];
    if (json) {
        cbm_sha256_hex(json, json_len, sha);
    }
    char *included = surface_row_included_files(fr);
    cbm_pipeline_result_release(fr, loaded);
    if (!json || !included) {
        free(json);
        free(included);
        atomic_store_explicit(&job->failed, true, memory_order_relaxed);
        return;
    }
    cbm_lsp_surface_row_t *r = &job->rows[i];
    r->defs_json = json; /* set first: it marks the row present for the compaction */
    r->project = surface_row_strdup(job->project);
    r->rel_path = surface_row_strdup(job->files[i].rel_path);
    r->surface_sha = surface_row_strdup(sha);
    r->ref_bloom = NULL;
    r->ref_bloom_len = 0;
    r->config_ctx = surface_row_strdup("");
    r->included_files = included;
    if (!r->project || !r->rel_path || !r->surface_sha || !r->config_ctx) {
        atomic_store_explicit(&job->failed, true, memory_order_relaxed);
    }
}

#if defined(CBM_ENABLE_TEST_SEAMS) && CBM_ENABLE_TEST_SEAMS
static cbm_lsp_surface_row_observer_fn g_row_observer;
static void *g_row_observer_ctx;

void cbm_lsp_surface_test_set_row_observer(cbm_lsp_surface_row_observer_fn observer, void *ctx) {
    g_row_observer = observer;
    g_row_observer_ctx = ctx;
}
#endif

static void surface_row_one(int i, void *arg) {
#if defined(CBM_ENABLE_TEST_SEAMS) && CBM_ENABLE_TEST_SEAMS
    if (g_row_observer) {
        g_row_observer(i, true, g_row_observer_ctx);
    }
#endif
    surface_row_build(i, arg);
#if defined(CBM_ENABLE_TEST_SEAMS) && CBM_ENABLE_TEST_SEAMS
    if (g_row_observer) {
        g_row_observer(i, false, g_row_observer_ctx);
    }
#endif
}

/* The pool also runs work on its caller. Dispatch at most one coarse job per
 * allowed participant, each stealing files, so the total active row builders
 * cannot exceed the pipeline budget even when the caller takes a job. */
static void surface_rows_worker(int worker, void *arg) {
    (void)worker;
    surface_job_t *job = arg;
    for (;;) {
        int i = atomic_fetch_add_explicit(&job->next_file, 1, memory_order_relaxed);
        if (i >= job->file_count) {
            break;
        }
        surface_row_one(i, job);
    }
}

int cbm_lsp_surface_build_rows(const cbm_pipeline_ctx_t *ctx, const char *project,
                               CBMFileResult **cache, const cbm_file_info_t *files, int file_count,
                               const CBMLSPDef *all_defs, const int *def_starts,
                               cbm_lsp_surface_row_t **out_rows, int *out_count) {
    *out_rows = NULL;
    *out_count = 0;
    if (file_count <= 0) {
        return 0;
    }
    cbm_lsp_surface_row_t *rows = calloc((size_t)file_count, sizeof(*rows));
    if (!rows) {
        return -1;
    }
    surface_job_t job = {
        .ctx = ctx,
        .project = project,
        .cache = cache,
        .files = files,
        .all_defs = all_defs,
        .def_starts = def_starts,
        .rows = rows,
        .file_count = file_count,
    };
    atomic_init(&job.next_file, 0);
    atomic_init(&job.failed, false);
    int workers = cbm_pipeline_worker_count(ctx ? ctx->pipeline : NULL);
    if (workers > file_count) {
        workers = file_count;
    }
    cbm_parallel_for(workers, surface_rows_worker, &job,
                     (cbm_parallel_for_opts_t){.max_workers = workers});
    if (atomic_load_explicit(&job.failed, memory_order_relaxed)) {
        cbm_store_free_lsp_surfaces(rows, file_count); /* untouched rows are all NULL */
        return -1;
    }
    /* Present rows to the front, in file order: the same rows, in the same
     * order, as the sequential loop produced. */
    int n = 0;
    for (int i = 0; i < file_count; i++) {
        if (!rows[i].defs_json) {
            continue;
        }
        if (n != i) {
            rows[n] = rows[i];
            memset(&rows[i], 0, sizeof(rows[i]));
        }
        n++;
    }
    *out_rows = rows;
    *out_count = n;
    return 0;
}

static const char *arena_str_or_null(CBMArena *arena, yyjson_val *v) {
    if (!v || yyjson_is_null(v)) {
        return NULL;
    }
    const char *s = yyjson_get_str(v);
    return s ? cbm_arena_strdup(arena, s) : NULL;
}

static const char **arena_str_array(CBMArena *arena, yyjson_val *arr, int *out_count) {
    *out_count = 0;
    if (!arr || yyjson_is_null(arr) || !yyjson_is_arr(arr)) {
        return NULL;
    }
    int count = (int)yyjson_arr_size(arr);
    const char **items = cbm_arena_alloc(arena, (size_t)count * sizeof(char *));
    if (!items) {
        return NULL;
    }
    /* Iterate instead of yyjson_arr_get(i): that call is a linear scan for
     * non-flat arrays (arrays of objects are not flat), which turns this loop
     * into O(n^2) in the element count. */
    yyjson_arr_iter iter = yyjson_arr_iter_with(arr);
    int i = 0;
    yyjson_val *item;
    while ((item = yyjson_arr_iter_next(&iter))) {
        const char *s = yyjson_get_str(item);
        items[i++] = s ? cbm_arena_strdup(arena, s) : "?";
    }
    *out_count = count;
    return items;
}

int cbm_lsp_surface_defs_from_json(CBMArena *arena, const char *defs_json, CBMLSPDef **out_defs) {
    *out_defs = NULL;
    if (!defs_json) {
        return -1;
    }
    yyjson_doc *doc = yyjson_read(defs_json, strlen(defs_json), 0);
    if (!doc) {
        return -1;
    }
    yyjson_val *lsp = surface_row_defs(yyjson_doc_get_root(doc));
    if (!lsp) {
        yyjson_doc_free(doc);
        return -1;
    }
    int count = (int)yyjson_arr_size(lsp);
    if (count == 0) {
        yyjson_doc_free(doc);
        return 0;
    }
    CBMLSPDef *defs = cbm_arena_alloc(arena, (size_t)count * sizeof(CBMLSPDef));
    if (!defs) {
        yyjson_doc_free(doc);
        return -1;
    }
    memset(defs, 0, (size_t)count * sizeof(CBMLSPDef));
    /* Iterate instead of yyjson_arr_get(i). `lsp` is an array of objects, which
     * is not flat, so indexing rescans the preceding elements and the whole
     * decode becomes O(n^2). One generated data file with ~300k defs made this
     * step take minutes. */
    yyjson_arr_iter iter = yyjson_arr_iter_with(lsp);
    int i = 0;
    yyjson_val *o;
    while ((o = yyjson_arr_iter_next(&iter))) {
        CBMLSPDef *d = &defs[i++];
        d->qualified_name = arena_str_or_null(arena, yyjson_obj_get(o, "qn"));
        d->short_name = arena_str_or_null(arena, yyjson_obj_get(o, "sn"));
        d->label = arena_str_or_null(arena, yyjson_obj_get(o, "lb"));
        d->receiver_type = arena_str_or_null(arena, yyjson_obj_get(o, "rt"));
        d->def_module_qn = arena_str_or_null(arena, yyjson_obj_get(o, "dm"));
        d->return_types = arena_str_or_null(arena, yyjson_obj_get(o, "ret"));
        d->embedded_types = arena_str_or_null(arena, yyjson_obj_get(o, "emb"));
        d->field_defs = arena_str_or_null(arena, yyjson_obj_get(o, "fd"));
        d->signature_param_types =
            arena_str_array(arena, yyjson_obj_get(o, "spt"), &d->signature_param_count);
        d->is_interface = yyjson_get_bool(yyjson_obj_get(o, "ii"));
        d->lang = (CBMLanguage)yyjson_get_int(yyjson_obj_get(o, "lg"));
        d->namespace_name = arena_str_or_null(arena, yyjson_obj_get(o, "ns"));
        d->trait_qn = arena_str_or_null(arena, yyjson_obj_get(o, "tq"));
        d->is_rust_impl_relation = yyjson_get_bool(yyjson_obj_get(o, "ir"));
        d->is_abstract = yyjson_get_bool(yyjson_obj_get(o, "ab"));
        d->type_params = arena_str_or_null(arena, yyjson_obj_get(o, "tp"));
        if (!d->qualified_name || !d->short_name || !d->label) {
            /* A def the writer could not have produced: qn/sn/label are
             * unconditionally present in build_lsp_def output. Corrupt row. */
            yyjson_doc_free(doc);
            return -1;
        }
    }
    yyjson_doc_free(doc);
    *out_defs = defs;
    return count;
}
