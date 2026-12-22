/*
 * pass_semantic.c — Semantic edge passes: INHERITS, DECORATES, IMPLEMENTS.
 *
 * Operates on already-extracted nodes in the graph buffer:
 *   - INHERITS: Class/Interface → base class (from base_classes in extraction)
 *   - DECORATES: Function/Method → decorator function (from decorators in extraction)
 *   - IMPLEMENTS: Struct/Class → Interface (explicit base_classes + Rust impl)
 *
 * These passes re-extract files to access base_classes, decorators, and impl_traits data
 * since that information is in CBMDefinition fields, not stored in node properties JSON.
 *
 * Depends on: pass_definitions having populated the registry and graph buffer
 */
#include "foundation/constants.h"
#include "foundation/mem_core.h"
#include "foundation/str_util.h" // cbm_json_escape
#include "pipeline/pipeline.h"
#include <stdint.h>
#include "pipeline/pipeline_internal.h"
#include "graph_buffer/graph_buffer.h"
#include "foundation/log.h"
#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/limits.h"
#include "cbm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *read_file(const char *path, int *out_len) {
    *out_len = -1; /* unknown/read failure; zero is a proven empty file */
    FILE *f = cbm_fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    (void)fseek(f, 0, SEEK_END);
    long size = ftell(f);
    (void)fseek(f, 0, SEEK_SET);
    if (size <= 0 || size > cbm_max_file_bytes()) { /* generous, env-configurable cap (B4) */
        if (size == 0) {
            *out_len = 0;
        }
        (void)fclose(f);
        return NULL;
    }
    /* +pad: tree-sitter lexer lookahead reads past EOF; keep it in-bounds */
    enum { CBM_TS_LOOKAHEAD_PAD = 16 };
    char *buf = cbm_alloc(CBM_MEM_CLASS_SEMANTIC, (size_t)size + CBM_TS_LOOKAHEAD_PAD);
    if (!buf) {
        (void)fclose(f);
        return NULL;
    }
    size_t nread = fread(buf, SKIP_ONE, size, f);
    (void)fclose(f);
    if (nread > (size_t)size) {
        nread = (size_t)size;
    }
    memset(buf + nread, 0, CBM_TS_LOOKAHEAD_PAD);
    *out_len = (int)nread;
    return buf;
}

static const char *itoa_log(int val) {
    enum { RING_BUF_COUNT = 4, RING_BUF_MASK = 3 };
    static CBM_TLS char bufs[RING_BUF_COUNT][CBM_SZ_32];
    static CBM_TLS int idx = 0;
    int i = idx;
    idx = (idx + SKIP_ONE) & RING_BUF_MASK;
    snprintf(bufs[i], sizeof(bufs[i]), "%d", val);
    return bufs[i];
}

