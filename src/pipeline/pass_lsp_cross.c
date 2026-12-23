/*
 * pass_lsp_cross.c — Cross-file LSP type-aware call resolution pass.
 *
 * See pass_lsp_cross.h for the high-level contract. This file is the
 * pipeline glue that converts the existing per-file extraction state
 * (CBMDefinition / CBMImport / IMPORTS-edge gbuf state) into the input
 * shape each language LSP's cbm_run_X_lsp_cross expects, then merges
 * the resulting CBMResolvedCall entries back into per-file results.
 *
 * The pass is a no-op for any file whose CBMFileResult is missing or
 * whose language has no engine row (the engine table below). Per-LSP emit
 * functions dedup against entries already in
 * resolved_calls, so this pass is also idempotent — safe to invoke
 * multiple times if the pipeline gains a re-run path later.
 */
#include "pipeline/pass_lsp_cross.h"
#include "lsp/cs_world.h"
#include "lsp/rust_names.h"

#include "pipeline/lsp_surface.h"
#include "foundation/mem_core.h"
#include "foundation/mem.h"
#include "result_spill.h"
#include "resolve_stats.h"
#include "pipeline/pipeline_internal.h"
#include "pipeline/lsp_resolve.h"
#include "callable_sig.h"
#include "lsp/c_lsp.h"
#include "lsp/cs_lsp.h"
#include "lsp/rust_lsp.h"
#include "lsp/rust_cargo.h"
#include "graph_buffer/graph_buffer.h"
#include "foundation/constants.h"
#include "foundation/crash_marker.h"
#include "foundation/hash_table.h"
#include "foundation/log.h"
#include "foundation/platform.h"
#include "foundation/compat_fs.h"
#include "foundation/compat.h" /* CBM_TLS */

#include <stdio.h>
#include <stdint.h>
#include <limits.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>

/* ── Constants ─────────────────────────────────────────────────── */

enum {
    PXC_MAX_FILE_BYTES_FACTOR = 100, /* same cap pass_calls.c uses for source size */
    PXC_ITOA_BUF = 16,
};

/* The engine table (one row per type-aware engine) is defined below, after
 * the walk wrappers it points to. */
typedef struct pxc_engine pxc_engine_t;

/* Format an int into a thread-local rotating buffer for log key=value emission.
 * Mirrors the itoa_log helper in pass_calls.c — kept local so passes don't
 * grow a foundation-wide formatting API just for log output. */
static const char *itoa_buf(int val) {
    static _Thread_local char bufs[PXC_ITOA_BUF][PXC_ITOA_BUF];
    static _Thread_local int slot = 0;
    char *out = bufs[slot];
    slot = (slot + 1) & (PXC_ITOA_BUF - 1);
    snprintf(out, PXC_ITOA_BUF, "%d", val);
    return out;
}

/* ── Local helpers ─────────────────────────────────────────────── */

/* Slurp a file into a malloc'd, NUL-terminated buffer. Mirrors the
 * read_file helper in pass_calls.c / pass_parallel.c (kept local so the
 * pipeline doesn't grow a public read-file API just for this pass). */
static char *pxc_read_file(const char *path, int *out_len) {
    FILE *f = cbm_fopen(path, "rb");
    if (!f)
        return NULL;
    (void)fseek(f, 0, SEEK_END);
    long size = ftell(f);
    (void)fseek(f, 0, SEEK_SET);
    if (size <= 0 || size > (long)PXC_MAX_FILE_BYTES_FACTOR * (long)CBM_SZ_1K * (long)CBM_SZ_1K) {
        (void)fclose(f);
        return NULL;
    }
    /* +pad: tree-sitter lexer lookahead reads past EOF; keep it in-bounds */
    enum { CBM_TS_LOOKAHEAD_PAD = 16 };
    char *buf = (char *)malloc((size_t)size + CBM_TS_LOOKAHEAD_PAD);
    if (!buf) {
        (void)fclose(f);
        return NULL;
    }
    size_t nread = fread(buf, 1, (size_t)size, f);
    (void)fclose(f);
    if (nread > (size_t)size)
        nread = (size_t)size;
    memset(buf + nread, 0, CBM_TS_LOOKAHEAD_PAD);
    *out_len = (int)nread;
    return buf;
}

/* Map a CBMDefinition.label to a CBMLSPDef.label. Per-language LSP registrars
 * only care about type-like containers (Class/Struct/Interface/Trait/Enum/Type)
 * plus Function/Method — modules, decorators, etc. are skipped. Struct passes
 * through so Rust struct type-registration via the cross-file LSP path is not
 * dropped. */
/* The label a cross def keeps is a static spelling, never the result's own
 * pointer: in spill mode the CBMFileResult is freed (parked on disk) the
 * moment the collector is done with it, and the defs outlive it. A kept
 * spelling outside the table falls back to an arena copy. */
static const char *pxc_map_label(CBMArena *arena, const char *label) {
    if (!label)
        return NULL;
    if (cbm_label_is_type_like(label) || strcmp(label, "Function") == 0 ||
        strcmp(label, "Method") == 0 ||
        /* Variables travel with the defs for the stored surface: the
         * incremental name registry and its added-name check read them there
         * (lsp_surface.c). Every registrar filters by explicit label, so no
         * engine sees them. */
        strcmp(label, "Variable") == 0) {
        static const char *const canon[] = {"Class", "Struct",   "Interface", "Enum",    "Type",
                                            "Trait", "Function", "Method",    "Variable"};
        for (size_t i = 0; i < sizeof(canon) / sizeof(canon[0]); i++) {
            if (strcmp(label, canon[i]) == 0) {
                return canon[i];
            }
        }
        return arena ? cbm_arena_strdup(arena, label) : NULL;
    }
    return NULL;
}

/* Build the embedded_types "|"-separated string from base_classes[].
 * Returns NULL when there are no bases. Allocated in the supplied arena. */
static const char *pxc_join_pipe(CBMArena *arena, const char *const *items) {
    if (!items || !items[0])
        return NULL;
    int count = 0;
    size_t total = 0;
    for (int i = 0; items[i]; i++) {
        count++;
        total += strlen(items[i]);
    }
    if (count == 0)
        return NULL;
    /* count - 1 separators + NUL. */
    size_t bufsz = total + (size_t)(count - 1) + 1;
    char *buf = (char *)cbm_arena_alloc(arena, bufsz);
    if (!buf)
        return NULL;
    char *p = buf;
    for (int i = 0; i < count; i++) {
        size_t n = strlen(items[i]);
        memcpy(p, items[i], n);
        p += n;
        if (i + 1 < count)
            *p++ = '|';
    }
    *p = '\0';
    return buf;
}

/* Convert one CBMDefinition into a CBMLSPDef. Returns 0 on success, -1
 * to skip (unsupported label or missing required field). dst gets borrowed
 * pointers into src and into `arena` for synthesised composites. */
static int pxc_build_lsp_def(CBMArena *arena, const CBMDefinition *src, const char *module_qn,
                             CBMLanguage lang, CBMLSPDef *dst) {
    const char *label = pxc_map_label(arena, src->label);
    if (!label || !src->qualified_name || !src->name)
        return -1;
    memset(dst, 0, sizeof(*dst));
    dst->qualified_name = cbm_arena_strdup(arena, src->qualified_name);
    dst->receiver_type = src->parent_class ? cbm_arena_strdup(arena, src->parent_class) : NULL;
    /* Copies, not borrows: a result may be parked on disk (spill mode) the
     * moment the collector is done with it; the def list outlives it. */
    dst->short_name = cbm_arena_strdup(arena, src->name);
    dst->label = label;
    dst->def_module_qn = module_qn;
    /* C# types carry their OWN declared namespace: a file may declare several
     * (#2120). */
    if (lang == CBM_LANG_CSHARP && cbm_label_is_type_like(src->label)) {
        dst->namespace_name =
            src->decl_namespace ? cbm_arena_strdup(arena, src->decl_namespace) : NULL;
    }
    dst->is_interface = strcmp(label, "Interface") == 0;
    dst->return_types = src->return_type ? cbm_arena_strdup(arena, src->return_type) : NULL;
    /* The raw source spellings: every registrar qualifies its own. */
    dst->embedded_types = pxc_join_pipe(arena, src->base_classes);
    dst->signature_param_types = NULL;
    dst->signature_param_count = 0;
    if (src->signature_param_types && src->signature_param_count > 0) {
        const char **types = (const char **)cbm_arena_alloc(
            arena, (size_t)src->signature_param_count * sizeof(const char *));
        if (types) {
            for (int i = 0; i < src->signature_param_count; i++) {
                types[i] = src->signature_param_types[i]
                               ? cbm_arena_strdup(arena, src->signature_param_types[i])
                               : NULL;
            }
            dst->signature_param_types = types;
            dst->signature_param_count = src->signature_param_count;
        }
    }
    dst->lang = lang;
    const char *tparams =
        lang == CBM_LANG_CPP && src->type_facts ? src->type_facts->type_params : NULL;
    dst->type_params = tparams ? cbm_arena_strdup(arena, tparams) : NULL;
    if (lang == CBM_LANG_RUST) {
        /* Exact impl-block provenance is captured while the Rust impl node is
         * still on hand.  Do not reconstruct it later from leaf names. */
        dst->trait_qn = src->impl_trait ? cbm_arena_strdup(arena, src->impl_trait) : NULL;
        dst->is_abstract = src->is_abstract;
    }
    return 0;
}

static const char *pxc_qn_leaf(const char *name) {
    if (!name) {
        return NULL;
    }
    const char *leaf = name;
    /* Base only: a callable identity suffix (#2061) may carry ':' labels. */
    const char *end = name + cbm_qn_callable_base_len(name);
    for (const char *p = name; p < end; p++) {
        if (*p == '.' || *p == ':' || *p == '/' || *p == '\\') {
            leaf = p + 1;
        }
    }
    return leaf;
}

