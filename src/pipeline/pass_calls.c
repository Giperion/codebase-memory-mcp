/*
 * pass_calls.c — Resolve function/method calls into CALLS edges.
 *
 * For each discovered file:
 *   1. Re-extract calls (cbm_extract_file)
 *   2. Build per-file import map from IMPORTS edges in graph buffer
 *   3. Resolve each call via registry (import_map → same_module → unique → suffix)
 *   4. Create CALLS edges in graph buffer with confidence/strategy properties
 *
 * Depends on: pass_definitions having populated the registry and graph buffer
 */
#include "foundation/constants.h"

enum { PC_RING = 4, PC_RING_MASK = 3, PC_SINGLE_CANDIDATE_COUNT = 1 };
#include "pipeline/pipeline.h"
#include <stdint.h>
#include "pipeline/pipeline_internal.h"
#include "pipeline/lsp_resolve.h"
#include "graph_buffer/graph_buffer.h"
#include "foundation/log.h"
#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/limits.h"
#include "foundation/str_util.h"
#include "cbm.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Read entire file into heap-allocated buffer. Caller must free(). */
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
    char *buf = malloc((size_t)size + CBM_TS_LOOKAHEAD_PAD);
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

/* Format int for logging. Thread-safe via TLS. */
static const char *itoa_log(int val) {
    static CBM_TLS char bufs[PC_RING][CBM_SZ_32];
    static CBM_TLS int idx = 0;
    int i = idx;
    idx = (idx + SKIP_ONE) & PC_RING_MASK;
    snprintf(bufs[i], sizeof(bufs[i]), "%d", val);
    return bufs[i];
}

/* Build per-file import map from cached extraction result or graph buffer edges.
 * Returns parallel arrays of (local_name, module_qn) pairs. Caller frees. */
/* The "local_name":"value" of a JSON properties string, as a span of it;
 * false when absent or empty. */
static bool local_name_span_from_json(const char *props_json, const char **out, size_t *len) {
    if (!props_json) {
        return false;
    }
    const char *start = strstr(props_json, "\"local_name\":\"");
    if (!start) {
        return false;
    }
    start += strlen("\"local_name\":\"");
    const char *end = strchr(start, '"');
    if (!end || end <= start) {
        return false;
    }
    *out = start;
    *len = (size_t)(end - start);
    return true;
}

/* The graph node whose QN is cbm_pipeline_fqn_compute(project, rel_path, name),
 * or NULL. The one place this pass computes a transient QN for a lookup. */
static const cbm_gbuf_node_t *pc_find_by_computed_qn(const cbm_gbuf_t *gbuf, const char *project,
                                                     const char *rel_path, const char *name) {
    char *qn = cbm_pipeline_fqn_compute(project, rel_path, name);
    const cbm_gbuf_node_t *n = qn ? cbm_gbuf_find_by_qn(gbuf, qn) : NULL;
    free(qn);
    return n;
}