/* Build per-file import map from cached extraction result or graph buffer edges. */
static int build_import_map(cbm_pipeline_ctx_t *ctx, const char *rel_path,
                            const CBMFileResult *result, const char ***out_keys,
                            const char ***out_vals, int *out_count) {
    *out_keys = NULL;
    *out_vals = NULL;
    *out_count = 0;

    /* Fast path: build from cached extraction result (no JSON parsing) */
    if (result && result->imports.count > 0) {
        const char **keys =
            cbm_calloc(CBM_MEM_CLASS_SEMANTIC,
                       (size_t)((size_t)result->imports.count) * (sizeof(const char *)));
        const char **vals =
            cbm_calloc(CBM_MEM_CLASS_SEMANTIC,
                       (size_t)((size_t)result->imports.count) * (sizeof(const char *)));
        int count = 0;

        for (int i = 0; i < result->imports.count; i++) {
            const CBMImport *imp = &result->imports.items[i];
            if (!imp->local_name || !imp->local_name[0] || !imp->module_path) {
                continue;
            }
            char *target_qn = cbm_pipeline_fqn_module(ctx->project_name, imp->module_path);
            const cbm_gbuf_node_t *target = cbm_gbuf_find_by_qn(ctx->gbuf, target_qn);
            free(target_qn);
            if (!target) {
                continue;
            }
            keys[count] = cbm_mem_strdup(CBM_MEM_CLASS_SEMANTIC, imp->local_name);
            vals[count] = target->qualified_name;
            count++;
        }

        *out_keys = keys;
        *out_vals = vals;
        *out_count = count;
        return 0;
    }

    /* Slow path: scan graph buffer IMPORTS edges + parse JSON properties. Only a
     * file with no extracted import reaches it. */
    char *file_qn = cbm_pipeline_fqn_compute(ctx->project_name, rel_path, "__file__");
    const cbm_gbuf_node_t *file_node = cbm_gbuf_find_by_qn(ctx->gbuf, file_qn);
    free(file_qn);
    if (!file_node) {
        return 0;
    }

    const cbm_gbuf_edge_t **edges = NULL;
    int edge_count = 0;
    int rc = cbm_gbuf_find_edges_by_source_type(ctx->gbuf, file_node->id, "IMPORTS", &edges,
                                                &edge_count);
    if (rc != 0 || edge_count == 0) {
        return 0;
    }

    const char **keys =
        cbm_calloc(CBM_MEM_CLASS_SEMANTIC, (size_t)(edge_count) * (sizeof(const char *)));
    const char **vals =
        cbm_calloc(CBM_MEM_CLASS_SEMANTIC, (size_t)(edge_count) * (sizeof(const char *)));
    int count = 0;

    for (int i = 0; i < edge_count; i++) {
        const cbm_gbuf_edge_t *e = edges[i];
        const cbm_gbuf_node_t *target = cbm_gbuf_find_by_id(ctx->gbuf, e->target_id);
        if (!target || !e->properties_json) {
            continue;
        }

        const char *start = strstr(e->properties_json, "\"local_name\":\"");
        if (start) {
            start += strlen("\"local_name\":\"");
            const char *end = strchr(start, '"');
            if (end && end > start) {
                /* free_import_map releases every key through the memory core,
                 * so this key comes from it too, like the fast path's. */
                size_t len = (size_t)(end - start);
                char *key = cbm_alloc(CBM_MEM_CLASS_SEMANTIC, len + SKIP_ONE);
                if (key) {
                    memcpy(key, start, len);
                    key[len] = '\0';
                    keys[count] = key;
                    vals[count] = target->qualified_name;
                    count++;
                }
            }
        }
    }

    *out_keys = keys;
    *out_vals = vals;
    *out_count = count;
    return 0;
}

static void free_import_map(const char **keys, const char **vals, int count) {
    if (keys) {
        for (int i = 0; i < count; i++) {
            cbm_free(CBM_MEM_CLASS_SEMANTIC, (void *)keys[i]);
        }
        cbm_free(CBM_MEM_CLASS_SEMANTIC, (void *)keys);
    }
    if (vals) {
        cbm_free(CBM_MEM_CLASS_SEMANTIC, (void *)vals);
    }
}

/* Resolve a class/type name through the registry. Returns borrowed QN or NULL. */
static const char *resolve_as_class(const cbm_registry_t *reg, const char *name,
                                    const char *module_qn, const char **imp_keys,
                                    const char **imp_vals, int imp_count, CBMLanguage lang) {
    cbm_resolution_t res =
        cbm_registry_resolve_base(reg, name, module_qn, imp_keys, imp_vals, imp_count, lang);
    if (!res.qualified_name || res.qualified_name[0] == '\0') {
        return NULL;
    }

    /* Verify it's a type-like container (Class/Struct/Interface/Enum/Type/Trait):
     * a base/embedded type, impl receiver, or inheritance target must resolve to
     * one of these. Struct included so Rust `impl Trait for S` resolves. */
    const char *label = cbm_registry_label_of(reg, res.qualified_name);
    if (!cbm_label_is_type_like(label)) {
        return NULL;
    }
    return res.qualified_name;
}

/* Extract decorator function name from the raw attribute/annotation text.
 * Handles the per-language surface syntaxes:
 *   C#:         "[Log]" / "[Log(...)]"  → "Log"
 *   Rust:       "#[derive(Debug)]"      → "derive"
 *               "#[allow(dead_code)]"   → "allow"
 * Returns the leading identifier path, stopping at the first '(' or '['
 * argument list and trimming any wrapping bracket/`#` punctuation. */