/* The file's fields onto their owner types (field_defs "name:type|...", the
 * text the registrars read), as the language's engine row describes them
 * (pxc_engine_t field_owner_label); defined with the engine table below. Runs
 * inside cbm_pxc_collect_all_defs — one site covers both the prebuilt-registry
 * path and the per-file fallback, since both consume all_defs. */
static void pxc_fold_fields(CBMArena *arena, const CBMFileResult *fr, CBMLSPDef *defs, int start,
                            int end, CBMLanguage lang);

/* Carry what a C# file declares, as one pseudo definition (lsp/cs_world.h). */
static void pxc_build_cs_facts(const CBMFileResult *fr, const char *module_qn, CBMArena *arena,
                               CBMLSPDef *dst) {
    memset(dst, 0, sizeof(*dst));
    dst->qualified_name = module_qn;
    dst->short_name = pxc_qn_leaf(module_qn);
    dst->label = CBM_CS_FACTS_LABEL;
    dst->def_module_qn = module_qn;
    dst->embedded_types = cbm_arena_strdup(arena, fr->cs_facts);
    dst->lang = CBM_LANG_CSHARP;
}

/* Carry the `use` items of a Rust file, as one pseudo definition (lsp/rust_names.h). */
static void pxc_build_rust_uses(const CBMFileResult *fr, const char *module_qn, CBMArena *arena,
                                CBMLSPDef *dst) {
    size_t len = 1;
    for (int i = 0; i < fr->imports.count; i++) {
        const CBMImport *im = &fr->imports.items[i];
        if (im->local_name && im->module_path) {
            len += strlen(im->local_name) + strlen(im->module_path) + 2;
        }
    }
    char *text = cbm_arena_alloc(arena, len);
    char *p = text;
    for (int i = 0; text && i < fr->imports.count; i++) {
        const CBMImport *im = &fr->imports.items[i];
        if (im->local_name && im->module_path && !strpbrk(im->module_path, "|=") &&
            !strpbrk(im->local_name, "|=")) {
            p += snprintf(p, len - (size_t)(p - text), "%s%s=%s", p > text ? "|" : "", im->local_name,
                          im->module_path);
        }
    }
    if (text) {
        *p = '\0';
    }
    memset(dst, 0, sizeof(*dst));
    dst->qualified_name = module_qn;
    dst->short_name = pxc_qn_leaf(module_qn);
    dst->label = CBM_RUST_USES_LABEL;
    dst->def_module_qn = module_qn;
    dst->embedded_types = text;
    dst->lang = CBM_LANG_RUST;
}

/* Carry one Rust type-level impl independently of any method definition.
 * `impl Trait for Type {}` is semantically meaningful even when the block is
 * empty (the trait may provide defaults), so attaching the relation only to
 * concrete method records is lossy. */
static int pxc_build_rust_impl_relation(CBMArena *arena, const CBMImplTrait *impl,
                                        const char *project_name, const char *rel_path,
                                        const char *module_qn, CBMLSPDef *dst) {
    if (!arena || !impl || !impl->trait_name || !impl->struct_name || !impl->struct_qn) {
        return -1;
    }
    const char *receiver_qn = cbm_arena_strdup(arena, impl->struct_qn);
    memset(dst, 0, sizeof(*dst));
    dst->qualified_name = receiver_qn;
    dst->short_name = pxc_qn_leaf(receiver_qn);
    dst->label = "RustImpl";
    dst->receiver_type = receiver_qn;
    dst->def_module_qn = module_qn;
    dst->trait_qn = cbm_arena_strdup(arena, impl->trait_name); /* raw; canonicalized later */
    dst->lang = CBM_LANG_RUST;
    dst->is_rust_impl_relation = true;
    return 0;
}

/* Collect a project-wide CBMLSPDef[] from all cached results. Returns a
 * malloc'd array (caller frees) of length *out_count. String fields are
 * borrowed from `arena` and from def_modules[i] (also borrowed). */
CBMLSPDef *cbm_pxc_collect_all_defs(const cbm_pipeline_ctx_t *ctx, CBMArena *arena,
                                    CBMFileResult **cache, const cbm_file_info_t *files,
                                    int file_count, const char *project_name, char **def_modules,
                                    int *out_count, int *out_def_starts) {
    const cbm_result_spill_t *spill = ctx ? ctx->spill : NULL;
    CBMLSPDef *defs = NULL;
    size_t total = 0;
    for (int i = 0; i < file_count; i++) {
        int file_defs = 0;
        int impls = 0;
        if (cache[i]) {
            file_defs = cache[i]->defs.count;
            impls = cache[i]->impl_traits.count;
        } else if (spill && cbm_result_spill_has(spill, i)) {
            /* The header carries the counts, so the bound needs no full load. */
            CBMFileResult hdr;
            if (cbm_result_spill_peek_header(spill, i, &hdr)) {
                file_defs = hdr.defs.count;
                impls = hdr.impl_traits.count;
            }
        }
        total += file_defs;
        if (files[i].language == CBM_LANG_RUST) {
            total += impls + 1;
        }
        total += files[i].language == CBM_LANG_CSHARP;
    }
    if (total == 0) {
        *out_count = 0;
        if (out_def_starts) {
            memset(out_def_starts, 0, (size_t)(file_count + 1) * sizeof(int));
        }
        return NULL;
    }
    /* Spilling extraction results does not bound this project-wide array or
     * its owned strings. Refuse the lower bound before calloc can turn a
     * data archive into several more gigabytes of anonymous memory. */
    if (total > INT_MAX || total > SIZE_MAX / sizeof(CBMLSPDef) ||
        cbm_mem_would_exceed_budget(total * sizeof(CBMLSPDef))) {
        cbm_log_error("mem.budget.exceeded", "phase", "lsp_cross_collect", "action", "fail_whole");
        *out_count = CBM_PXC_DEFS_OVER_BUDGET;
        if (out_def_starts) {
            memset(out_def_starts, 0, ((size_t)file_count + 1) * sizeof(int));
        }
        return NULL;
    }
    defs = (CBMLSPDef *)calloc(total, sizeof(CBMLSPDef));
    if (!defs) {
        *out_count = 0;
        if (out_def_starts) {
            memset(out_def_starts, 0, (size_t)(file_count + 1) * sizeof(int));
        }
        return NULL;
    }
    int idx = 0;
    for (int fi = 0; fi < file_count; fi++) {
        if (out_def_starts) {
            out_def_starts[fi] = idx;
        }
        const int file_start = idx;
        CBMFileResult *fr = cache[fi];
        bool fr_loaded = false;
        if (!fr && spill && cbm_result_spill_has(spill, fi)) {
            fr = cbm_result_spill_load(spill, fi);
            fr_loaded = fr != NULL;
        }
        if (!fr)
            continue;
        if (!def_modules[fi]) {
            def_modules[fi] = cbm_pipeline_fqn_module(project_name, files[fi].rel_path);
        }
        for (int di = 0; di < fr->defs.count; di++) {
            const CBMDefinition *src = &fr->defs.items[di];
            if (pxc_build_lsp_def(arena, src, def_modules[fi], files[fi].language, &defs[idx]) ==
                0) {
                idx++;
            }
        }
        /* The file's fields onto their owner types, as the engine row says. */
        pxc_fold_fields(arena, fr, defs, file_start, idx, files[fi].language);
        if (fr->cs_facts) {
            pxc_build_cs_facts(fr, def_modules[fi], arena, &defs[idx++]);
        }
        if (files[fi].language == CBM_LANG_RUST) {
            pxc_build_rust_uses(fr, def_modules[fi], arena, &defs[idx++]);
            for (int ii = 0; ii < fr->impl_traits.count; ii++) {
                if (pxc_build_rust_impl_relation(arena, &fr->impl_traits.items[ii], project_name,
                                                 files[fi].rel_path, def_modules[fi],
                                                 &defs[idx]) == 0) {
                    idx++;
                }
            }
        }
        if (fr_loaded) {
            cbm_free_result(fr);
        }
    }
    if (out_def_starts) {
        out_def_starts[file_count] = idx;
    }
    *out_count = idx;
    return defs;
}

/* Build per-file import map (local_name -> semantic import QN) from gbuf
 * IMPORTS edges. Both pipeline drivers call this implementation. Returns 0
 * with *out_count = 0 when the file has no IMPORTS edges. */
int cbm_pxc_build_import_map(const cbm_gbuf_t *gbuf, const char *project_name, const char *rel_path,
                             CBMLanguage lang, const CBMFileResult *result, const char ***out_keys,
                             const char ***out_vals, int *out_count) {
    (void)lang;
    (void)result;
    *out_keys = NULL;
    *out_vals = NULL;
    *out_count = 0;

    const cbm_gbuf_edge_t **edges = NULL;
    int edge_count = 0;
    char *file_qn = cbm_pipeline_fqn_compute(project_name, rel_path, "__file__");
    const cbm_gbuf_node_t *file_node = file_qn ? cbm_gbuf_find_by_qn(gbuf, file_qn) : NULL;
    free(file_qn);
    if (file_node && cbm_gbuf_find_edges_by_source_type(gbuf, file_node->id, "IMPORTS", &edges,
                                                        &edge_count) != 0) {
        edges = NULL;
        edge_count = 0;
    }

    if (edge_count == 0)
        return 0;

    const char **keys = (const char **)calloc((size_t)edge_count, sizeof(const char *));
    const char **vals = (const char **)calloc((size_t)edge_count, sizeof(const char *));
    if (!keys || !vals) {
        free(keys);
        free(vals);
        return 0;
    }
    int count = 0;
    for (int i = 0; i < edge_count; i++) {
        const cbm_gbuf_edge_t *e = edges[i];
        const cbm_gbuf_node_t *target = cbm_gbuf_find_by_id(gbuf, e->target_id);
        if (!target || !e->properties_json)
            continue;
        const char *start = strstr(e->properties_json, "\"local_name\":\"");
        if (!start)
            continue;
        start += strlen("\"local_name\":\"");
        const char *end = strchr(start, '"');
        if (!end || end <= start)
            continue;
        size_t n = (size_t)(end - start);
        char *local = (char *)malloc(n + 1);
        if (!local)
            continue;
        memcpy(local, start, n);
        local[n] = '\0';
        char *value = target->qualified_name ? strdup(target->qualified_name) : NULL;
        if (!value) {
            free(local);
            continue;
        }
        keys[count] = local;
        vals[count] = value;
        count++;
    }

    *out_keys = keys;
    *out_vals = vals;
    *out_count = count;
    return 0;
}