static int build_import_map(cbm_pipeline_ctx_t *ctx, const char *rel_path, CBMLanguage language,
                            const CBMFileResult *result, const char ***out_keys,
                            const char ***out_vals, int *out_count) {
    *out_keys = NULL;
    *out_vals = NULL;
    *out_count = 0;

    /* Fast path: build from cached extraction via the same resolver used for
     * IMPORTS edges. Do NOT use cbm_pipeline_fqn_module(module_path): a
     * module_path may name a symbol, which is not a filesystem rel-path and
     * misses the def node. */
    if (result && result->imports.count > 0) {
        const char **keys = calloc((size_t)result->imports.count, sizeof(const char *));
        const char **vals = calloc((size_t)result->imports.count, sizeof(const char *));
        int count = 0;
        char *file_qn = cbm_pipeline_fqn_compute(ctx->project_name, rel_path, "__file__");

        for (int i = 0; i < result->imports.count; i++) {
            const CBMImport *imp = &result->imports.items[i];
            if (!imp->local_name || !imp->local_name[0] || !imp->module_path) {
                continue;
            }
            const cbm_gbuf_node_t *target =
                cbm_pipeline_resolve_import_node(ctx, rel_path, file_qn, language, imp, NULL);
            if (!target) {
                continue;
            }
            keys[count] = strdup(imp->local_name);
            vals[count] = target->qualified_name; /* borrowed from gbuf */
            count++;
        }
        free(file_qn);

        if (count > 0) {
            *out_keys = keys;
            *out_vals = vals;
            *out_count = count;
            return 0;
        }
        free((void *)keys);
        free((void *)vals);
        /* Fall through to IMPORTS-edge scan when extraction paths did not
         * resolve (should be rare once resolve_import_node is used). */
    }

    /* Slow path: scan graph buffer IMPORTS edges + parse JSON properties */
    const cbm_gbuf_node_t *file_node =
        pc_find_by_computed_qn(ctx->gbuf, ctx->project_name, rel_path, "__file__");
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

    const char **keys = calloc(edge_count, sizeof(const char *));
    const char **vals = calloc(edge_count, sizeof(const char *));
    int count = 0;

    for (int i = 0; i < edge_count; i++) {
        const cbm_gbuf_edge_t *e = edges[i];
        const cbm_gbuf_node_t *target = cbm_gbuf_find_by_id(ctx->gbuf, e->target_id);
        if (!target) {
            continue;
        }
        const char *name = NULL;
        size_t name_len = 0;
        if (!local_name_span_from_json(e->properties_json, &name, &name_len)) {
            continue;
        }
        char *key = cbm_strndup(name, name_len);
        if (key) {
            keys[count] = key;
            vals[count] = target->qualified_name;
            count++;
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
            free((void *)keys[i]);
        }
        free((void *)keys);
    }
    if (vals) {
        free((void *)vals);
    }
}

/* Append a ,"args":[{"i":0,"e":"<expr>","v":"<value>"},...] field onto a CALLS
 * edge's JSON props (the props buffer ends in '}'). Mirrors the parallel
 * path's append_args_json shape so both pipelines agree. */
static int calls_format_arg(char *one, size_t cap, const CBMCallArg *arg, const char *prefix) {
    char expr[CBM_SZ_256];
    cbm_json_escape(expr, sizeof(expr), arg->expr ? arg->expr : "");
    if (arg->value) {
        char value[CBM_SZ_256];
        cbm_json_escape(value, sizeof(value), arg->value);
        return snprintf(one, cap, "%s{\"i\":%d,\"e\":\"%s\",\"v\":\"%s\"}", prefix, arg->index,
                        expr, value);
    }
    return snprintf(one, cap, "%s{\"i\":%d,\"e\":\"%s\"}", prefix, arg->index, expr);
}

static void calls_append_args(char *props, size_t cap, const CBMCall *call) {
    if (!call || call->arg_count <= 0) {
        return;
    }
    size_t len = strlen(props);
    if (len < SKIP_ONE || props[len - SKIP_ONE] != '}') {
        return;
    }
    /* Overwrite the trailing '}' and rebuild it after the args array. */
    size_t pos = len - SKIP_ONE;
    int n = snprintf(props + pos, cap - pos, ",\"args\":[");
    if (n <= 0 || (size_t)n >= cap - pos) {
        return;
    }
    pos += (size_t)n;
    for (int i = 0; i < call->arg_count; i++) {
        char one[CBM_SZ_512];
        n = calls_format_arg(one, sizeof(one), &call->args[i], i > 0 ? "," : "");
        /* Add rather than subtract: pos is unsigned, so `cap - pos - PAIR_LEN`
         * wraps once pos reaches cap - PAIR_LEN and stops bounding the memcpy
         * below. The closing write at the end of this function already guards
         * additively; match it.
         *
         * snprintf reports the untruncated length, so an argument `one` could
         * not hold whole is never copied out of it: copying n bytes would read
         * past the local and plant its terminator inside the props text. It
         * ends the array exactly like an argument the props buffer cannot
         * take. */
        if (n <= 0 || (size_t)n >= sizeof(one) || pos + (size_t)n + PAIR_LEN >= cap) {
            break; /* not enough room — close the array with what fits */
        }
        memcpy(props + pos, one, (size_t)n);
        pos += (size_t)n;
    }
    if (pos + PAIR_LEN < cap) {
        props[pos++] = ']';
        props[pos++] = '}';
        props[pos] = '\0';
    }
}