static void extract_decorator_func(const char *dec, char *out, size_t outsz) {
    out[0] = '\0';
    if (!dec) {
        return;
    }
    const char *start = dec;
    /* Strip leading sigils: '#' + '[' (Rust), or a bare '[' (C# attribute). */
    while (*start == '#' || *start == '[' || *start == ' ') {
        start++;
    }
    /* The name ends at the first argument list ('(' or '[') or wrapper ']'. */
    size_t len = 0;
    while (start[len] && start[len] != '(' && start[len] != '[' && start[len] != ']' &&
           start[len] != ' ' && start[len] != ',') {
        len++;
    }
    if (len == 0 || len >= outsz) {
        return;
    }
    memcpy(out, start, len);
    out[len] = '\0';
}

/* Build the QN of the synthetic node that stands in for an external/stdlib
 * decorator whose target is not a local symbol (Rust `#[derive(Debug)]`, C#
 * `[Serializable]`, ...).  Namespaced with `<decorator:` so it can never collide with a real
 * symbol and so all uses of the same decorator name across a project dedupe to
 * one node by QN. */
static void synth_decorator_qn(const char *func_name, char *out, size_t outsz) {
    snprintf(out, outsz, "<decorator:%s>", func_name);
}

/* Process INHERITS + DECORATES edges for one definition. */
/* Resolve one decorator and create DECORATES edge. */
static void resolve_decorator(cbm_pipeline_ctx_t *ctx, const cbm_gbuf_node_t *node,
                              const char *decorator, const char *module_qn, const char **imp_keys,
                              const char **imp_vals, int imp_count, int *count, CBMLanguage lang) {
    char func_name[CBM_SZ_256];
    extract_decorator_func(decorator, func_name, sizeof(func_name));
    if (func_name[0] == '\0') {
        return;
    }
    cbm_resolution_t res = cbm_registry_resolve_lang(ctx->registry, func_name, module_qn, imp_keys,
                                                     imp_vals, imp_count, lang);
    if ((!res.qualified_name || res.qualified_name[0] == '\0') && !strchr(func_name, '.')) {
        /* C# attributes are referenced by their short name (`[Log]`) but declared
         * with the conventional `Attribute` suffix (`class LogAttribute`).  Retry
         * with the suffix appended so the declaration resolves. */
        char with_suffix[CBM_SZ_256];
        int wn = snprintf(with_suffix, sizeof(with_suffix), "%sAttribute", func_name);
        if (wn > 0 && (size_t)wn < sizeof(with_suffix)) {
            res = cbm_registry_resolve_lang(ctx->registry, with_suffix, module_qn, imp_keys,
                                            imp_vals, imp_count, lang);
        }
    }
    const cbm_gbuf_node_t *dec = NULL;
    if (res.qualified_name && res.qualified_name[0] != '\0') {
        dec = cbm_gbuf_find_by_qn(ctx->gbuf, res.qualified_name);
    }
    /* A qualified Rust proc-macro path can collide with the decorated
     * function's own name: resolving `#[tokio::main]` from module `main`
     * may fall back from `tokio::main` to same-module `main`.  That is not a
     * local decorator target (and the self-edge is discarded below), so keep
     * the full external spelling by materialising the synthetic decorator. */
    if (dec && dec->id == node->id && decorator[0] == '#' && decorator[1] == '[' &&
        strstr(func_name, "::")) {
        dec = NULL;
    }
    if (!dec) {
        /* The decorator target is not a local symbol (external attribute /
         * stdlib annotation / proc-macro derive).  Materialise a synthetic
         * "Decorator" node so the DECORATES relation is still recorded.
         * Upsert dedupes by QN, so every use of the same decorator name shares
         * one node (one extra node per distinct external decorator, project-
         * wide).  Created in the single-threaded semantic pass, so direct
         * ctx->gbuf mutation is safe here. */
        char syn_qn[CBM_SZ_512];
        synth_decorator_qn(func_name, syn_qn, sizeof(syn_qn));
        int64_t syn_id =
            cbm_gbuf_upsert_node(ctx->gbuf, "Decorator", func_name, syn_qn, "", 0, 0, "{}");
        if (syn_id != 0) {
            dec = cbm_gbuf_find_by_qn(ctx->gbuf, syn_qn);
        }
    }
    if (dec && node->id != dec->id) {
        /* Decorator source text can contain quotes and raw newlines — escape
         * it or the edge properties JSON is malformed (twin of the parallel
         * path in pass_parallel.c). */
        char esc_dec[CBM_SZ_256];
        cbm_json_escape(esc_dec, sizeof(esc_dec), decorator);
        char props[CBM_SZ_512];
        snprintf(props, sizeof(props), "{\"decorator\":\"%s\"}", esc_dec);
        cbm_gbuf_insert_edge(ctx->gbuf, node->id, dec->id, "DECORATES", props);
        /* Ensure a reference edge exists so the decorator appears in usage queries
         * without being misclassified as a real call by downstream passes. */
        cbm_gbuf_insert_edge(ctx->gbuf, node->id, dec->id, "USAGE", "{}");
        (*count)++;
    }
}