void cbm_pxc_free_import_map(const char **keys, const char **vals, int count) {
    if (keys) {
        for (int i = 0; i < count; i++)
            free((void *)keys[i]);
        free((void *)keys);
    }
    if (vals) {
        for (int i = 0; i < count; i++)
            free((void *)vals[i]);
        free((void *)vals);
    }
}

/* Per-thread arenas for the per-file scratch below (the walk's overlay and the
 * append dedup keys), kept rewound between files on a resolve worker that has
 * promised to drop them at its end (cbm_pxc_thread_scratch_begin/_end).
 * An arena one big file grew past PXC_KEEP_BYTES is dropped, not held; a nested
 * take finds the slot empty and opens its own. Everywhere else (the sequential
 * pass) take/give are exactly init/destroy. */
enum { PXC_SCRATCH_DISPATCH = 0, PXC_SCRATCH_KEYS = 1, PXC_SCRATCH_COUNT = 2 };
enum { PXC_KEEP_BYTES = 4 * 1024 * 1024 };
static CBM_TLS bool tl_pxc_keep;
/* The parked arenas live on the HEAP behind one thread-local pointer: inline
 * they would be ~8 KB of static TLS charged to every thread in the image. The
 * holder is allocated once per keeping thread, so parking still costs no
 * allocation per file. */
typedef struct {
    CBMArena arena[PXC_SCRATCH_COUNT];
    bool live[PXC_SCRATCH_COUNT];
} pxc_scratch_t;
static CBM_TLS pxc_scratch_t *tl_pxc;

static void pxc_scratch_take(int slot, CBMArena *into) {
    if (tl_pxc && tl_pxc->live[slot]) {
        *into = tl_pxc->arena[slot];
        tl_pxc->live[slot] = false;
        cbm_arena_rewind(into);
        return;
    }
    cbm_arena_init(into);
}

static void pxc_scratch_give(int slot, CBMArena *from) {
    if (tl_pxc_keep && from->nblocks > 0 && cbm_arena_capacity(from) <= (size_t)PXC_KEEP_BYTES) {
        if (!tl_pxc) {
            tl_pxc = cbm_calloc(CBM_MEM_CLASS_OTHER, sizeof(pxc_scratch_t));
        }
        if (tl_pxc && !tl_pxc->live[slot]) {
            tl_pxc->arena[slot] = *from;
            tl_pxc->live[slot] = true;
            memset(from, 0, sizeof(*from));
            return;
        }
    }
    cbm_arena_destroy(from);
}

void cbm_pxc_thread_scratch_begin(void) {
    tl_pxc_keep = true;
}

void cbm_pxc_thread_scratch_end(void) {
    if (tl_pxc) {
        for (int slot = 0; slot < PXC_SCRATCH_COUNT; slot++) {
            if (tl_pxc->live[slot]) {
                cbm_arena_destroy(&tl_pxc->arena[slot]);
                tl_pxc->live[slot] = false;
            }
        }
        cbm_free(CBM_MEM_CLASS_OTHER, tl_pxc);
        tl_pxc = NULL;
    }
    tl_pxc_keep = false;
}

/* Append cross-file results from `src_out` (allocated in a scratch arena
 * about to be destroyed) into `dst_calls` (lives in cache_entry->arena),
 * copying every string field into dst_arena. A manifest-qualified Rust
 * cross-crate result supersedes any earlier result for the exact same source
 * occurrence: the Cargo member path is stronger evidence than a same-named
 * local fallback. Skips entries whose
 * (kind, caller_qn, callee_qn, source span) is already present — avoids
 * inflating the array with cross-file duplicates without conflating distinct
 * same-named occurrences. For an exact duplicate, retain the higher-confidence
 * record.
 *
 * Dedup uses a hash table keyed on
 * "kind\x1fcaller\x1fcallee\x1fstart:end\x1forigin", giving O(1)
 * membership.
 * The previous linear strcmp scan made each append O(n), so a file that
 * resolved very many cross-calls turned the whole append into O(n^2) and could
 * peg a core for minutes (observed: an index hung in pxc_append_results/strcmp).
 * The key strings live in a scratch arena that is destroyed after the table. */
/* Replace the records of `src`'s exact parser occurrence with `src`. The
 * occurrence keeps ONE record: every earlier record there is superseded by
 * the same evidence, and rewriting each of them would leave identical copies
 * that the dedup table in pxc_append_results only indexes, never collapses. */
static void pxc_supersede_occurrence(CBMArena *dst_arena, CBMResolvedCallArray *dst_calls,
                                     const CBMResolvedCall *src) {
    bool replaced = false;
    int kept = 0;
    for (int i = 0; i < dst_calls->count; i++) {
        const CBMResolvedCall *cur = &dst_calls->items[i];
        bool same_site = cur->caller_qn && cur->kind == src->kind &&
                         cur->site_start_byte == src->site_start_byte &&
                         cur->site_end_byte == src->site_end_byte &&
                         cur->source_origin == src->source_origin &&
                         strcmp(cur->caller_qn, src->caller_qn) == 0;
        if (same_site && replaced) {
            continue; /* dropped: the occurrence already holds the evidence */
        }
        if (kept != i) {
            dst_calls->items[kept] = *cur;
        }
        CBMResolvedCall *dst = &dst_calls->items[kept++];
        if (!same_site) {
            continue;
        }
        replaced = true;
        dst->caller_qn = cbm_arena_strdup(dst_arena, src->caller_qn);
        dst->callee_qn = cbm_arena_strdup(dst_arena, src->callee_qn);
        dst->strategy = cbm_arena_strdup(dst_arena, src->strategy);
        dst->confidence = src->confidence;
        dst->reason = src->reason ? cbm_arena_strdup(dst_arena, src->reason) : NULL;
        dst->kind = src->kind;
        dst->site_start_byte = src->site_start_byte;
        dst->site_end_byte = src->site_end_byte;
        dst->source_origin = src->source_origin;
    }
    dst_calls->count = kept;
}

static void pxc_append_results(CBMArena *dst_arena, CBMResolvedCallArray *dst_calls,
                               const CBMResolvedCallArray *src_out) {
    if (!dst_calls || !src_out)
        return;

    CBMArena keys;
    pxc_scratch_take(PXC_SCRATCH_KEYS, &keys);
    CBMHashTable *seen = cbm_ht_create((uint32_t)(dst_calls->count + src_out->count + 1));

    /* Per-file Rust resolution may already have confidently matched the tail
     * of `member::call()` to a same-named local function. Once the cross pass
     * proves that `member` is a declared Cargo workspace member, replace only
     * records for that exact parser occurrence before constructing the dedup
     * table. This preserves distinct same-named calls at other spans while
     * preventing the stale local result from out-ranking manifest evidence. */
    for (int j = 0; j < src_out->count; j++) {
        const CBMResolvedCall *src = &src_out->items[j];
        if (!src->strategy || strcmp(src->strategy, "lsp_cross_crate") != 0 || !src->caller_qn ||
            !src->callee_qn || src->site_end_byte <= src->site_start_byte) {
            continue;
        }
        pxc_supersede_occurrence(dst_arena, dst_calls, src);
    }

    for (int i = 0; i < dst_calls->count; i++) {
        const CBMResolvedCall *rc = &dst_calls->items[i];
        if (rc->caller_qn && rc->callee_qn) {
            char *k = cbm_arena_sprintf(&keys, "%u\x1f%s\x1f%s\x1f%u:%u\x1f%u", (unsigned)rc->kind,
                                        rc->caller_qn, rc->callee_qn, rc->site_start_byte,
                                        rc->site_end_byte, (unsigned)rc->source_origin);
            if (k) {
                void *prior = cbm_ht_get(seen, k);
                if (!prior ||
                    rc->confidence > dst_calls->items[(int)(uintptr_t)prior - 1].confidence) {
                    const char *stored = cbm_ht_get_key(seen, k);
                    cbm_ht_set(seen, stored ? stored : k, (void *)(uintptr_t)(i + 1));
                }
            }
        }
    }

    for (int j = 0; j < src_out->count; j++) {
        const CBMResolvedCall *src = &src_out->items[j];
        if (!src->caller_qn || !src->callee_qn)
            continue;
        char *k = cbm_arena_sprintf(&keys, "%u\x1f%s\x1f%s\x1f%u:%u\x1f%u", (unsigned)src->kind,
                                    src->caller_qn, src->callee_qn, src->site_start_byte,
                                    src->site_end_byte, (unsigned)src->source_origin);
        void *prior = k ? cbm_ht_get(seen, k) : NULL;
        if (prior) {
            CBMResolvedCall *dst = &dst_calls->items[(int)(uintptr_t)prior - 1];
            if (src->confidence > dst->confidence) {
                dst->caller_qn = cbm_arena_strdup(dst_arena, src->caller_qn);
                dst->callee_qn = cbm_arena_strdup(dst_arena, src->callee_qn);
                dst->strategy = src->strategy ? cbm_arena_strdup(dst_arena, src->strategy) : NULL;
                dst->confidence = src->confidence;
                dst->reason = src->reason ? cbm_arena_strdup(dst_arena, src->reason) : NULL;
                dst->kind = src->kind;
                dst->site_start_byte = src->site_start_byte;
                dst->site_end_byte = src->site_end_byte;
                dst->source_origin = src->source_origin;
            }
            continue;
        }
        CBMResolvedCall dst = {0};
        dst.caller_qn = cbm_arena_strdup(dst_arena, src->caller_qn);
        dst.callee_qn = cbm_arena_strdup(dst_arena, src->callee_qn);
        dst.strategy = src->strategy ? cbm_arena_strdup(dst_arena, src->strategy) : NULL;
        dst.confidence = src->confidence;
        dst.reason = src->reason ? cbm_arena_strdup(dst_arena, src->reason) : NULL;
        dst.kind = src->kind;
        dst.site_start_byte = src->site_start_byte;
        dst.site_end_byte = src->site_end_byte;
        dst.source_origin = src->source_origin;
        cbm_resolvedcall_push(dst_calls, dst_arena, dst);
        if (k) {
            cbm_ht_set(seen, k, (void *)(uintptr_t)dst_calls->count);
        }
    }

    cbm_ht_free(seen);
    pxc_scratch_give(PXC_SCRATCH_KEYS, &keys);
}