/* Test seam for the formatter above. Not part of the public API. */
void cbm_pipeline_calls_append_args_for_tests(char *props, size_t cap, const CBMCall *call) {
    calls_append_args(props, cap, call);
}

/* Emit the CALLS edge of one resolved call. The call-site line (,"line":N) and
 * the args are spliced in before the closing brace, as on the parallel path. */
static bool calls_emit_edge(cbm_pipeline_ctx_t *ctx, const CBMCall *call,
                            const cbm_gbuf_node_t *source, const cbm_gbuf_node_t *target,
                            const cbm_resolution_t *res) {
    char esc_callee[CBM_SZ_256];
    cbm_json_escape(esc_callee, sizeof(esc_callee), call->callee_name);
    char props[CBM_SZ_512];
    snprintf(props, sizeof(props),
             "{\"callee\":\"%s\",\"confidence\":%.2f,\"strategy\":\"%s\",\"candidates\":%d%s}",
             esc_callee, res->confidence, res->strategy ? res->strategy : "unknown",
             res->candidate_count, cbm_pipeline_call_mark(res->confidence));
    if (call->start_line > 0) {
        size_t len = strlen(props);
        if (len >= SKIP_ONE && props[len - SKIP_ONE] == '}' && len + CBM_SZ_32 < sizeof(props)) {
            snprintf(props + len - SKIP_ONE, sizeof(props) - (len - SKIP_ONE), ",\"line\":%d}",
                     call->start_line);
        }
    }
    calls_append_args(props, sizeof(props), call);
    return cbm_gbuf_insert_edge(ctx->gbuf, source->id, target->id, "CALLS", props) > 0;
}

/* Find source node for a call: enclosing function or file node. */
static const cbm_gbuf_node_t *calls_find_source(cbm_pipeline_ctx_t *ctx, const char *rel,
                                                const char *enclosing_qn) {
    const cbm_gbuf_node_t *src = NULL;
    if (enclosing_qn) {
        src = cbm_gbuf_find_by_qn(ctx->gbuf, enclosing_qn);
        /* Never the shared Folder/Project node — attribute to this file's File
         * node instead (#787). */
        if (cbm_pipeline_node_is_dir_container(src)) {
            src = NULL;
        }
    }
    if (!src) {
        src = pc_find_by_computed_qn(ctx->gbuf, ctx->project_name, rel, "__file__");
    }
    return src;
}

static CBMCallEvidence *calls_evidence_at(CBMCallEvidence *evidence, int index,
                                          CBMCallEvidence *fallback) {
    if (evidence) {
        return &evidence[index];
    }
    return fallback;
}

static CBMCallEvidence *calls_evidence_new(cbm_pipeline_t *pipeline, const CBMFileResult *result) {
    CBMCallEvidence *evidence =
        cbm_calloc(CBM_MEM_CLASS_RESOLVE, (size_t)result->calls.count * sizeof(*evidence));
    if (!evidence) {
        cbm_pipeline_mark_unresolved_capture_failed(pipeline);
    }
    return evidence;
}