static const cbm_gbuf_node_t *sem_resolve_base(const cbm_pipeline_ctx_t *ctx,
                                               const CBMDefinition *def, int b,
                                               const cbm_base_scope_t *scope) {
    const char *qn =
        resolve_as_class(ctx->registry, def->base_classes[b], scope->module_qn, scope->imp_keys,
                         scope->imp_vals, scope->imp_count, scope->lang);
    return qn ? cbm_gbuf_find_by_qn(ctx->gbuf, qn) : NULL;
}

int cbm_semantic_base_edges(const cbm_pipeline_ctx_t *ctx, cbm_gbuf_t *edges,
                            const CBMDefinition *def, const cbm_gbuf_node_t *node,
                            const cbm_base_scope_t *scope) {
    int count = 0;
    for (int b = 0; def->base_classes && def->base_classes[b]; b++) {
        const cbm_gbuf_node_t *base = sem_resolve_base(ctx, def, b, scope);
        if (base && node->id != base->id) {
            cbm_gbuf_insert_edge(edges, node->id, base->id, cbm_semantic_base_edge_type(base),
                                 "{}");
            count++;
        }
    }
    return count;
}

static void sem_process_def_edges(cbm_pipeline_ctx_t *ctx, const CBMDefinition *def,
                                  const cbm_base_scope_t *scope, int *inherits_count,
                                  int *decorates_count) {
    if (!def->qualified_name) {
        return;
    }
    const cbm_gbuf_node_t *node = cbm_gbuf_find_by_qn(ctx->gbuf, def->qualified_name);
    if (!node) {
        return;
    }
    *inherits_count += cbm_semantic_base_edges(ctx, ctx->gbuf, def, node, scope);
    if (def->decorators) {
        for (int dc = 0; def->decorators[dc]; dc++) {
            resolve_decorator(ctx, node, def->decorators[dc], scope->module_qn, scope->imp_keys,
                              scope->imp_vals, scope->imp_count, decorates_count, scope->lang);
        }
    }
}

/* Get extraction result from cache or re-extract. Sets *owned=true if caller must free. */
static CBMFileResult *sem_get_or_extract(cbm_pipeline_ctx_t *ctx, int file_idx,
                                         const cbm_file_info_t *fi, bool *owned) {
    *owned = false;
    if (ctx->result_cache && ctx->result_cache[file_idx]) {
        return ctx->result_cache[file_idx];
    }
    int source_len = 0;
    char *source = read_file(fi->path, &source_len);
    if (!source) {
        return NULL;
    }
    CBMIncludeScope include_scope = cbm_pipeline_include_scope(ctx);
    CBMFileResult *r =
        cbm_extract_file_ex(source, source_len, fi->language, ctx->project_name, fi->rel_path,
                            CBM_EXTRACT_BUDGET, NULL, NULL, &include_scope);
    cbm_free(CBM_MEM_CLASS_SEMANTIC, source);
    if (r) {
        *owned = true;
    }
    return r;
}

/* Resolve Rust impl traits for one file's extraction results. */
static int resolve_impl_traits(cbm_pipeline_ctx_t *ctx, const CBMFileResult *result,
                               const char *module_qn, const char **imp_keys, const char **imp_vals,
                               int imp_count) {
    int count = 0;
    for (int t = 0; t < result->impl_traits.count; t++) {
        CBMImplTrait *it = &result->impl_traits.items[t];
        if (!it->trait_name || !it->struct_name) {
            continue;
        }
        const char *trait_qn = resolve_as_class(ctx->registry, it->trait_name, module_qn, imp_keys,
                                                imp_vals, imp_count, CBM_LANG_RUST);
        if (!trait_qn) {
            continue;
        }
        const char *struct_qn = resolve_as_class(ctx->registry, it->struct_name, module_qn,
                                                 imp_keys, imp_vals, imp_count, CBM_LANG_RUST);
        if (!struct_qn) {
            continue;
        }
        const cbm_gbuf_node_t *tn = cbm_gbuf_find_by_qn(ctx->gbuf, trait_qn);
        const cbm_gbuf_node_t *sn = cbm_gbuf_find_by_qn(ctx->gbuf, struct_qn);
        if (tn && sn && tn->id != sn->id) {
            cbm_gbuf_insert_edge(ctx->gbuf, sn->id, tn->id, "IMPLEMENTS", "{}");
            count++;
        }
    }
    return count;
}