/* Merge exact synthetic call carriers produced by a cross-LSP resolver. The
 * source may live in the per-file result arena or in cbm_pxc_run_one's scratch
 * arena, so every pointer-bearing field is copied explicitly. Invalid/legacy
 * zero-span carriers are rejected: a requires-LSP carrier is safe only when it
 * can join the semantic record for the same source occurrence. */
static void pxc_append_synthetic_calls(CBMArena *dst_arena, CBMCallArray *dst_calls,
                                       const CBMCallArray *src_calls) {
    if (!dst_arena || !dst_calls || !src_calls || src_calls->count <= 0)
        return;

    CBMArena keys;
    pxc_scratch_take(PXC_SCRATCH_KEYS, &keys);
    CBMHashTable *seen = cbm_ht_create((uint32_t)(dst_calls->count + src_calls->count + 1));

    for (int i = 0; i < dst_calls->count; i++) {
        const CBMCall *call = &dst_calls->items[i];
        if (!call->callee_name || !call->enclosing_func_qn ||
            call->site_end_byte <= call->site_start_byte) {
            continue;
        }
        char *key =
            cbm_arena_sprintf(&keys, "%s\x1f%s\x1f%u:%u\x1f%u\x1f%d", call->enclosing_func_qn,
                              call->callee_name, call->site_start_byte, call->site_end_byte,
                              (unsigned)call->source_origin, call->requires_lsp_resolution ? 1 : 0);
        if (key && !cbm_ht_get(seen, key))
            cbm_ht_set(seen, key, (void *)(uintptr_t)(i + 1));
    }

    for (int i = 0; i < src_calls->count; i++) {
        const CBMCall *src = &src_calls->items[i];
        if (!src->requires_lsp_resolution || !src->callee_name || !src->enclosing_func_qn ||
            src->site_end_byte <= src->site_start_byte) {
            continue;
        }
        char *key =
            cbm_arena_sprintf(&keys, "%s\x1f%s\x1f%u:%u\x1f%u\x1f%d", src->enclosing_func_qn,
                              src->callee_name, src->site_start_byte, src->site_end_byte,
                              (unsigned)src->source_origin, src->requires_lsp_resolution ? 1 : 0);
        if (key && cbm_ht_get(seen, key))
            continue;

        CBMCall dst = *src;
        dst.callee_name = cbm_arena_strdup(dst_arena, src->callee_name);
        dst.enclosing_func_qn = cbm_arena_strdup(dst_arena, src->enclosing_func_qn);
        dst.args = NULL;
        if (src->args && src->arg_count > 0) {
            dst.args = cbm_arena_calloc(dst_arena, (size_t)src->arg_count * sizeof(CBMCallArg));
            if (!dst.args) {
                dst.arg_count = 0;
            }
        }
        for (int ai = 0; dst.args && ai < src->arg_count; ai++) {
            dst.args[ai].index = src->args[ai].index;
            dst.args[ai].expr =
                src->args[ai].expr ? cbm_arena_strdup(dst_arena, src->args[ai].expr) : NULL;
            dst.args[ai].value =
                src->args[ai].value ? cbm_arena_strdup(dst_arena, src->args[ai].value) : NULL;
        }
        cbm_calls_push(dst_calls, dst_arena, dst);
        if (key)
            cbm_ht_set(seen, key, (void *)(uintptr_t)dst_calls->count);
    }

    cbm_ht_free(seen);
    pxc_scratch_give(PXC_SCRATCH_KEYS, &keys);
}

/* ── Rust workspace manifest (Cargo.toml) for cross-CRATE resolution ──
 *
 * cbm_pxc_run_one's signature is shared with the parallel pass
 * (pass_parallel.c) and cannot grow a manifest parameter without touching
 * that file. We therefore pass the parsed workspace manifest to the Rust
 * cross-file resolver through a file-static borrowed pointer that the
 * sequential driver (cbm_pipeline_pass_lsp_cross, below) sets up once per
 * pass run from the project's root Cargo.toml. The manifest's strings are
 * owned by `g_pxc_rust_manifest_arena`; the pointer is borrowed (NULL when
 * the project has no Cargo.toml — single-crate / non-workspace projects,
 * where in-file resolution needs no workspace metadata). */
static _Thread_local const CBMCargoManifest *g_pxc_rust_manifest = NULL;

void cbm_pxc_set_rust_manifest(const CBMCargoManifest *m) {
    g_pxc_rust_manifest = m;
}

const struct CBMCargoManifest *cbm_pxc_get_rust_manifest(void) {
    return g_pxc_rust_manifest;
}

/* Convert a CBMLSPDef array (the pipeline's lingua franca, lsp_def.h)
 * into a CBMRustLSPDef array (rust_lsp.h) inside `arena`. The two structs
 * have similar fields but different layouts; CBMLSPDef adds
 * language/namespace metadata, so a memcpy is unsafe — copy field-by-field.
 * Only Rust defs are kept: the def set is mixed-language, and a C function
 * must never become a Rust call target. *out_count gets the number kept. */
static CBMRustLSPDef *pxc_lspdefs_to_rust(CBMArena *arena, const CBMLSPDef *defs, int def_count,
                                          int *out_count) {
    *out_count = 0;
    if (!defs || def_count <= 0)
        return NULL;
    CBMRustLSPDef *out =
        (CBMRustLSPDef *)cbm_arena_alloc(arena, (size_t)def_count * sizeof(CBMRustLSPDef));
    if (!out)
        return NULL;
    int n = 0;
    for (int i = 0; i < def_count; i++) {
        if (defs[i].lang != CBM_LANG_RUST) {
            continue;
        }
        out[n].qualified_name = defs[i].qualified_name;
        out[n].short_name = defs[i].short_name;
        out[n].label = defs[i].label;
        out[n].receiver_type = defs[i].receiver_type;
        out[n].def_module_qn = defs[i].def_module_qn;
        out[n].return_types = defs[i].return_types;
        out[n].embedded_types = defs[i].embedded_types;
        out[n].field_defs = defs[i].field_defs;
        out[n].signature_param_types = defs[i].signature_param_types;
        out[n].signature_param_count = defs[i].signature_param_count;
        out[n].trait_qn = defs[i].trait_qn;
        out[n].is_interface = defs[i].is_interface;
        out[n].is_rust_impl_relation = defs[i].is_rust_impl_relation;
        out[n].is_abstract = defs[i].is_abstract;
        n++;
    }
    *out_count = n;
    return out;
}

/* ── The engine table ──────────────────────────────────────────────────
 *
 * One row per type-aware engine. Everything this pass decides per language is
 * a field of that row: the languages it serves, the shared registry it builds
 * once over all defs, its walk of one file against a registry, its walk of
 * one file over a def list (the per-file registry build), and the flags that
 * keep an engine's present special case. An engine plugs in by adding its row
 * (and its own *_lsp.c); nothing below switches on a language.
 *
 * Each walk runs inside a scratch arena that dies when the file is done. The
 * LSP would otherwise allocate a fresh type registry + stdlib + all project
 * defs into the supplied arena, and that adds up to O(N x project_size)
 * memory if we used cache[i]->arena directly across N files
 * (test_incremental.c saw 3.5 GB peak on a 1100-file repo before this fix).
 * Only the resolved calls and synthetic carriers a walk produces are copied
 * into the file's own arena and merged into its result. */

/* One file's inputs to an engine walk. */
typedef struct {
    CBMLanguage lang;
    CBMFileResult *result;
    const char *source;
    int source_len;
    const char *module_qn;
    const char **imp_keys;
    const char **imp_vals;
    int imp_count;
} pxc_file_t;

/* One walk: where it resolves (`reg`, the per-file overlay chained to the
 * shared registry or the lazily built shared registry itself; or the def list
 * `defs` of a per-file registry build) and where it writes (the scratch arena,
 * the resolved calls and the synthetic call carriers, all copied into the
 * result afterwards). */
typedef struct {
    CBMTypeRegistry *reg;
    const void *shared; /* what the engine's build_registry returned */
    CBMLSPDef *defs;
    int def_count;
    CBMArena *scratch;
    CBMResolvedCallArray *out;
    CBMCallArray *synthetic;
} pxc_walk_t;

typedef void (*pxc_walk_fn)(const pxc_file_t *f, pxc_walk_t *w);

enum { PXC_ENGINE_LANGS = 2 };