/* Apply the field-call policy after a registry target has been found. */
static const cbm_gbuf_node_t *calls_field_target(cbm_pipeline_ctx_t *ctx, const CBMCall *call,
                                                 const CBMResolvedCallArray *lsp_calls,
                                                 CBMLanguage lang, const char *rel,
                                                 const cbm_gbuf_node_t *source_node,
                                                 const cbm_gbuf_node_t *target_node,
                                                 bool arrow_bound, cbm_resolution_t *res) {
    switch (cbm_call_onto_field_policy(lang, call->callee_name, target_node->label,
                                       target_node->file_path, source_node->qualified_name,
                                       target_node->qualified_name)) {
    case CBM_FIELD_CALL_DROP:
        return NULL;
    case CBM_FIELD_CALL_BY_OWNER:
        /* An arrow call was already bound this way by registry resolution. */
        if (!arrow_bound) {
            target_node = cbm_pipeline_c_member_call_resolve(
                lsp_calls, NULL, ctx->gbuf, ctx->registry, ctx->project_name,
                call->enclosing_func_qn, call->callee_name, cbm_c_member_rule_file(lang, rel), res);
        }
        if (!target_node || source_node->id == target_node->id) {
            return NULL;
        }
        break;
    case CBM_FIELD_CALL_KEEP:
        break;
    }
    return target_node;
}

static bool calls_emit_lsp_target(cbm_pipeline_ctx_t *ctx, const CBMCall *call,
                                  const CBMResolvedCall *lsp, const cbm_gbuf_node_t *source_node,
                                  CBMCallEvidence *evidence) {
    if (!lsp) {
        return false;
    }
    const cbm_gbuf_node_t *target_node =
        cbm_pipeline_lsp_target_node(ctx->gbuf, ctx->project_name, lsp->callee_qn);
    if (!target_node || source_node->id == target_node->id) {
        return false;
    }
    cbm_resolution_t res = {0};
    /* Keep the canonical graph QN, including project prefixes added by fallback. */
    res.qualified_name = target_node->qualified_name;
    res.confidence = lsp->confidence;
    res.strategy = lsp->strategy;
    res.candidate_count = PC_SINGLE_CANDIDATE_COUNT;
    evidence->candidate_qn = target_node->qualified_name;
    evidence->calls_emitted |= calls_emit_edge(ctx, call, source_node, target_node, &res);
    return true;
}

/* Cross-language name guesses cannot bind project calls. Keep the registry
 * policy shared with the parallel resolver. `caller_test`:
 * cbm_pipeline_caller_is_test of the calling definition. */
static cbm_resolution_t calls_registry_resolution(cbm_pipeline_ctx_t *ctx, const CBMCall *call,
                                                  const char *module_qn, const char **imp_keys,
                                                  const char **imp_vals, int imp_count,
                                                  CBMLanguage lang, bool rust_external,
                                                  bool caller_test) {
    cbm_resolution_t res = {0};
    if (!rust_external) {
        /* MUST match pass_parallel.c. */
        res = cbm_registry_resolve_call_scoped(ctx->registry, call->callee_name, module_qn,
                                               imp_keys, imp_vals, imp_count, lang,
                                               call->enclosing_func_qn, caller_test);
        /* Cross-language veto: a name-only guess never binds another
         * language's symbol. MUST match pass_parallel.c. */
        if (cbm_registry_name_guess_vetoed(ctx->registry, lang, &res)) {
            res = (cbm_resolution_t){0};
        }
    }
    return res;
}