int cbm_pipeline_pass_semantic(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                               int file_count) {
    cbm_log_info("pass.start", "pass", "semantic", "files", itoa_log(file_count));

    int inherits_count = 0;
    int decorates_count = 0;
    int implements_count = 0;
    int errors = 0;

    for (int i = 0; i < file_count; i++) {
        if (cbm_pipeline_check_cancel(ctx)) {
            return CBM_NOT_FOUND;
        }

        const char *rel = files[i].rel_path;

        bool result_owned = false;
        CBMFileResult *result = sem_get_or_extract(ctx, i, &files[i], &result_owned);
        if (!result) {
            errors++;
            continue;
        }

        /* Build import map for resolution */
        const char **imp_keys = NULL;
        const char **imp_vals = NULL;
        int imp_count = 0;
        build_import_map(ctx, rel, result, &imp_keys, &imp_vals, &imp_count);
        char *module_qn = cbm_pipeline_fqn_module(ctx->project_name, rel);

        /* ── INHERITS + DECORATES from definitions ──────────────── */
        const cbm_base_scope_t scope = {
            files[i].language, module_qn, imp_keys, imp_vals, imp_count,
        };
        for (int d = 0; d < result->defs.count; d++) {
            sem_process_def_edges(ctx, &result->defs.items[d], &scope, &inherits_count,
                                  &decorates_count);
        }

        /* ── IMPLEMENTS from impl_traits (Rust) ─────────────────── */
        implements_count +=
            resolve_impl_traits(ctx, result, module_qn, imp_keys, imp_vals, imp_count);

        free(module_qn);
        free_import_map(imp_keys, imp_vals, imp_count);
        if (result_owned) {
            cbm_free_result(result);
        }
    }

    /* ── Explicit-language override detection (full graph, serial) ── */
    int overrides = cbm_pipeline_override_explicit(ctx);

    cbm_log_info("pass.done", "pass", "semantic", "inherits", itoa_log(inherits_count), "decorates",
                 itoa_log(decorates_count), "implements", itoa_log(implements_count), "overrides",
                 itoa_log(overrides), "errors", itoa_log(errors));
    return 0;
}

const char *cbm_semantic_base_edge_type(const cbm_gbuf_node_t *base_node) {
    return (base_node && base_node->label && strcmp(base_node->label, "Interface") == 0)
               ? "IMPLEMENTS"
               : "INHERITS";
}

/* ── Explicit OVERRIDE: nearest declaring ancestor (#1278) ──────────
 *
 * A method overrides the same-named method of its NEAREST ancestor that
 * declares one, not only of its direct base: `Leaf(Intermediate(Processor))`
 * with an Intermediate that redeclares nothing still binds
 * Leaf.process -> Processor.process.
 *
 * The walk is level-synchronous over explicit IMPLEMENTS/INHERITS edges:
 * level 1 is every direct base, level k+1 every not-yet-visited base of
 * level k. A method is bound to every declaring ancestor on the FIRST level
 * that has one and is not looked up further, so the edge set does not depend
 * on edge or node order (a diamond's two equally near declarations both
 * bind; its shared root binds once, via insert-edge dedup). Direct bases are
 * level 1, so every edge the direct-base-only matcher made is still made.
 * A visited set makes every ancestor enter the walk at most once: cycles and
 * self-loops in a malformed hierarchy terminate, and the level count can
 * never exceed the node count (the check below is only that invariant). */

typedef struct {
    int64_t *ids;
    int count;
    int cap;
} ovr_id_list_t;