struct pxc_engine {
    const char *name; /* the registry-build log name */
    CBMLanguage langs[PXC_ENGINE_LANGS];
    int lang_count;
    /* The shared registry over all defs: built once per run, finalized and
     * sealed before any walk reads it (NULL: the engine has none). */
    void *(*build_registry)(CBMArena *arena, CBMLSPDef *defs, int def_count);
    /* build_registry is not built with the others: the parallel driver builds
     * it on the first file that needs it (rust_shared_get), and a walk then
     * reads it directly, with no per-file overlay. */
    bool registry_lazy;
    /* What build_registry returns is no CBMTypeRegistry: a walk reads it
     * directly, there is nothing to lay a per-file overlay over. */
    bool registry_own;
    pxc_walk_fn run_with_registry; /* NULL: no walk against a registry */
    pxc_walk_fn run_one;           /* NULL: no per-file walk */
    /* The per-file def list is the whole project's, never the module filter's:
     * a `crate_a::foo` path names a module in neither own module nor imports
     * (the filter starved cross-crate resolution, #56). */
    bool unfiltered_defs;
    /* Label of the types that take the file's fields: every "Field" definition
     * (parent_class = the owner QN, name, return_type = the raw type text)
     * joins its owner's field_defs as "name:type|...", the text the registrar
     * reads (pxc_fold_fields). extract_defs.c emits one flat CBMDefinition per
     * struct field and pxc_build_lsp_def drops them (pxc_map_label excludes
     * "Field"), so without the fold every struct registers with zero fields
     * and a member access on a struct from another file (every header) has no
     * owner to bind. Fields are always declared in the same file as their
     * struct. NULL: no fold. */
    const char *field_owner_label;
};

/* ── C, C++ ── */

static void *pxc_c_build(CBMArena *arena, CBMLSPDef *defs, int def_count) {
    return cbm_c_build_cross_registry(arena, defs, def_count);
}

static void pxc_c_run_registry(const pxc_file_t *f, pxc_walk_t *w) {
    bool cpp_mode = (f->lang != CBM_LANG_C);
    CBMLSPStatus status = cbm_run_c_lsp_cross_with_registry_status(
        w->scratch, f->source, f->source_len, f->module_qn, cpp_mode, w->reg, f->imp_keys,
        f->imp_vals, f->imp_count, f->result->cached_tree, w->out);
    if (status != CBM_LSP_COMPLETE)
        cbm_c_lsp_record_failure(f->result, status);
}

static void pxc_c_run_defs(const pxc_file_t *f, pxc_walk_t *w) {
    bool cpp_mode = (f->lang != CBM_LANG_C);
    /* C/C++ cross LSP takes include_paths/include_ns_qns instead of
     * imports — the existing pipeline doesn't carry C-style include
     * resolution as a separate map, so pass NULL/0 and let the LSP
     * fall back to its own #include scan. */
    CBMLSPStatus status = cbm_run_c_lsp_cross_status(w->scratch, f->source, f->source_len,
                                                     f->module_qn, cpp_mode, w->defs, w->def_count,
                                                     NULL, NULL, 0, f->result->cached_tree, w->out);
    if (status != CBM_LSP_COMPLETE)
        cbm_c_lsp_record_failure(f->result, status);
}

/* ── C# ── */

static void *pxc_cs_build(CBMArena *arena, CBMLSPDef *defs, int def_count) {
    return cbm_cs_build_world(arena, defs, def_count);
}

static void pxc_cs_run_registry(const pxc_file_t *f, pxc_walk_t *w) {
    cbm_run_cs_lsp_cross(w->scratch, f->source, f->source_len, f->module_qn, w->shared,
                         f->result->cached_tree, &f->result->calls, &f->result->usages, w->out,
                         w->synthetic);
}

/* ── Rust ── */

static void *pxc_rust_build(CBMArena *arena, CBMLSPDef *defs, int def_count) {
    return cbm_rust_build_cross_registry(arena, defs, def_count);
}

static size_t pxc_site_slot(uint32_t start, uint32_t end, size_t mask) {
    uint32_t h = start * 2654435761u ^ end * 40503u;
    return (h ^ (h >> 15)) & mask;
}

/* `impl Node` in a file that does not declare Node: the walk knows the declared
 * type, the graph names the methods after the file. Rows are joined to calls by
 * the caller's name, so each takes the name its call carries. */
static void pxc_rows_take_callers(const pxc_file_t *f, CBMArena *scratch, CBMResolvedCallArray *rows) {
    const CBMCallArray *calls = &f->result->calls;
    size_t slots = 16;
    while (slots < (size_t)calls->count * 2) {
        slots *= 2;
    }
    const CBMCall **table = cbm_arena_calloc(scratch, slots * sizeof(*table));
    if (!table || rows->count == 0) {
        return;
    }
    for (int i = 0; i < calls->count; i++) {
        const CBMCall *c = &calls->items[i];
        if (c->site_end_byte > c->site_start_byte && c->enclosing_func_qn) {
            size_t at = pxc_site_slot(c->site_start_byte, c->site_end_byte, slots - 1);
            while (table[at]) {
                at = (at + 1) & (slots - 1);
            }
            table[at] = c;
        }
    }
    for (int i = 0; i < rows->count; i++) {
        CBMResolvedCall *r = &rows->items[i];
        for (size_t at = pxc_site_slot(r->site_start_byte, r->site_end_byte, slots - 1); table[at];
             at = (at + 1) & (slots - 1)) {
            if (table[at]->site_start_byte == r->site_start_byte &&
                table[at]->site_end_byte == r->site_end_byte) {
                r->caller_qn = table[at]->enclosing_func_qn;
                break;
            }
        }
    }
}

static void pxc_rust_run_registry(const pxc_file_t *f, pxc_walk_t *w) {
    cbm_run_rust_lsp_cross_with_registry(
        w->scratch, f->source, f->source_len, f->module_qn, w->reg, f->imp_keys, f->imp_vals,
        f->imp_count, f->result->cached_tree, cbm_pxc_get_rust_manifest(), w->out, w->synthetic);
    pxc_rows_take_callers(f, w->scratch, w->out);
}

static void pxc_rust_run_defs(const pxc_file_t *f, pxc_walk_t *w) {
    /* The Rust resolver wants CBMRustLSPDef (rust_lsp.h), not the
     * pipeline's CBMLSPDef — the layouts differ, so convert into the scratch
     * arena. The workspace manifest (set once by the sequential driver) lets
     * `crate_a::foo` route across the crate boundary (#56). */
    int rust_def_count = 0;
    CBMRustLSPDef *rdefs = pxc_lspdefs_to_rust(w->scratch, w->defs, w->def_count, &rust_def_count);
    cbm_run_rust_lsp_cross_with_manifest(w->scratch, f->source, f->source_len, f->module_qn, rdefs,
                                         rust_def_count, f->imp_keys, f->imp_vals, f->imp_count,
                                         f->result->cached_tree, g_pxc_rust_manifest, w->out,
                                         w->synthetic);
}

/* The rows, in the order their shared registries are built. A row's index is
 * its slot in CBMCrossLspRegistries. */
static const pxc_engine_t pxc_engines[] = {
    /* A C struct or union is a "Class". */
    {.name = "c",
     .langs = {CBM_LANG_C, CBM_LANG_CPP},
     .lang_count = 2,
     .build_registry = pxc_c_build,
     .run_with_registry = pxc_c_run_registry,
     .run_one = pxc_c_run_defs,
     .field_owner_label = "Class"},
    /* C# has no per-file walk: without its shared registry a C# file gets no
     * cross-file resolution. */
    {.name = "cs",
     .langs = {CBM_LANG_CSHARP},
     .lang_count = 1,
     .build_registry = pxc_cs_build,
     .registry_own = true,
     .run_with_registry = pxc_cs_run_registry},
    {.name = "rust",
     .langs = {CBM_LANG_RUST},
     .lang_count = 1,
     .build_registry = pxc_rust_build,
     .registry_lazy = true,
     .run_with_registry = pxc_rust_run_registry,
     .run_one = pxc_rust_run_defs,
     .unfiltered_defs = true,
     .field_owner_label = "Struct"},
};

enum { PXC_ENGINE_COUNT = (int)(sizeof(pxc_engines) / sizeof(pxc_engines[0])) };
/* Both are anonymous enums of their own: compared as ints (gcc -Wenum-compare). */
_Static_assert((int)PXC_ENGINE_COUNT <= (int)CBM_PXC_MAX_ENGINES, "raise CBM_PXC_MAX_ENGINES");

int cbm_pxc_engine_count(void) {
    return PXC_ENGINE_COUNT;
}

const char *cbm_pxc_engine_name(int engine) {
    return engine >= 0 && engine < PXC_ENGINE_COUNT ? pxc_engines[engine].name : NULL;
}

int cbm_pxc_engine_of_lang(CBMLanguage lang) {
    for (int e = 0; e < PXC_ENGINE_COUNT; e++) {
        for (int l = 0; l < pxc_engines[e].lang_count; l++) {
            if (pxc_engines[e].langs[l] == lang) {
                return e;
            }
        }
    }
    return -1;
}

static const pxc_engine_t *pxc_engine_for(CBMLanguage lang) {
    int e = cbm_pxc_engine_of_lang(lang);
    return e >= 0 ? &pxc_engines[e] : NULL;
}

bool cbm_pxc_has_cross_lsp(CBMLanguage lang) {
    return pxc_engine_for(lang) != NULL;
}

bool cbm_pxc_build_engine_registry(int engine, CBMArena *arena, CBMLSPDef *defs, int def_count,
                                   CBMCrossLspRegistries *out) {
    if (!out || engine < 0 || engine >= PXC_ENGINE_COUNT) {
        return false;
    }
    const pxc_engine_t *e = &pxc_engines[engine];
    if (!e->build_registry || e->registry_lazy) {
        return false;
    }
    out->by_engine[engine] = e->build_registry(arena, defs, def_count);
    return out->by_engine[engine] != NULL;
}