/* Resolve one call and emit the appropriate edge. Returns 1 if resolved, 0 if not. */
static int resolve_single_call(cbm_pipeline_ctx_t *ctx, CBMCall *call, const CBMFileResult *result,
                               const char *rel, const char *module_qn, const char **imp_keys,
                               const char **imp_vals, int imp_count, CBMLanguage lang,
                               const cbm_pipeline_lsp_index_t *lsp_index,
                               CBMCallEvidence *evidence) {
    const CBMResolvedCallArray *lsp_calls = &result->resolved_calls;
    const cbm_gbuf_node_t *source_node = calls_find_source(ctx, rel, call->enclosing_func_qn);
    if (!source_node) {
        return 0;
    }

    /* LSP-resolved calls take precedence over registry-textual matching. */
    const CBMResolvedCall *lsp =
        cbm_pipeline_lsp_index_find(lsp_index, lsp_calls, call, ctx->gbuf, ctx->project_name);
    if (calls_emit_lsp_target(ctx, call, lsp, source_node, evidence)) {
        return SKIP_ONE;
    }

    /* Synthetic semantic candidates (currently implicit C++ operators) are
     * valid calls only when the language resolver identifies a concrete
     * invocation target. Textual registry fallbacks would bind an
     * unresolved primitive expression such as `int + int` to an unrelated
     * project `operator+`, fabricating a CALLS edge. */
    if (call->requires_lsp_resolution || cbm_pipeline_engine_decides_calls(lang)) {
        return 0;
    }

    bool rust_external = cbm_pipeline_rust_call_external(lang, lsp, ctx->project_name,
                                                         call->callee_name, imp_keys, imp_count);
    /* A Rust call the LSP placed on an EXTERNAL symbol has no graph node. The
     * textual registry must not bind it to a same-named project method. */
    cbm_resolution_t res = calls_registry_resolution(
        ctx, call, module_qn, imp_keys, imp_vals, imp_count, lang, rust_external,
        cbm_pipeline_caller_is_test(source_node, rel, lang));
    /* `p->open(fd)`: the registry does not split a callee on the arrow, and a
     * member is not a name it could resolve anyway. The object's type decides,
     * exactly as for the dot call handled further down. MUST match
     * pass_parallel.c. */
    bool arrow_bound = false;
    if ((!res.qualified_name || res.qualified_name[0] == '\0') &&
        cbm_c_arrow_member_call(lang, call->callee_name)) {
        arrow_bound = cbm_pipeline_c_member_call_resolve(
                          lsp_calls, NULL, ctx->gbuf, ctx->registry, ctx->project_name,
                          call->enclosing_func_qn, call->callee_name,
                          cbm_c_member_rule_file(lang, rel), &res) != NULL;
    }
    if (!res.qualified_name || res.qualified_name[0] == '\0') {
        return 0;
    }

    const cbm_gbuf_node_t *target_node = cbm_gbuf_find_by_qn(ctx->gbuf, res.qualified_name);
    if (!target_node || source_node->id == target_node->id) {
        return 0;
    }
    /* A call that resolved onto a struct Field: refused across languages and
     * for a bare C call; a C/C++ member call takes the Field its object's type
     * names instead of the one the member name happened to find. */
    target_node = calls_field_target(ctx, call, lsp_calls, lang, rel, source_node, target_node,
                                     arrow_bound, &res);
    if (!target_node) {
        return 0;
    }
    /* #725: suffix_match is language-agnostic and will attach a call to a
     * same-named symbol of another language. Drop that weak edge. */
    if (cbm_suppress_cross_language_suffix_match(lang, target_node->file_path, res.strategy)) {
        return 0;
    }
    if (!cbm_pipeline_rust_guess_stands(lang, call->callee_name, target_node->qualified_name,
                                        target_node->label, &res)) {
        return 0;
    }
    evidence->candidate_qn = target_node->qualified_name;
    /* #1355: a name the file binds to a package outside the indexed tree must
     * not become a CALLS edge to an unrelated project symbol of that name. */
    if (!cbm_suppress_external_import_shadow(call->callee_name, res.strategy, &result->imports,
                                             imp_keys, imp_count, cbm_pipeline_get_pkgmap(),
                                             cbm_pipeline_get_nsmap())) {
        evidence->calls_emitted |= calls_emit_edge(ctx, call, source_node, target_node, &res);
    }
    return SKIP_ONE;
}