static bool ovr_ids_push(ovr_id_list_t *list, int64_t id) {
    if (list->count == list->cap) {
        int cap = list->cap ? list->cap * 2 : 16;
        int64_t *grown =
            cbm_realloc(CBM_MEM_CLASS_SEMANTIC, list->ids, (size_t)cap * sizeof(int64_t));
        if (!grown) {
            return false;
        }
        list->ids = grown;
        list->cap = cap;
    }
    list->ids[list->count++] = id;
    return true;
}

static int ovr_cmp_id(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a;
    int64_t y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

/* Sort + unique in place. */
static void ovr_ids_normalize(ovr_id_list_t *list) {
    if (list->count < 2) {
        return;
    }
    qsort(list->ids, (size_t)list->count, sizeof(int64_t), ovr_cmp_id);
    int w = 1;
    for (int r = 1; r < list->count; r++) {
        if (list->ids[r] != list->ids[w - 1]) {
            list->ids[w++] = list->ids[r];
        }
    }
    list->count = w;
}

static bool ovr_ids_has(const ovr_id_list_t *sorted, int64_t id) {
    return sorted->count > 0 &&
           bsearch(&id, sorted->ids, (size_t)sorted->count, sizeof(int64_t), ovr_cmp_id) != NULL;
}

static const char *const ovr_base_edge_types[] = {"IMPLEMENTS", "INHERITS"};
enum { OVR_BASE_EDGE_TYPE_COUNT = 2 };

/* Append every explicit base of `node` to `out`. */
static bool ovr_push_bases(const cbm_gbuf_t *gb, int64_t node, ovr_id_list_t *out) {
    for (int t = 0; t < OVR_BASE_EDGE_TYPE_COUNT; t++) {
        const cbm_gbuf_edge_t **edges = NULL;
        int n = 0;
        cbm_gbuf_find_edges_by_source_type(gb, node, ovr_base_edge_types[t], &edges, &n);
        for (int e = 0; e < n; e++) {
            if (!ovr_ids_push(out, edges[e]->target_id)) {
                return false;
            }
        }
    }
    return true;
}

/* Bind each still-unbound method of the class to the same-named methods of
 * one ancestor. Marks nothing: a level's bindings are committed by the caller
 * after the whole level ran, so equally near declarations all bind. Matched by
 * name. */
static int ovr_match_ancestor(cbm_gbuf_t *gb, const cbm_gbuf_edge_t **cls_dm, int cls_dm_count,
                              const bool *bound, bool *bound_now, int64_t ancestor) {
    const cbm_gbuf_edge_t **base_dm = NULL;
    int base_dm_count = 0;
    cbm_gbuf_find_edges_by_source_type(gb, ancestor, "DEFINES_METHOD", &base_dm, &base_dm_count);
    int created = 0;
    for (int c = 0; c < cls_dm_count; c++) {
        if (bound[c]) {
            continue;
        }
        const cbm_gbuf_node_t *cm = cbm_gbuf_find_by_id(gb, cls_dm[c]->target_id);
        if (!cm || !cm->name) {
            continue;
        }
        for (int b = 0; b < base_dm_count; b++) {
            const cbm_gbuf_node_t *bm = cbm_gbuf_find_by_id(gb, base_dm[b]->target_id);
            if (bm && bm->name && cm->id != bm->id && strcmp(cm->name, bm->name) == 0) {
                cbm_gbuf_insert_edge(gb, cm->id, bm->id, "OVERRIDE", "{}");
                bound_now[c] = true;
                created++;
                break;
            }
        }
    }
    return created;
}

typedef struct {
    ovr_id_list_t visited; /* sorted */
    ovr_id_list_t level;
    ovr_id_list_t next;
    bool *bound;
    bool *bound_now;
    int flags_cap;
} ovr_walk_t;

static void ovr_walk_free(ovr_walk_t *w) {
    cbm_free(CBM_MEM_CLASS_SEMANTIC, w->visited.ids);
    cbm_free(CBM_MEM_CLASS_SEMANTIC, w->level.ids);
    cbm_free(CBM_MEM_CLASS_SEMANTIC, w->next.ids);
    cbm_free(CBM_MEM_CLASS_SEMANTIC, w->bound);
    cbm_free(CBM_MEM_CLASS_SEMANTIC, w->bound_now);
}

static bool ovr_walk_reserve_flags(ovr_walk_t *w, int n) {
    if (n <= w->flags_cap) {
        return true;
    }
    bool *b = cbm_realloc(CBM_MEM_CLASS_SEMANTIC, w->bound, (size_t)n * sizeof(bool));
    if (!b) {
        return false;
    }
    w->bound = b;
    bool *bn = cbm_realloc(CBM_MEM_CLASS_SEMANTIC, w->bound_now, (size_t)n * sizeof(bool));
    if (!bn) {
        return false;
    }
    w->bound_now = bn;
    w->flags_cap = n;
    return true;
}

/* Drop from `next` every id already visited, then add the rest to visited. */
static bool ovr_walk_advance(ovr_walk_t *w) {
    ovr_ids_normalize(&w->next);
    w->level.count = 0;
    for (int i = 0; i < w->next.count; i++) {
        int64_t id = w->next.ids[i];
        if (!ovr_ids_has(&w->visited, id) && !ovr_ids_push(&w->level, id)) {
            return false;
        }
    }
    for (int i = 0; i < w->level.count; i++) {
        if (!ovr_ids_push(&w->visited, w->level.ids[i])) {
            return false;
        }
    }
    ovr_ids_normalize(&w->visited);
    w->next.count = 0;
    return true;
}

/* All OVERRIDE edges of one class: walk its ancestors level by level until
 * every method is bound or the ancestors run out. */
static int ovr_class_overrides(cbm_gbuf_t *gb, int64_t cls_id, ovr_walk_t *w) {
    const cbm_gbuf_edge_t **cls_dm = NULL;
    int cls_dm_count = 0;
    cbm_gbuf_find_edges_by_source_type(gb, cls_id, "DEFINES_METHOD", &cls_dm, &cls_dm_count);
    if (cls_dm_count == 0 || !ovr_walk_reserve_flags(w, cls_dm_count)) {
        return 0;
    }
    memset(w->bound, 0, (size_t)cls_dm_count * sizeof(bool));
    memset(w->bound_now, 0, (size_t)cls_dm_count * sizeof(bool));
    w->visited.count = 0;
    w->next.count = 0;
    if (!ovr_ids_push(&w->visited, cls_id) || !ovr_push_bases(gb, cls_id, &w->next) ||
        !ovr_walk_advance(w)) {
        return 0;
    }
    int created = 0;
    int unbound = cls_dm_count;
    const int max_levels = cbm_gbuf_node_count(gb); /* invariant, never reached */
    for (int depth = 0; w->level.count > 0 && unbound > 0 && depth < max_levels; depth++) {
        for (int i = 0; i < w->level.count; i++) {
            created += ovr_match_ancestor(gb, cls_dm, cls_dm_count, w->bound, w->bound_now,
                                          w->level.ids[i]);
            if (!ovr_push_bases(gb, w->level.ids[i], &w->next)) {
                return created;
            }
        }
        for (int c = 0; c < cls_dm_count; c++) {
            if (w->bound_now[c] && !w->bound[c]) {
                w->bound[c] = true;
                unbound--;
            }
        }
        if (!ovr_walk_advance(w)) {
            return created;
        }
    }
    return created;
}

int cbm_pipeline_override_explicit(cbm_pipeline_ctx_t *ctx) {
    if (!ctx || !ctx->gbuf) {
        return 0;
    }
    /* Every class with at least one explicit base, once, in id order. */
    ovr_id_list_t classes = {0};
    for (int t = 0; t < OVR_BASE_EDGE_TYPE_COUNT; t++) {
        const cbm_gbuf_edge_t **edges = NULL;
        int edge_count = 0;
        cbm_gbuf_find_edges_by_type(ctx->gbuf, ovr_base_edge_types[t], &edges, &edge_count);
        for (int e = 0; e < edge_count; e++) {
            if (!ovr_ids_push(&classes, edges[e]->source_id)) {
                cbm_free(CBM_MEM_CLASS_SEMANTIC, classes.ids);
                return 0;
            }
        }
    }
    ovr_ids_normalize(&classes);

    int created = 0;
    ovr_walk_t walk = {0};
    for (int i = 0; i < classes.count; i++) {
        const cbm_gbuf_node_t *cls = cbm_gbuf_find_by_id(ctx->gbuf, classes.ids[i]);
        if (!cls) {
            continue;
        }
        created += ovr_class_overrides(ctx->gbuf, cls->id, &walk);
    }
    ovr_walk_free(&walk);
    cbm_free(CBM_MEM_CLASS_SEMANTIC, classes.ids);
    return created;
}