void cbm_pxc_build_cross_registries(CBMArena *arena, CBMLSPDef *defs, int def_count,
                                    CBMCrossLspRegistries *out) {
    for (int e = 0; e < PXC_ENGINE_COUNT; e++) {
        (void)cbm_pxc_build_engine_registry(e, arena, defs, def_count, out);
    }
}

void cbm_pxc_build_required_registries(CBMArena *arena, CBMLSPDef *defs, int def_count,
                                       CBMCrossLspRegistries *out) {
    for (int e = 0; e < PXC_ENGINE_COUNT; e++) {
        if (!pxc_engines[e].run_one) {
            (void)cbm_pxc_build_engine_registry(e, arena, defs, def_count, out);
        }
    }
}

void *cbm_pxc_registry_for_lang(const CBMCrossLspRegistries *r, CBMLanguage lang) {
    int e = r ? cbm_pxc_engine_of_lang(lang) : -1;
    return e >= 0 ? r->by_engine[e] : NULL;
}

/* ── The field fold ── */

/* One field of the file, in source order. */
typedef struct {
    const char *owner; /* the owner type's QN */
    const char *name;
    const char *type; /* the raw text (DEFS) or a resolved QN (ANNOTATIONS) */
    int next;         /* 1-based index of the owner's next field; 0 = its last */
} pxc_field_item_t;

/* Whether a definition of this label owns fields in the engine's fold. */
static bool pxc_field_owner(const pxc_engine_t *e, const char *label) {
    return label && strcmp(label, e->field_owner_label) == 0;
}

/* The fields of one file, whose owner is one of the file's owner definitions,
 * in source order; their count. */
static int pxc_field_items(const CBMFileResult *fr, const CBMHashTable *owners,
                           pxc_field_item_t *items) {
    int n = 0;
    for (int di = 0; di < fr->defs.count; di++) {
        const CBMDefinition *fd = &fr->defs.items[di];
        if (!fd->label || !fd->parent_class || !fd->name || !fd->name[0] || !fd->return_type ||
            !fd->return_type[0] || strcmp(fd->label, "Field") != 0 ||
            !cbm_ht_get(owners, fd->parent_class)) {
            continue;
        }
        items[n++] = (pxc_field_item_t){fd->parent_class, fd->name, fd->return_type, 0};
    }
    return n;
}

/* Fold the file's fields into their owner definitions' field_defs as
 * "name:type|name:type", each owner's fields in source order. One hash of the
 * file's owner definitions, one pass over its fields, one chain per owner:
 * linear in the file. An owner without fields keeps its field_defs. */
static void pxc_fold_fields(CBMArena *arena, const CBMFileResult *fr, CBMLSPDef *defs, int start,
                            int end, CBMLanguage lang) {
    const pxc_engine_t *e = pxc_engine_for(lang);
    if (!arena || !fr || !defs || start >= end || !e || !e->field_owner_label) {
        return;
    }
    int cap = fr->defs.count;
    if (cap <= 0) {
        return;
    }
    /* owner QN -> 1-based index of an owner definition (each is matched below
     * by QN) */
    CBMHashTable *owners = cbm_ht_create_in(CBM_MEM_CLASS_EXTRACT, (uint32_t)(end - start + 1));
    CBMHashTable *chains = cbm_ht_create_in(CBM_MEM_CLASS_EXTRACT, 32);
    pxc_field_item_t *items = cbm_alloc(CBM_MEM_CLASS_EXTRACT, (size_t)cap * sizeof(*items));
    if (!owners || !chains || !items) {
        cbm_ht_free(owners); /* NULL-safe */
        cbm_ht_free(chains);
        cbm_free(CBM_MEM_CLASS_EXTRACT, items);
        return;
    }
    for (int si = start; si < end; si++) {
        if (defs[si].label && defs[si].qualified_name && pxc_field_owner(e, defs[si].label)) {
            cbm_ht_set(owners, defs[si].qualified_name, (void *)(intptr_t)(si + 1));
        }
    }
    int n = pxc_field_items(fr, owners, items);
    /* Chain each owner's fields in source order (prepend, walking back). */
    for (int i = n - 1; i >= 0; i--) {
        items[i].next =
            (int)(intptr_t)cbm_ht_set(chains, items[i].owner, (void *)(intptr_t)(i + 1));
    }
    for (int si = start; si < end; si++) {
        CBMLSPDef *dst = &defs[si];
        if (!dst->label || !dst->qualified_name || !pxc_field_owner(e, dst->label)) {
            continue;
        }
        int first = (int)(intptr_t)cbm_ht_get(chains, dst->qualified_name);
        int count = 0;
        size_t total = 0; /* "name:type" bytes; separators and NUL added below */
        for (int link = first; link; link = items[link - 1].next) {
            cbm_resolve_stats_add(CBM_RESOLVE_STAT_LOOKUP_PROBES, 1);
            total += strlen(items[link - 1].name) + 1 + strlen(items[link - 1].type);
            count++;
        }
        if (count == 0) {
            continue;
        }
        /* count - 1 separators + NUL. */
        char *buf = (char *)cbm_arena_alloc(arena, total + (size_t)(count - 1) + 1);
        if (!buf) {
            continue;
        }
        char *p = buf;
        for (int link = first; link; link = items[link - 1].next) {
            const pxc_field_item_t *it = &items[link - 1];
            size_t len = strlen(it->name);
            memcpy(p, it->name, len);
            p += len;
            *p++ = ':';
            len = strlen(it->type);
            memcpy(p, it->type, len);
            p += len;
            if (it->next) {
                *p++ = '|';
            }
        }
        *p = '\0';
        dst->field_defs = buf;
    }
    cbm_ht_free(owners);
    cbm_ht_free(chains);
    cbm_free(CBM_MEM_CLASS_EXTRACT, items);
}

/* One walk in its own scratch arena; its output joins the file's result. */
static void pxc_walk_registry(const pxc_engine_t *e, const pxc_file_t *f, void *shared,
                              bool overlay) {
    CBMArena scratch;
    pxc_scratch_take(PXC_SCRATCH_DISPATCH, &scratch);
    /* One lifecycle for every language (2026-09-13): the walk runs in a
     * scratch arena against a per-file OVERLAY registry chained to the
     * immutable shared base; whatever it registers or refines lands in
     * the overlay and dies with the file; only the resolved calls it
     * produces are copied into the result. A lazily built
     * shared registry (registry_lazy) is read directly. */
    CBMTypeRegistry overlay_reg;
    CBMTypeRegistry *reg = shared;
    if (overlay) {
        cbm_registry_init(&overlay_reg, &scratch);
        overlay_reg.fallback = shared;
        reg = &overlay_reg;
    }
    CBMResolvedCallArray out = {0};
    CBMCallArray synthetic_calls = {0};
    pxc_walk_t walk = {.reg = reg,
                       .shared = shared,
                       .scratch = &scratch,
                       .out = &out,
                       .synthetic = &synthetic_calls};
    e->run_with_registry(f, &walk);
    pxc_append_results(&f->result->arena, &f->result->resolved_calls, &out);
    pxc_append_synthetic_calls(&f->result->arena, &f->result->calls, &synthetic_calls);
    pxc_scratch_give(PXC_SCRATCH_DISPATCH, &scratch);
}

static void pxc_walk_defs(const pxc_engine_t *e, const pxc_file_t *f, CBMLSPDef *defs,
                          int def_count) {
    if (!e || !e->run_one) {
        return;
    }
    CBMArena scratch;
    pxc_scratch_take(PXC_SCRATCH_DISPATCH, &scratch);
    CBMResolvedCallArray out;
    memset(&out, 0, sizeof(out));
    CBMCallArray synthetic_calls;
    memset(&synthetic_calls, 0, sizeof(synthetic_calls));
    pxc_walk_t walk = {.defs = defs,
                       .def_count = def_count,
                       .scratch = &scratch,
                       .out = &out,
                       .synthetic = &synthetic_calls};
    e->run_one(f, &walk);
    pxc_append_results(&f->result->arena, &f->result->resolved_calls, &out);
    pxc_append_synthetic_calls(&f->result->arena, &f->result->calls, &synthetic_calls);
    pxc_scratch_give(PXC_SCRATCH_DISPATCH, &scratch);
}

void cbm_pxc_run_one(CBMLanguage lang, CBMFileResult *r, const char *source, int source_len,
                     const char *module_qn, CBMLSPDef *defs, int def_count, const char **imp_names,
                     const char **imp_qns, int imp_count) {
    pxc_file_t f = {.lang = lang,
                    .result = r,
                    .source = source,
                    .source_len = source_len,
                    .module_qn = module_qn,
                    .imp_keys = imp_names,
                    .imp_vals = imp_qns,
                    .imp_count = imp_count};
    pxc_walk_defs(pxc_engine_for(lang), &f, defs, def_count);
}

/* Per-file cross-LSP dispatch, shared by the PARALLEL resolve worker and the
 * SEQUENTIAL driver. One code path = one semantics: resolve through the
 * engine's shared prebuilt registry when there is one (per-file OVERLAY
 * pattern — no registry build, no finalize); otherwise filter the global defs
 * down to the file's own+imported modules via the module-def index and run
 * the engine's per-file registry build over the FILTERED defs. The full def
 * list per file would be O(files x defs).
 *
 * `rust_shared_get` supplies the lazily-built shared registry of the engine
 * whose registry is lazy (Rust; the parallel resolver owns its once-guard);
 * NULL means "no shared registry available" and such files take the per-file
 * build. */
/* Per-file registry-build cost counters (#1669). Surfaced by pass_parallel at
 * end of resolve. */
_Atomic uint64_t g_pxc_defs_registered = 0;
_Atomic uint64_t g_pxc_build_files = 0;
_Atomic uint64_t g_pxc_filter_files = 0;
_Atomic uint64_t g_pxc_filter_failed = 0;