static CBMFileResult *calls_get_or_extract(cbm_pipeline_ctx_t *ctx, int idx,
                                           const cbm_file_info_t *fi, bool *owned) {
    *owned = false;
    if (ctx->result_cache && ctx->result_cache[idx]) {
        return ctx->result_cache[idx];
    }
    int slen = 0;
    char *src = read_file(fi->path, &slen);
    if (!src) {
        return NULL;
    }
    CBMIncludeScope include_scope = cbm_pipeline_include_scope(ctx);
    CBMFileResult *r = cbm_extract_file_ex(src, slen, fi->language, ctx->project_name, fi->rel_path,
                                           CBM_EXTRACT_BUDGET, NULL, NULL, &include_scope);
    free(src);
    if (r) {
        *owned = true;
    }
    return r;
}

int cbm_pipeline_pass_calls(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files, int file_count) {
    cbm_log_info("pass.start", "pass", "calls", "files", itoa_log(file_count));

    int total_calls = 0;
    int resolved = 0;
    int unresolved = 0;
    int errors = 0;

    for (int i = 0; i < file_count; i++) {
        if (cbm_pipeline_check_cancel(ctx)) {
            return CBM_NOT_FOUND;
        }

        const char *rel = files[i].rel_path;
        bool result_owned = false;
        CBMFileResult *result = calls_get_or_extract(ctx, i, &files[i], &result_owned);
        if (!result) {
            errors++;
            continue;
        }

        if (result->calls.count == 0) {
            cbm_pipeline_record_unresolved_calls(ctx->pipeline, rel, result, NULL);
            if (result_owned) {
                cbm_free_result(result);
            }
            continue;
        }

        CBMCallEvidence *evidence = calls_evidence_new(ctx->pipeline, result);

        /* Build import map for this file */
        const char **imp_keys = NULL;
        const char **imp_vals = NULL;
        int imp_count = 0;
        build_import_map(ctx, rel, files[i].language, result, &imp_keys, &imp_vals, &imp_count);
        char *module_qn = cbm_pipeline_fqn_module(ctx->project_name, rel);

        /* The file's engine rows by caller, leaf and span: one lookup per call
         * instead of a scan of every row (shared with pass_parallel.c). */
        cbm_pipeline_lsp_index_t lsp_index;
        cbm_pipeline_lsp_index_build(&lsp_index, &result->resolved_calls, ctx->gbuf,
                                     ctx->project_name);

        /* Resolve each call.
         * WHY: the registry borrows project_names from _begin until
         * cbm_registry_project_names_end() after the call loop, so the array
         * must live in the loop body, not inside the Rust branch. */
        // cppcheck-suppress variableScope
        const char *project_names[CBM_SZ_256];
        if (files[i].language == CBM_LANG_RUST) {
            /* Fill first, then publish: one argument list must not both fill
             * and pass the array (evaluation order is unspecified). */
            int project_name_count = cbm_pipeline_rust_project_import_names(
                ctx, rel, &result->imports, project_names, CBM_SZ_256);
            cbm_registry_project_names_begin(project_names, project_name_count);
        }
        for (int c = 0; c < result->calls.count; c++) {
            CBMCall *call = &result->calls.items[c];
            if (!call->callee_name) {
                continue;
            }
            CBMCallEvidence fallback = {0};
            total_calls++;
            if (resolve_single_call(ctx, call, result, rel, module_qn, imp_keys, imp_vals,
                                    imp_count, files[i].language, &lsp_index,
                                    calls_evidence_at(evidence, c, &fallback))) {
                resolved++;
            } else {
                unresolved++;
            }
        }
        cbm_registry_project_names_end();
        cbm_pipeline_lsp_index_free(&lsp_index);

        cbm_pipeline_record_unresolved_calls(ctx->pipeline, rel, result, evidence);
        cbm_free(CBM_MEM_CLASS_RESOLVE, evidence);
        free(module_qn);
        free_import_map(imp_keys, imp_vals, imp_count);
        if (result_owned) {
            cbm_free_result(result);
        }
    }

    cbm_log_info("pass.done", "pass", "calls", "total", itoa_log(total_calls), "resolved",
                 itoa_log(resolved), "unresolved", itoa_log(unresolved), "errors",
                 itoa_log(errors));

    return 0;
}