void cbm_pxc_filter_stats(uint64_t *defs_registered, uint64_t *build_files, uint64_t *filter_files,
                          uint64_t *filter_failed) {
    if (defs_registered)
        *defs_registered = atomic_load_explicit(&g_pxc_defs_registered, memory_order_relaxed);
    if (build_files)
        *build_files = atomic_load_explicit(&g_pxc_build_files, memory_order_relaxed);
    if (filter_files)
        *filter_files = atomic_load_explicit(&g_pxc_filter_files, memory_order_relaxed);
    if (filter_failed)
        *filter_failed = atomic_load_explicit(&g_pxc_filter_failed, memory_order_relaxed);
}

/* A file the extractor marked lsp_skipped (its parse alone used more than its
 * share of the per-file budget) takes no cross-file resolve either: the same
 * tree the per-file walk could not afford. One check for every language and
 * both drivers. */
void cbm_pxc_dispatch_file(CBMLanguage lang, CBMFileResult *result, const char *source,
                           int source_len, const char *rel, const char *def_module,
                           const CBMCrossLspRegistries *cross_registries,
                           const CBMModuleDefIndex *module_def_index, CBMLSPDef *all_defs,
                           int all_def_count, const char **imp_keys, const char **imp_vals,
                           int imp_count, CBMTypeRegistry *(*rust_shared_get)(void *),
                           void *rust_shared_ctx) {
    if (!result || result->lsp_skipped) {
        return;
    }
    const pxc_engine_t *e = pxc_engine_for(lang);
    pxc_file_t f = {.lang = lang,
                    .result = result,
                    .source = source,
                    .source_len = source_len,
                    .module_qn = def_module,
                    .imp_keys = imp_keys,
                    .imp_vals = imp_vals,
                    .imp_count = imp_count};
    void *prebuilt = cbm_pxc_registry_for_lang(cross_registries, lang);
    if (prebuilt && e && e->run_with_registry) {
        pxc_walk_registry(e, &f, prebuilt, !e->registry_own);
        return;
    }
    /* Fallback: gopls per-file filter + per-file registry build. An engine
     * with unfiltered_defs always resolves against the FULL def universe: its
     * lazily built shared registry when available, else a full per-file
     * build. */
    CBMLSPDef *filtered = NULL;
    CBMLSPDef *file_defs = all_defs;
    int file_def_count = all_def_count;
    if (module_def_index && !(e && e->unfiltered_defs)) {
        int filtered_count = 0;
        bool filter_succeeded = false;
        filtered = cbm_pxc_filter_defs_for_file(module_def_index, all_defs, def_module, imp_vals,
                                                imp_count, &filtered_count, &filter_succeeded);
        if (filter_succeeded) {
            file_defs = filtered;
            file_def_count = filtered_count;
        }
        atomic_fetch_add_explicit(&g_pxc_filter_files, 1, memory_order_relaxed);
        if (!filter_succeeded) {
            atomic_fetch_add_explicit(&g_pxc_filter_failed, 1, memory_order_relaxed);
        }
    }
    /* Per-file registry build cost is driven by THIS number. If it tracks the
     * corpus instead of the file's own module + imports, cross-file LSP is
     * O(files x corpus_defs) — see #1669. */
    atomic_fetch_add_explicit(&g_pxc_defs_registered, (uint64_t)file_def_count,
                              memory_order_relaxed);
    atomic_fetch_add_explicit(&g_pxc_build_files, 1, memory_order_relaxed);
    CBMTypeRegistry *lazy = e && e->registry_lazy && e->run_with_registry && rust_shared_get
                                ? rust_shared_get(rust_shared_ctx)
                                : NULL;
    if (lazy) {
        pxc_walk_registry(e, &f, lazy, false);
    } else {
        pxc_walk_defs(e, &f, file_defs, file_def_count);
    }
    cbm_free(CBM_MEM_CLASS_EXTRACT, filtered);
}

/* Parse the project's root Cargo.toml (if present) into `out_m`, using
 * `marena` for the manifest's owned strings. Returns true when a manifest
 * was parsed (a workspace root or any [package]/[dependencies]); false when
 * there is no readable Cargo.toml, leaving *out_m untouched. The resulting
 * manifest feeds cross-CRATE Rust resolution (#56): its [workspace].members
 * map lets `crate_a::foo` route to the member crate's def. */
bool cbm_pxc_build_rust_manifest(const cbm_pipeline_ctx_t *ctx, CBMArena *marena,
                                 CBMCargoManifest *out_m) {
    if (!ctx || !ctx->repo_path || !marena || !out_m)
        return false;
    char path[1024];
    int n = snprintf(path, sizeof(path), "%s/Cargo.toml", ctx->repo_path);
    if (n <= 0 || (size_t)n >= sizeof(path))
        return false;
    int toml_len = 0;
    char *toml = pxc_read_file(path, &toml_len);
    if (!toml || toml_len <= 0) {
        free(toml);
        return false;
    }
    memset(out_m, 0, sizeof(*out_m));
    cbm_cargo_parse(marena, toml, toml_len, out_m);
    free(toml); /* cargo parser copies into marena */
    return true;
}

int cbm_pipeline_pass_lsp_cross(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                                int file_count, CBMFileResult **cache) {
    if (!ctx) {
        return 0;
    }
    if (!files || file_count <= 0 || !cache) {
        return 0;
    }

    cbm_log_info("pass.start", "pass", "lsp_cross", "files", itoa_buf(file_count));

    /* Build the Rust workspace manifest once (only when the project has at
     * least one Rust file, to avoid an unconditional Cargo.toml read).
     * The manifest's strings live in `cargo_arena`; the resolver borrows
     * the pointer through the file-static set below. */
    bool have_rust = false;
    for (int i = 0; i < file_count; i++) {
        if (cache[i] && files[i].language == CBM_LANG_RUST) {
            have_rust = true;
        }
    }
    CBMArena cargo_arena;
    CBMCargoManifest cargo_manifest;
    bool have_manifest = false;
    if (have_rust) {
        cbm_arena_init(&cargo_arena);
        have_manifest = cbm_pxc_build_rust_manifest(ctx, &cargo_arena, &cargo_manifest);
        cbm_pxc_set_rust_manifest(have_manifest ? &cargo_manifest : NULL);
    }

    /* Per-file module QN cache so we don't recompute it once per def + once
     * per call. cbm_pipeline_fqn_module mallocs; freed at end. */
    char **def_modules = (char **)calloc((size_t)file_count, sizeof(char *));
    if (!def_modules) {
        cbm_log_error("pass.err", "pass", "lsp_cross", "phase", "alloc");
        if (have_rust) {
            cbm_pxc_set_rust_manifest(NULL);
            cbm_arena_destroy(&cargo_arena);
        }
        return 0;
    }

    int def_count = 0;
    int *def_starts =
        (int *)cbm_calloc(CBM_MEM_CLASS_EXTRACT, ((size_t)file_count + 1) * sizeof(int));
    /* The defs own their strings in the caller-owned seq_cross_arena, which
     * the registries and later passes already borrow from (see below). */
    if (!ctx->seq_cross_arena_live) {
        cbm_arena_init(&ctx->seq_cross_arena);
        ctx->seq_cross_arena_live = true;
    }
    CBMLSPDef *all_defs =
        cbm_pxc_collect_all_defs(ctx, &ctx->seq_cross_arena, cache, files, file_count,
                                 ctx->project_name, def_modules, &def_count, def_starts);
    if (def_count == CBM_PXC_DEFS_OVER_BUDGET) {
        cbm_free(CBM_MEM_CLASS_EXTRACT, def_starts);
        free(all_defs);
        for (int i = 0; i < file_count; i++) {
            free(def_modules[i]);
        }
        free(def_modules);
        if (have_rust) {
            cbm_pxc_set_rust_manifest(NULL);
            cbm_arena_destroy(&cargo_arena);
        }
        return CBM_PIPELINE_ABORT_OVER_BUDGET;
    }
    /* Same seam as the parallel driver: serialize per-file surfaces while the
     * result cache is alive. Failure only degrades to a full rebuild on the
     * next incremental run. */
    if (ctx->pipeline && all_defs && def_starts) {
        cbm_lsp_surface_row_t *surface_rows = NULL;
        int surface_count = 0;
        if (cbm_lsp_surface_build_rows(ctx, ctx->project_name, cache, files, file_count, all_defs,
                                       def_starts, &surface_rows, &surface_count) == 0) {
            cbm_pipeline_set_lsp_surfaces(ctx->pipeline, surface_rows, surface_count);
        }
    }
    cbm_free(CBM_MEM_CLASS_EXTRACT, def_starts);

    /* Shared prepare (mirrors run_parallel_pipeline): inverted module-def
     * index + per-language shared registries, built ONCE for the whole pass.
     * The per-file loop below then dispatches through the SAME helper the
     * parallel resolve worker uses. The registries live in the
     * CALLER-OWNED ctx->seq_cross_arena: resolved_calls may borrow registry
     * strings that the later calls pass still reads, so the arena must
     * outlive this pass (run_sequential_pipeline destroys it after all
     * passes; freeing here was a pass_calls use-after-free). */
    CBMModuleDefIndex *module_def_index =
        all_defs ? cbm_pxc_build_module_def_index(all_defs, def_count) : NULL;
    CBMCrossLspRegistries cross_registries;
    memset(&cross_registries, 0, sizeof(cross_registries));
    if (all_defs) {
        CBMArena *xa = &ctx->seq_cross_arena;
        if (!ctx->seq_cross_arena_live) {
            cbm_arena_init(xa);
            ctx->seq_cross_arena_live = true;
        }
        cbm_pxc_build_cross_registries(xa, all_defs, def_count, &cross_registries);
    }

    int processed = 0;
    int skipped_no_lsp = 0;
    int skipped_no_source = 0;
    int per_lang_calls = 0;

    for (int i = 0; i < file_count; i++) {
        if (!cache[i])
            continue;
        CBMLanguage lang = files[i].language;
        if (!cbm_pxc_has_cross_lsp(lang)) {
            skipped_no_lsp++;
            continue;
        }

        int source_len = 0;
        char *source = pxc_read_file(files[i].path, &source_len);
        if (!source || source_len <= 0) {
            free(source);
            skipped_no_source++;
            continue;
        }

        if (!def_modules[i]) {
            def_modules[i] = cbm_pipeline_fqn_module(ctx->project_name, files[i].rel_path);
        }

        const char **imp_keys = NULL;
        const char **imp_vals = NULL;
        int imp_count = 0;
        cbm_pxc_build_import_map(ctx->gbuf, ctx->project_name, files[i].rel_path, lang, cache[i],
                                 &imp_keys, &imp_vals, &imp_count);

        bool had_error = cache[i]->has_error;
        cbm_crash_marker_enter(files[i].rel_path);
        cbm_pxc_dispatch_file(lang, cache[i], source, source_len, files[i].rel_path, def_modules[i],
                              &cross_registries, module_def_index, all_defs, def_count, imp_keys,
                              imp_vals, imp_count, NULL, NULL);
        cbm_crash_marker_leave();
        if (!had_error && cache[i]->has_error && ctx->pipeline)
            cbm_pipeline_add_file_error(ctx->pipeline, files[i].rel_path, cache[i]->error_msg,
                                        "lsp_skipped");
        per_lang_calls++;
        processed++;

        cbm_pxc_free_import_map(imp_keys, imp_vals, imp_count);
        free(source);
    }

    cbm_pxc_free_module_def_index(module_def_index);
    free(all_defs);
    /* The module-QN strings are borrowed by the shared cross registries in
     * ctx->seq_cross_arena, which deliberately outlive this pass so that
     * pass_calls can read borrowed registry strings. Freeing the strings here
     * while keeping the registries alive was a use-after-free (pass_calls
     * strcmp on a freed module QN, caught by ASan on the kernel corpus tier).
     * Ownership transfers to the ctx; released beside the arena. */
    ctx->seq_cross_def_modules = def_modules;
    ctx->seq_cross_def_module_count = file_count;

    /* Drop the borrowed manifest pointer before its arena dies, so a later
     * pass (or a stale thread-local) can never read freed manifest memory. */
    if (have_rust) {
        cbm_pxc_set_rust_manifest(NULL);
        cbm_arena_destroy(&cargo_arena);
    }
    (void)have_manifest;

    cbm_log_info("pass.done", "pass", "lsp_cross", "files_processed", itoa_buf(processed),
                 "files_skipped_no_lsp", itoa_buf(skipped_no_lsp), "files_skipped_no_source",
                 itoa_buf(skipped_no_source), "defs_total", itoa_buf(def_count), "lsp_calls",
                 itoa_buf(per_lang_calls));
    return 0;
}

/* ── Per-module def index (gopls "package summary" pattern) ──── */

typedef struct {
    int count;
    int cap;
    int *indices; /* malloc'd; indices into the caller's all_defs[] */
} pxc_module_entry_t;

struct CBMModuleDefIndex {
    CBMHashTable *ht; /* module_qn → pxc_module_entry_t* */
    int def_count;    /* total entries in the all_defs[] array */
};

/* cbm_ht_foreach callback: free each pxc_module_entry_t. */
static void pxc_module_entry_free_cb(const char *key, void *value, void *userdata) {
    (void)key;
    (void)userdata;
    pxc_module_entry_t *e = (pxc_module_entry_t *)value;
    if (!e)
        return;
    free(e->indices);
    free(e);
}
static pxc_module_entry_t *pxc_module_entry_get_or_create(CBMHashTable *ht, const char *key) {
    if (!ht || !key || !key[0]) {
        return NULL;
    }
    pxc_module_entry_t *e = (pxc_module_entry_t *)cbm_ht_get(ht, key);
    if (e) {
        return e;
    }
    e = (pxc_module_entry_t *)calloc(1, sizeof(*e));
    if (!e) {
        return NULL;
    }
    e->cap = 8;
    e->indices = (int *)calloc((size_t)e->cap, sizeof(*e->indices));
    if (!e->indices) {
        free(e);
        return NULL;
    }
    cbm_ht_set(ht, key, e);
    return e;
}

static void pxc_module_entry_add_index(pxc_module_entry_t *e, int index) {
    if (!e) {
        return;
    }
    if (e->count >= e->cap) {
        int new_cap = e->cap * 2;
        int *new_indices = (int *)realloc(e->indices, (size_t)new_cap * sizeof(*new_indices));
        if (!new_indices) {
            return;
        }
        e->indices = new_indices;
        e->cap = new_cap;
    }
    e->indices[e->count++] = index;
}

static int pxc_mark_entry_defs(bool *selected, const pxc_module_entry_t *e) {
    if (!selected || !e) {
        return 0;
    }
    int added = 0;
    for (int j = 0; j < e->count; j++) {
        int idx = e->indices[j];
        if (selected[idx]) {
            continue;
        }
        selected[idx] = true;
        added++;
    }
    return added;
}

static void pxc_mark_module_defs(const CBMModuleDefIndex *idx, bool *selected,
                                 const char *module_qn, int *total) {
    if (!idx || !idx->ht || !module_qn || !module_qn[0]) {
        return;
    }
    pxc_module_entry_t *e = (pxc_module_entry_t *)cbm_ht_get(idx->ht, module_qn);
    int added = pxc_mark_entry_defs(selected, e);
    if (total) {
        *total += added;
    }
}

/* Import maps bind source locals to semantic targets. An import of a symbol
 * carries a symbol QN (`project.module.Class` / `project.module.function`),
 * while the def index is keyed by the declaring file module
 * (`project.module`). Select the nearest materialized module prefix; the
 * language registry still has to prove the full target QN before an edge is
 * emitted, so this broadens the candidate set without weakening precision. */
static bool pxc_mark_import_defs(const CBMModuleDefIndex *idx, bool *selected,
                                 const char *import_qn, int *total) {
    if (!idx || !idx->ht || !import_qn || !import_qn[0]) {
        return true;
    }
    size_t import_len = strlen(import_qn);
    char *candidate = (char *)malloc(import_len + 1);
    if (!candidate)
        return false;
    memcpy(candidate, import_qn, import_len + 1);
    for (;;) {
        pxc_module_entry_t *entry = (pxc_module_entry_t *)cbm_ht_get(idx->ht, candidate);
        if (entry) {
            int added = pxc_mark_entry_defs(selected, entry);
            if (total) {
                *total += added;
            }
            break;
        }
        char *dot = strrchr(candidate, '.');
        if (!dot) {
            break;
        }
        *dot = '\0';
    }
    free(candidate);
    return true;
}

CBMModuleDefIndex *cbm_pxc_build_module_def_index(CBMLSPDef *all_defs, int def_count) {
    if (!all_defs || def_count <= 0) {
        return NULL;
    }

    CBMHashTable *ht = cbm_ht_create(64);
    if (!ht) {
        return NULL;
    }

    for (int i = 0; i < def_count; i++) {
        pxc_module_entry_add_index(pxc_module_entry_get_or_create(ht, all_defs[i].def_module_qn),
                                   i);
    }

    CBMModuleDefIndex *idx = (CBMModuleDefIndex *)calloc(1, sizeof(*idx));
    if (!idx) {
        cbm_ht_foreach(ht, pxc_module_entry_free_cb, NULL);
        cbm_ht_free(ht);
        return NULL;
    }
    idx->ht = ht;
    idx->def_count = def_count;
    return idx;
}

void cbm_pxc_free_module_def_index(CBMModuleDefIndex *idx) {
    if (!idx) {
        return;
    }
    if (idx->ht) {
        cbm_ht_foreach(idx->ht, pxc_module_entry_free_cb, NULL);
        cbm_ht_free(idx->ht);
    }
    free(idx);
}

CBMLSPDef *cbm_pxc_filter_defs_for_file(const CBMModuleDefIndex *idx, CBMLSPDef *all_defs,
                                        const char *own_module, const char *const *imp_qns,
                                        int imp_count, int *out_count, bool *out_success) {
    if (out_count) {
        *out_count = 0;
    }
    if (out_success) {
        *out_success = false;
    }
    if (!idx || !idx->ht || !all_defs || !out_count || !out_success || idx->def_count <= 0) {
        return NULL;
    }

    bool *selected =
        (bool *)cbm_calloc(CBM_MEM_CLASS_EXTRACT, (size_t)idx->def_count * sizeof(*selected));
    if (!selected) {
        return NULL;
    }

    int total = 0;
    pxc_mark_module_defs(idx, selected, own_module, &total);
    for (int i = 0; i < imp_count; i++) {
        if (!pxc_mark_import_defs(idx, selected, imp_qns[i], &total)) {
            goto failed; /* out_success remains false: dispatcher uses all_defs */
        }
    }
    if (total == 0) {
        cbm_free(CBM_MEM_CLASS_EXTRACT, selected);
        *out_success = true;
        return NULL;
    }

    CBMLSPDef *out =
        (CBMLSPDef *)cbm_alloc(CBM_MEM_CLASS_EXTRACT, (size_t)total * sizeof(CBMLSPDef));
    if (!out) {
        goto failed;
    }

    int n = 0;
    for (int i = 0; i < idx->def_count; i++) {
        if (selected[i]) {
            out[n++] = all_defs[i];
        }
    }
    *out_count = n;
    *out_success = true;
    cbm_free(CBM_MEM_CLASS_EXTRACT, selected);
    return out;
failed:
    cbm_free(CBM_MEM_CLASS_EXTRACT, selected);
    return NULL;
}
