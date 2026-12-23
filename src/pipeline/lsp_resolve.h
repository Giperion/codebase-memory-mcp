/*
 * lsp_resolve.h — Shared LSP-override resolver for the call-edge pipeline.
 *
 * Both pipeline paths (sequential cbm_pipeline_pass_calls and parallel
 * cbm_parallel_extract → resolve_file_calls) need to look up an
 * LSP-resolved call for a given (caller, callee) pair before falling back
 * to the registry's name-based resolver. Before this header existed, each
 * pipeline carried its own copy of that lookup with divergent confidence
 * floors and slightly different match semantics — most production
 * indexing went through the parallel path with a 0.5 floor while the
 * sequential path used 0.6, so the same project produced different
 * CALLS-edge attributions depending on which pipeline mode kicked in.
 *
 * Centralising the lookup here means both pipelines admit exactly the
 * same set of LSP overrides. Each pipeline still owns its own edge
 * emission — this header only does the matching.
 *
 * Inline-only: no .c file needed.
 */
#ifndef CBM_PIPELINE_LSP_RESOLVE_H
#define CBM_PIPELINE_LSP_RESOLVE_H

#include "cbm.h"
#include "lsp/rust_names.h"
#include "callable_sig.h"        /* cbm_qn_callable_base_len — leaf splitters skip the suffix */
#include "foundation/mem_core.h" /* field-owner index storage */
#include "graph_buffer/graph_buffer.h"
#include "foundation/constants.h"
#include "pipeline/pipeline.h" /* cbm_registry_unique_field_qn, cbm_resolution_t */

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>

/* Confidence floor below which LSP-resolved calls are ignored and the
 * registry resolver is consulted instead. Locked at 0.6; revisit
 * when telemetry justifies a knob.
 * Applies to every language whose LSP populates result->resolved_calls
 * (C/C++, C#, Rust). */
#define CBM_LSP_CONFIDENCE_FLOOR 0.6f

#if defined(CBM_CALL_REFERENCE_LOOKUP_TEST_API) && CBM_CALL_REFERENCE_LOOKUP_TEST_API
/* Test-build-only operation counter implemented by pass_usages.c. Keeping the
 * increment behind this seam lets the regression measure the real sequential
 * and fused-parallel materialization helper without retaining instrumentation
 * in production builds. */
void cbm_pipeline_lsp_reference_lookup_test_note_row(void);
#else
static inline void cbm_pipeline_lsp_reference_lookup_test_note_row(void) {}
#endif

/* Bare last segment of a (possibly qualified) name, splitting on the LAST
 * member/scope separator. C++ textual callees carry `::` (Class::method,
 * Ns::f) and `->` (p->run), while the LSP records dotted internal QNs
 * (Class.method). Splitting only on '.' (strrchr) leaves `Math::square`
 * and `p->run` intact, so they never match the LSP's `square`/`run` short
 * name and the type-aware strategy is silently dropped to the textual
 * registry. Treat '.', ':' and '>' as terminal separators so the bare
 * method name is recovered on BOTH the QN side (dotted, occasionally `::`
 * for template/alias scopes) and the textual side (`.`/`::`/`->`). Other
 * languages' callee names contain none of `::`/`->`, so this is a no-op
 * for them. */
static inline const char *cbm_lsp_bare_segment(const char *name) {
    if (!name) {
        return name;
    }
    const char *seg = name;
    /* Scan the base only: a callable identity suffix (#2061) belongs to the
     * leaf and may itself contain ':' or '>' (generics). */
    const char *end = name + cbm_qn_callable_base_len(name);
    for (const char *p = name; p < end; p++) {
        /* '.' (dotted QN / member access) and ':' (C++ `::`, last colon
         * wins) are member/scope separators. '>' is only a separator when it
         * closes the `->` arrow (preceded by '-'); a bare '>' closes a template
         * argument list ("identity<int>") and must NOT split, else the segment
         * would be the empty string after the trailing '>'. */
        if (*p == '.' || *p == ':' || (*p == '>' && p != name && p[-1] == '-')) {
            seg = p + SKIP_ONE;
        }
    }
    while (*seg && isspace((unsigned char)*seg)) {
        seg++;
    }
    return seg;
}

static inline const char *cbm_pipeline_call_callee_leaf(const char *callee_name) {
    return cbm_lsp_bare_segment(callee_name);
}

/* Explicit reference syntax always participates in the semantic join. An
 * ordinary value participates only when extraction marked the narrow direct
 * argument shape in a language whose resolver can prove callable identity;
 * without an exact LSP record it remains USAGE. */
static inline bool cbm_pipeline_usage_semantic_reference_candidate(const CBMUsage *usage) {
    if (!usage) {
        return false;
    }
    return usage->may_be_call_reference;
}

/* Lexical extraction has whole-scope information that a source-order semantic
 * walk can lack: where a local binding shadows a module function, an LSP row
 * that still points at the function must not override that proof. A
 * callable-alias row is different: it explicitly resolves the local binding
 * itself to its assigned callable. */
static inline bool cbm_pipeline_usage_allows_semantic_reference(const CBMUsage *usage,
                                                                const CBMResolvedCall *resolved) {
    if (!usage || !resolved) {
        return false;
    }
    if (!usage->semantic_reference_blocked || !usage->semantic_reference_local_shadow) {
        return true;
    }
    return resolved->strategy && strcmp(resolved->strategy, "lsp_callable_alias") == 0;
}

/* A blocked module value can still retain an ordinary edge to a same-named
 * non-callable declaration, but it must never fall back to an executable
 * declaration. A local lexical shadow rejects every raw-name fallback because
 * even a same-named module variable is a different binding. Exact semantic
 * rows are joined before either rule. This label check keeps sequential and
 * fused resolution aligned. */
static inline bool cbm_pipeline_node_is_callable_target(const cbm_gbuf_node_t *node) {
    if (!node || !node->label) {
        return false;
    }
    return strcmp(node->label, "Function") == 0 || strcmp(node->label, "Method") == 0 ||
           strcmp(node->label, "Constructor") == 0 || strcmp(node->label, "Class") == 0;
}

static inline const cbm_gbuf_node_t *cbm_pipeline_lsp_target_node(const cbm_gbuf_t *gbuf,
                                                                  const char *project_name,
                                                                  const char *callee_qn);

/* Local and cross passes may spell one exact target with and without the
 * project prefix. Raw string inequality is not ambiguity when both spellings
 * name one materialized node exactly; conversely, if both nodes exist they
 * remain distinct and the choice must fail closed. */
static inline bool cbm_pipeline_invocation_targets_equal(const char *left_qn, const char *right_qn,
                                                         const cbm_gbuf_t *gbuf,
                                                         const char *project_name) {
    if (!left_qn || !right_qn) {
        return false;
    }
    if (strcmp(left_qn, right_qn) == 0) {
        return true;
    }
    if (!gbuf || !project_name) {
        return false;
    }
    const cbm_gbuf_node_t *left = cbm_pipeline_lsp_target_node(gbuf, project_name, left_qn);
    const cbm_gbuf_node_t *right = cbm_pipeline_lsp_target_node(gbuf, project_name, right_qn);
    return left && right && left->id == right->id;
}

/* A semantic join is occurrence-exact only when both producers recorded the
 * same non-empty source span. Byte spans, unlike line numbers, distinguish
 * repeated same-named references/operators on one line. */
static inline bool cbm_pipeline_source_site_present(uint32_t start, uint32_t end) {
    return end > start;
}

static inline bool cbm_pipeline_source_site_legacy(uint32_t start, uint32_t end) {
    return start == 0 && end == 0;
}

static inline bool cbm_pipeline_source_site_eq(uint32_t lhs_start, uint32_t lhs_end,
                                               uint32_t rhs_start, uint32_t rhs_end) {
    return cbm_pipeline_source_site_present(lhs_start, lhs_end) &&
           cbm_pipeline_source_site_present(rhs_start, rhs_end) && lhs_start == rhs_start &&
           lhs_end == rhs_end;
}

static inline bool cbm_pipeline_source_occurrence_eq(uint32_t lhs_start, uint32_t lhs_end,
                                                     CBMSourceOrigin lhs_origin, uint32_t rhs_start,
                                                     uint32_t rhs_end, CBMSourceOrigin rhs_origin) {
    return lhs_origin == rhs_origin &&
           cbm_pipeline_source_site_eq(lhs_start, lhs_end, rhs_start, rhs_end);
}

/* Rank an invocation record for one parser carrier. Exact occurrence identity
 * is stronger than the legacy 0:0 compatibility join. Partial/reversed spans
 * are corrupt metadata and never participate in either class. */
static inline int cbm_pipeline_invocation_site_rank(const CBMResolvedCall *resolved,
                                                    const CBMCall *call) {
    if (!resolved || !call) {
        return 0;
    }
    bool call_has_site =
        cbm_pipeline_source_site_present(call->site_start_byte, call->site_end_byte);
    bool call_is_legacy =
        cbm_pipeline_source_site_legacy(call->site_start_byte, call->site_end_byte);
    if (!call_has_site && !call_is_legacy) {
        return 0;
    }
    if (cbm_pipeline_source_site_present(resolved->site_start_byte, resolved->site_end_byte)) {
        return cbm_pipeline_source_occurrence_eq(call->site_start_byte, call->site_end_byte,
                                                 call->source_origin, resolved->site_start_byte,
                                                 resolved->site_end_byte, resolved->source_origin)
                   ? 2
                   : 0;
    }
    if (!cbm_pipeline_source_site_legacy(resolved->site_start_byte, resolved->site_end_byte)) {
        return 0;
    }
    return call->requires_lsp_resolution || call->source_origin != resolved->source_origin ? 0 : 1;
}

static inline bool cbm_pipeline_invocation_reason_join_strategy(const char *strategy) {
    return strategy &&
           (strcmp(strategy, "lsp_func_ptr") == 0 || strcmp(strategy, "lsp_callable_alias") == 0 ||
            strcmp(strategy, "lsp_dll_resolve") == 0 || strcmp(strategy, "cs_ctor_synthetic") == 0);
}

static inline bool cbm_pipeline_invocation_leaf_matches(const CBMResolvedCall *resolved,
                                                        const CBMCall *call, int site_rank) {
    if (!resolved || !resolved->callee_qn || !call || !call->callee_name) {
        return false;
    }
    const char *resolved_leaf = cbm_lsp_bare_segment(resolved->callee_qn);
    const char *call_leaf = cbm_lsp_bare_segment(call->callee_name);
    if (resolved_leaf && call_leaf && strcmp(resolved_leaf, call_leaf) == 0) {
        return true;
    }

    /* Destructors intentionally join by their exact delete-expression
     * occurrence because the parser carrier starts as a neutral "~" marker. */
    if (site_rank == 2 && call->requires_lsp_resolution && resolved->strategy &&
        strcmp(resolved->strategy, "lsp_destructor") == 0) {
        return true;
    }

    /* Indirect resolvers retain the textual source leaf in reason. */
    return cbm_pipeline_invocation_reason_join_strategy(resolved->strategy) && resolved->reason &&
           call_leaf && strcmp(cbm_lsp_bare_segment(resolved->reason), call_leaf) == 0;
}

/* Rows read by the matcher's per-call scan of a file's engine rows, counted
 * inside the scan, whoever asks. */
extern _Atomic uint64_t g_lsp_scan_rows; /* defined in pass_parallel.c */

/* The matcher's row tests, asked by its scan below and by the per-file index
 * (cbm_pipeline_lsp_index_find, pass_parallel.c) in the same words. */

/* Can this row answer a call at all: an invocation row with both names, at or
 * above the confidence floor. */
static inline bool cbm_pipeline_row_confident(const CBMResolvedCall *rc) {
    /* What C# calls in a library has no node, whatever node has such a name. */
    if (rc->strategy && strcmp(rc->strategy, "cs_external") == 0) {
        return false;
    }
    /* An engine's own guess by name stands: it is an edge, marked uncertain. */
    return !(rc->confidence < CBM_LSP_CONFIDENCE_FLOOR) ||
           (rc->confidence > 0.0f && rc->strategy &&
            (strcmp(rc->strategy, "unique_name") == 0 || strcmp(rc->strategy, "field_type_hint") == 0));
}

static inline bool cbm_pipeline_invocation_row(const CBMResolvedCall *rc) {
    return rc->kind == CBM_RESOLVED_INVOCATION && rc->caller_qn && rc->callee_qn &&
           cbm_pipeline_row_confident(rc);
}

/* The property a CALLS edge carries when only its name speaks for it. */
#define CBM_CALL_SURE_CONFIDENCE 0.5
static inline const char *cbm_pipeline_call_mark(double confidence) {
    return confidence < CBM_CALL_SURE_CONFIDENCE ? ",\"uncertain\":true" : "";
}

/* Rust: does a target the registry found by its name stand? It never saw the
 * types, so what it says is a fact only for a path that names the target's own
 * type or module and for a function of the same file or an import. A method
 * found by its name alone is a guess, marked by its confidence, and none at
 * all when std has such a method or several types of the project do. */
enum { CBM_RUST_GUESS_CANDIDATES = 2 };
#define CBM_RUST_GUESS_CONFIDENCE 0.40
static inline bool cbm_pipeline_rust_guess_stands(CBMLanguage lang, const char *callee,
                                                  const char *target_qn, const char *target_label,
                                                  cbm_resolution_t *res) {
    if (lang != CBM_LANG_RUST || !callee || !res->strategy || strncmp(res->strategy, "lsp_", 4) == 0) {
        return true;
    }
    const char *leaf = callee;
    for (const char *p = callee; *p; p++) {
        if (*p == '.' || *p == ':') {
            leaf = p + 1;
        }
    }
    bool path = leaf - callee >= 2 && leaf[-1] == ':';
    bool exact = strcmp(res->strategy, "same_module") == 0 || strcmp(res->strategy, "import_map") == 0 ||
                 strcmp(res->strategy, "qualified_suffix") == 0;
    if (path) {
        RustPathFit fit = rust_path_fits(callee, target_qn);
        if (!exact && fit == RUST_PATH_NO) {
            return false;
        }
        exact = exact || fit == RUST_PATH_NAMED || res->candidate_count <= 1;
    } else if (leaf > callee) {
        size_t len = strcspn(leaf, "<( ");
        if (!target_label || strcmp(target_label, "Method") != 0 || rust_common_method(leaf, len) ||
            (res->candidate_count > CBM_RUST_GUESS_CANDIDATES &&
             strcmp(res->strategy, "field_type_hint") != 0)) {
            return false; /* the hint: `node.f()` and a type Node with such a method */
        }
        exact = false;
    } else if (!exact && res->candidate_count > 1) {
        return false; /* a bare name reaches only what the file declares or imports */
    }
    if (!exact && !(res->confidence < CBM_RUST_GUESS_CONFIDENCE)) {
        res->confidence = CBM_RUST_GUESS_CONFIDENCE;
    } else if (exact && res->confidence < CBM_LSP_CONFIDENCE_FLOOR) {
        res->confidence = CBM_LSP_CONFIDENCE_FLOOR;
    }
    return true;
}

/* C#: the engine judges every call by the rules of the language, so a call it
 * gives no target has none in the project, or its own row says that nobody
 * knows. The registry, which matches names, is not asked after it. */
static inline bool cbm_pipeline_engine_decides_calls(CBMLanguage lang) {
    return lang == CBM_LANG_CSHARP;
}

/* One more row of the same rank for a best-row choice: the first row stays
 * unless a later one names the same target with a higher confidence; a row
 * with a different target makes the choice ambiguous for good. */
static inline void cbm_pipeline_invocation_fold(const CBMResolvedCall **best, bool *ambiguous,
                                                const CBMResolvedCall *rc, const cbm_gbuf_t *gbuf,
                                                const char *project_name) {
    if (!*best) {
        *best = rc;
        return;
    }
    if (!cbm_pipeline_invocation_targets_equal((*best)->callee_qn, rc->callee_qn, gbuf,
                                               project_name)) {
        *ambiguous = true;
        return;
    }
    if (rc->confidence > (*best)->confidence) {
        *best = rc;
    }
}

/* Look up the highest-confidence LSP-resolved call entry whose caller QN
 * matches the textual call's enclosing function and whose callee QN
 * short-name matches the textual callee. Returns a pointer into `arr`
 * or NULL if no qualifying entry exists.
 *
 * Match rule: the rows of the call's own caller (exact caller_qn) whose callee
 * short name matches; an ambiguous choice returns NULL so the registry
 * fallback stays in control.
 *
 * Qualified callees (`Pkg::sub`) are reduced to their bare last segment by
 * cbm_lsp_bare_segment before matching.
 *
 * The pointer returned aliases into `arr` and stays valid as long as the
 * underlying CBMFileResult is alive.
 *
 * This reads every row of the file for one call. Both resolvers ask through
 * the per-file index (cbm_pipeline_lsp_index_find, pass_parallel.c), which
 * comes here only where the index may not hold the answer; g_lsp_scan_rows
 * counts the rows read here, whoever asks. */
static inline const CBMResolvedCall *cbm_pipeline_find_lsp_resolution_in_graph(
    const CBMResolvedCallArray *arr, const CBMCall *call, const cbm_gbuf_t *gbuf,
    const char *project_name) {
    if (!arr || arr->count == 0 || !call) {
        return NULL;
    }
    if (!call->enclosing_func_qn || !call->callee_name) {
        return NULL;
    }
    atomic_fetch_add_explicit(&g_lsp_scan_rows, (uint64_t)arr->count, memory_order_relaxed);

    const CBMResolvedCall *best_exact_caller = NULL;
    int best_exact_caller_rank = 0;
    bool exact_caller_ambiguous = false;
    for (int i = 0; i < arr->count; i++) {
        const CBMResolvedCall *rc = &arr->items[i];
        if (!cbm_pipeline_invocation_row(rc)) {
            continue;
        }
        if (strcmp(rc->caller_qn, call->enclosing_func_qn) != 0) {
            continue;
        }
        int site_rank = cbm_pipeline_invocation_site_rank(rc, call);
        if (site_rank == 0 || !cbm_pipeline_invocation_leaf_matches(rc, call, site_rank)) {
            continue;
        }
        if (!best_exact_caller || site_rank > best_exact_caller_rank) {
            best_exact_caller = rc;
            best_exact_caller_rank = site_rank;
            exact_caller_ambiguous = false;
            continue;
        }
        if (site_rank < best_exact_caller_rank) {
            continue;
        }
        if (!cbm_pipeline_invocation_targets_equal(best_exact_caller->callee_qn, rc->callee_qn,
                                                   gbuf, project_name)) {
            exact_caller_ambiguous = true;
            continue;
        }
        if (rc->confidence > best_exact_caller->confidence) {
            best_exact_caller = rc;
        }
    }
    return exact_caller_ambiguous ? NULL : best_exact_caller;
}

/* Graph-free compatibility entry point for resolver unit tests. Raw distinct
 * targets remain ambiguous because no materialized-node identity is available. */
static inline const CBMResolvedCall *cbm_pipeline_find_lsp_resolution(
    const CBMResolvedCallArray *arr, const CBMCall *call) {
    return cbm_pipeline_find_lsp_resolution_in_graph(arr, call, NULL, NULL);
}

static inline bool cbm_pipeline_reference_reason_matches(const CBMResolvedCall *resolved,
                                                         const char *reference_leaf) {
    if (!resolved || !resolved->strategy || !resolved->reason || !reference_leaf) {
        return false;
    }
    bool reason_join_strategy = strcmp(resolved->strategy, "lsp_callable_alias") == 0 ||
                                strcmp(resolved->strategy, "lsp_callable_value") == 0 ||
                                strcmp(resolved->strategy, "lsp_callable_value_reference") == 0;
    return reason_join_strategy &&
           strcmp(cbm_lsp_bare_segment(resolved->reason), reference_leaf) == 0;
}

/* Rust (#2053): true when the Rust LSP positively resolved a call to a
 * registered symbol that lives OUTSIDE the project — a std/core/alloc seed
 * method (`root.join()` on `root: &Path` -> std.path.Path.join) or a seeded
 * crate API. Such a row has no graph node, and before this gate the callers
 * then fell back to the textual registry, which bound the call to whatever
 * project method shares the leaf name (EvidenceTier::join, unique_name).
 *
 * The evidence is the strategy plus the QN's namespace. The listed strategies
 * emit the QN of a function the LSP registry actually holds; project defs are
 * registered under their project-prefixed QNs, so a registered QN outside the
 * project prefix is an embedded seed by construction. A project-prefixed QN
 * that merely failed the gbuf lookup is NOT external and keeps the #1085
 * registry fallback, as does every unresolved/unknown-receiver row (those
 * never reach the callers: they sit below CBM_LSP_CONFIDENCE_FLOOR).
 * Rust-only: suppressors stay per-language. Pure; unit-tested. */
static inline bool cbm_pipeline_rust_external_target(CBMLanguage lang, const char *strategy,
                                                     const char *callee_qn,
                                                     const char *project_name) {
    if (lang != CBM_LANG_RUST || !strategy || !callee_qn || !callee_qn[0] || !project_name ||
        !project_name[0]) {
        return false;
    }
    static const char *const registered_target_strategies[] = {
        "lsp_method_dispatch", "lsp_trait_dispatch", "lsp_deref_dispatch", "lsp_bound_dispatch",
        "lsp_direct",          "lsp_ufcs",           "lsp_constructor",
    };
    bool registered_target = false;
    for (size_t i = 0;
         i < sizeof(registered_target_strategies) / sizeof(registered_target_strategies[0]); i++) {
        if (strcmp(strategy, registered_target_strategies[i]) == 0) {
            registered_target = true;
            break;
        }
    }
    if (!registered_target) {
        return false;
    }
    size_t proj_len = strlen(project_name);
    return !(strncmp(callee_qn, project_name, proj_len) == 0 && callee_qn[proj_len] == '.');
}

/* Rust: true when the RAW call path is rooted in a standard-library crate
 * (`std::path::absolute(p)`), so no project function can be its target. This
 * reads the call text, not the LSP row, on purpose: the LSP emits such a call
 * as an unresolved row with confidence 0.0, which cbm_pipeline_invocation_row
 * drops below CBM_LSP_CONFIDENCE_FLOOR, so by the time the textual registry
 * runs there is no `lsp` row left to inspect and an `lsp && ...` gate can never
 * fire. Without this the registry bound the call to a same-named project
 * function (`unique_name`). Boundary: `crate::`, `self::`, `super::` and any
 * project or workspace-member root are untouched, so the #1085 registry
 * fallback keeps working for them. A head the file's own use map binds
 * (`imp_keys`: the imports that resolved to a project node, e.g. `use
 * crate::core;`) is that binding, not the std crate; a leading `::` always
 * names the crate. Known limit: the use map is file-wide, while an inline
 * `mod tests {}` does not inherit the file's top-level `use`; no import or
 * call row carries its inline module here, so a std path inside one is read
 * as the binding. Pure; unit-tested. */
static inline bool cbm_pipeline_rust_external_call_path(CBMLanguage lang, const char *callee_name,
                                                        const char **imp_keys, int imp_count) {
    if (lang != CBM_LANG_RUST || !callee_name) {
        return false;
    }
    /* `::std::path::x` is always an external crate in Rust 2018+: skip exactly
     * one leading separator (`::::x` stays rejected). */
    const char *const written = callee_name;
    if (callee_name[0] == ':' && callee_name[1] == ':') {
        callee_name += 2;
    }
    const bool crate_rooted = callee_name != written;
    const char *sep = strstr(callee_name, "::");
    if (!sep || sep == callee_name) {
        return false;
    }
    size_t len = (size_t)(sep - callee_name);
    static const char *const std_roots[] = {"std", "core", "alloc", "proc_macro"};
    bool std_root = false;
    for (size_t i = 0; i < sizeof(std_roots) / sizeof(std_roots[0]); i++) {
        if (strlen(std_roots[i]) == len && strncmp(callee_name, std_roots[i], len) == 0) {
            std_root = true;
            break;
        }
    }
    /* Only a std-rooted head can be shadowed: scan the use map for it alone. */
    for (int i = 0; std_root && !crate_rooted && imp_keys && i < imp_count; i++) {
        if (imp_keys[i] && strlen(imp_keys[i]) == len &&
            strncmp(imp_keys[i], callee_name, len) == 0) {
            return false;
        }
    }
    return std_root;
}

/* Is a Rust call external for both resolvers (pass_calls.c, pass_parallel.c)?
 * Either its LSP row names an external target, or its written path is rooted
 * in a std crate the file's use map does not rebind. One function, so the two
 * resolvers cannot drift. */
static inline bool cbm_pipeline_rust_call_external(CBMLanguage lang, const CBMResolvedCall *lsp,
                                                   const char *project_name,
                                                   const char *callee_name, const char **imp_keys,
                                                   int imp_count) {
    if (lsp &&
        cbm_pipeline_rust_external_target(lang, lsp->strategy, lsp->callee_qn, project_name)) {
        return true;
    }
    return cbm_pipeline_rust_external_call_path(lang, callee_name, imp_keys, imp_count);
}

typedef struct {
    const CBMResolvedCall *row;
    int original_index;
} cbm_pipeline_lsp_reference_index_entry_t;

typedef struct {
    cbm_pipeline_lsp_reference_index_entry_t *entries;
    int count;
} cbm_pipeline_lsp_reference_index_t;

/* Sort by exact occurrence while retaining extraction order within one site.
 * The final ordinal key is intentional: confidence ties keep the first row,
 * so an unstable qsort tie must not silently change semantic selection. */
static inline int cbm_pipeline_lsp_reference_index_entry_cmp(const void *left_ptr,
                                                             const void *right_ptr) {
    const cbm_pipeline_lsp_reference_index_entry_t *left =
        (const cbm_pipeline_lsp_reference_index_entry_t *)left_ptr;
    const cbm_pipeline_lsp_reference_index_entry_t *right =
        (const cbm_pipeline_lsp_reference_index_entry_t *)right_ptr;
    if (left->row->source_origin != right->row->source_origin) {
        return left->row->source_origin < right->row->source_origin ? -1 : 1;
    }
    if (left->row->site_start_byte != right->row->site_start_byte) {
        return left->row->site_start_byte < right->row->site_start_byte ? -1 : 1;
    }
    if (left->row->site_end_byte != right->row->site_end_byte) {
        return left->row->site_end_byte < right->row->site_end_byte ? -1 : 1;
    }
    if (left->original_index == right->original_index) {
        return 0;
    }
    return left->original_index < right->original_index ? -1 : 1;
}

/* Build one compact pointer index per extracted file. Invocation rows cannot
 * participate in CALL_REFERENCE matching and are excluded. False means only
 * allocation failure; callers must then use the unchanged linear matcher. */
static inline bool cbm_pipeline_lsp_reference_index_build(
    const CBMResolvedCallArray *arr, cbm_pipeline_lsp_reference_index_t *index) {
    if (!index) {
        return false;
    }
    index->entries = NULL;
    index->count = 0;
    if (!arr || arr->count <= 0) {
        return true;
    }

    int reference_count = 0;
    for (int i = 0; i < arr->count; i++) {
        if (arr->items[i].kind == CBM_RESOLVED_CALL_REFERENCE) {
            reference_count++;
        }
    }
    if (reference_count == 0) {
        return true;
    }
    if ((size_t)reference_count > SIZE_MAX / sizeof(cbm_pipeline_lsp_reference_index_entry_t)) {
        return false;
    }

    cbm_pipeline_lsp_reference_index_entry_t *entries =
        (cbm_pipeline_lsp_reference_index_entry_t *)malloc((size_t)reference_count *
                                                           sizeof(*entries));
    if (!entries) {
        return false;
    }
    int next = 0;
    for (int i = 0; i < arr->count; i++) {
        if (arr->items[i].kind != CBM_RESOLVED_CALL_REFERENCE) {
            continue;
        }
        entries[next].row = &arr->items[i];
        entries[next].original_index = i;
        next++;
    }
    qsort(entries, (size_t)reference_count, sizeof(*entries),
          cbm_pipeline_lsp_reference_index_entry_cmp);
    index->entries = entries;
    index->count = reference_count;
    return true;
}

static inline void cbm_pipeline_lsp_reference_index_free(
    cbm_pipeline_lsp_reference_index_t *index) {
    if (!index) {
        return;
    }
    free(index->entries);
    index->entries = NULL;
    index->count = 0;
}

static inline int cbm_pipeline_lsp_reference_site_cmp_usage(const CBMResolvedCall *row,
                                                            const CBMUsage *usage) {
    if (row->source_origin != usage->source_origin) {
        return row->source_origin < usage->source_origin ? -1 : 1;
    }
    if (row->site_start_byte != usage->site_start_byte) {
        return row->site_start_byte < usage->site_start_byte ? -1 : 1;
    }
    if (row->site_end_byte != usage->site_end_byte) {
        return row->site_end_byte < usage->site_end_byte ? -1 : 1;
    }
    return 0;
}

static inline const CBMResolvedCall *cbm_pipeline_lsp_reference_view_row(
    const CBMResolvedCallArray *arr, const cbm_pipeline_lsp_reference_index_entry_t *entries,
    int first, int offset) {
    return entries ? entries[first + offset].row : &arr->items[first + offset];
}

/* Look up the highest-confidence LSP resolution for a callable reference.
 * Reference records intentionally use a separate kind from invocations: an
 * function-value argument denotes a function value and must never enter the
 * CALLS pipeline.
 *
 * Only rows of the exact enclosing function match; ambiguity returns NULL so
 * the usage pipeline can fall back to the textual registry without fabricating
 * a semantic match.
 *
 * `entries` is either NULL for the original full-array fallback or a sorted
 * occurrence slice. The matching body is deliberately shared so indexing
 * cannot diverge on caller, reason, ambiguity, target identity, or confidence. */
static inline const CBMResolvedCall *cbm_pipeline_find_lsp_reference_view_in_graph(
    const CBMResolvedCallArray *arr, const cbm_pipeline_lsp_reference_index_entry_t *entries,
    int first, int row_count, const CBMUsage *usage, const cbm_gbuf_t *gbuf,
    const char *project_name) {
    if ((!entries && !arr) || row_count <= 0 || !usage || !usage->enclosing_func_qn ||
        !usage->ref_name) {
        return NULL;
    }

    const char *ref_leaf = cbm_lsp_bare_segment(usage->ref_name);
    if (!ref_leaf || !ref_leaf[0]) {
        return NULL;
    }

    const CBMResolvedCall *best_exact = NULL;
    bool exact_ambiguous = false;
    for (int i = 0; i < row_count; i++) {
        cbm_pipeline_lsp_reference_lookup_test_note_row();
        const CBMResolvedCall *rc = cbm_pipeline_lsp_reference_view_row(arr, entries, first, i);
        if (rc->kind != CBM_RESOLVED_CALL_REFERENCE || !rc->caller_qn || !rc->callee_qn ||
            rc->confidence < CBM_LSP_CONFIDENCE_FLOOR) {
            continue;
        }
        if (strcmp(rc->caller_qn, usage->enclosing_func_qn) != 0 ||
            !cbm_pipeline_source_occurrence_eq(usage->site_start_byte, usage->site_end_byte,
                                               usage->source_origin, rc->site_start_byte,
                                               rc->site_end_byte, rc->source_origin)) {
            continue;
        }
        bool name_matches = strcmp(cbm_lsp_bare_segment(rc->callee_qn), ref_leaf) == 0;
        bool semantic_reason_matches = cbm_pipeline_reference_reason_matches(rc, ref_leaf);
        if (!name_matches && !semantic_reason_matches) {
            continue;
        }
        if (!best_exact) {
            best_exact = rc;
            continue;
        }
        if (!cbm_pipeline_invocation_targets_equal(best_exact->callee_qn, rc->callee_qn, gbuf,
                                                   project_name)) {
            exact_ambiguous = true;
            continue;
        }
        if (rc->confidence > best_exact->confidence) {
            best_exact = rc;
        }
    }
    return exact_ambiguous ? NULL : best_exact;
}

/* Full-array compatibility/fallback path. Allocation failure in either
 * materializer deliberately lands here rather than dropping semantic edges. */
static inline const CBMResolvedCall *cbm_pipeline_find_lsp_reference_in_graph(
    const CBMResolvedCallArray *arr, const CBMUsage *usage, const cbm_gbuf_t *gbuf,
    const char *project_name) {
    int count = arr ? arr->count : 0;
    return cbm_pipeline_find_lsp_reference_view_in_graph(arr, NULL, 0, count, usage, gbuf,
                                                         project_name);
}

/* Binary-search the exact (origin,start,end) occurrence, then run the shared
 * matcher only over that stable-order slice. A NULL index means construction
 * failed and selects the original linear fallback above. */
static inline const CBMResolvedCall *cbm_pipeline_find_lsp_reference_indexed_in_graph(
    const CBMResolvedCallArray *arr, const cbm_pipeline_lsp_reference_index_t *index,
    const CBMUsage *usage, const cbm_gbuf_t *gbuf, const char *project_name) {
    if (!index) {
        return cbm_pipeline_find_lsp_reference_in_graph(arr, usage, gbuf, project_name);
    }
    if (!usage || !usage->enclosing_func_qn || !usage->ref_name || index->count <= 0) {
        return NULL;
    }

    int low = 0;
    int high = index->count;
    while (low < high) {
        int middle = low + (high - low) / 2;
        if (cbm_pipeline_lsp_reference_site_cmp_usage(index->entries[middle].row, usage) < 0) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    int first = low;
    high = index->count;
    while (low < high) {
        int middle = low + (high - low) / 2;
        if (cbm_pipeline_lsp_reference_site_cmp_usage(index->entries[middle].row, usage) <= 0) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    int row_count = low - first;
    return cbm_pipeline_find_lsp_reference_view_in_graph(arr, index->entries, first, row_count,
                                                         usage, gbuf, project_name);
}

/* String-strict helper retained for unit tests and callers without a graph.
 * Production edge materialization uses the graph-aware variant above. */
static inline const CBMResolvedCall *cbm_pipeline_find_lsp_reference(
    const CBMResolvedCallArray *arr, const CBMUsage *usage) {
    return cbm_pipeline_find_lsp_reference_in_graph(arr, usage, NULL, NULL);
}

/* ── C member access: bind a field through its owner ─────────────────
 *
 * The member half of `a.b` / `a->b` is not a name in any scope: only the type
 * of `a` gives `b` a meaning. The C LSP publishes that as FIELD_REFERENCE rows,
 * one per (enclosing function, owner field). The usage and read/write
 * resolvers join them by enclosing function and member name, which is exactly
 * the granularity of the function -> Field edge they emit. */

/* FIELD_REFERENCE rows sorted by (caller, member name, target). A NULL `rows`
 * with a nonzero source array means the allocation failed and lookups scan the
 * array instead, so no typed edge is ever lost to an index. */
typedef struct {
    const CBMResolvedCall **rows;
    int count;
} cbm_pipeline_lsp_field_index_t;

static inline bool cbm_pipeline_lsp_field_row_usable(const CBMResolvedCall *row) {
    return row->kind == CBM_RESOLVED_FIELD_REFERENCE && row->caller_qn && row->callee_qn &&
           row->confidence >= CBM_LSP_CONFIDENCE_FLOOR;
}

static inline int cbm_pipeline_lsp_field_key_cmp(const CBMResolvedCall *row, const char *caller_qn,
                                                 const char *member) {
    int by_caller = strcmp(row->caller_qn, caller_qn);
    return by_caller != 0 ? by_caller : strcmp(cbm_lsp_bare_segment(row->callee_qn), member);
}

static inline int cbm_pipeline_lsp_field_row_cmp(const void *left_ptr, const void *right_ptr) {
    const CBMResolvedCall *left = *(const CBMResolvedCall *const *)left_ptr;
    const CBMResolvedCall *right = *(const CBMResolvedCall *const *)right_ptr;
    int by_key = cbm_pipeline_lsp_field_key_cmp(left, right->caller_qn,
                                                cbm_lsp_bare_segment(right->callee_qn));
    return by_key != 0 ? by_key : strcmp(left->callee_qn, right->callee_qn);
}

/* False means only allocation failure; lookups then take the linear path. */
static inline bool cbm_pipeline_lsp_field_index_build(const CBMResolvedCallArray *arr,
                                                      cbm_pipeline_lsp_field_index_t *index) {
    index->rows = NULL;
    index->count = 0;
    int field_count = 0;
    for (int i = 0; arr && i < arr->count; i++) {
        if (cbm_pipeline_lsp_field_row_usable(&arr->items[i])) {
            field_count++;
        }
    }
    if (field_count == 0) {
        return true;
    }
    const CBMResolvedCall **rows = (const CBMResolvedCall **)cbm_alloc(
        CBM_MEM_CLASS_EXTRACT, (size_t)field_count * sizeof(*rows));
    if (!rows) {
        return false;
    }
    int next = 0;
    for (int i = 0; i < arr->count; i++) {
        if (cbm_pipeline_lsp_field_row_usable(&arr->items[i])) {
            rows[next++] = &arr->items[i];
        }
    }
    qsort(rows, (size_t)field_count, sizeof(*rows), cbm_pipeline_lsp_field_row_cmp);
    index->rows = rows;
    index->count = field_count;
    return true;
}

static inline void cbm_pipeline_lsp_field_index_free(cbm_pipeline_lsp_field_index_t *index) {
    cbm_free(CBM_MEM_CLASS_EXTRACT, (void *)index->rows);
    index->rows = NULL;
    index->count = 0;
}

/* Walks the owner rows of one (function, member name). `index` NULL selects
 * the linear scan over `arr`. */
typedef struct {
    const cbm_pipeline_lsp_field_index_t *index;
    const CBMResolvedCallArray *arr;
    const char *caller_qn;
    const char *member;
    int next;
} cbm_pipeline_lsp_field_cursor_t;

static inline cbm_pipeline_lsp_field_cursor_t cbm_pipeline_lsp_field_cursor(
    const CBMResolvedCallArray *arr, const cbm_pipeline_lsp_field_index_t *index,
    const char *caller_qn, const char *member) {
    cbm_pipeline_lsp_field_cursor_t cursor = {index, arr, caller_qn, member, 0};
    if (index && caller_qn && member) {
        int low = 0;
        int high = index->count;
        while (low < high) {
            int middle = low + (high - low) / 2;
            if (cbm_pipeline_lsp_field_key_cmp(index->rows[middle], caller_qn, member) < 0) {
                low = middle + 1;
            } else {
                high = middle;
            }
        }
        cursor.next = low;
    }
    return cursor;
}

static inline const CBMResolvedCall *cbm_pipeline_lsp_field_next(
    cbm_pipeline_lsp_field_cursor_t *cursor) {
    if (!cursor->caller_qn || !cursor->member) {
        return NULL;
    }
    if (cursor->index) {
        if (cursor->next >= cursor->index->count) {
            return NULL;
        }
        const CBMResolvedCall *row = cursor->index->rows[cursor->next];
        if (cbm_pipeline_lsp_field_key_cmp(row, cursor->caller_qn, cursor->member) != 0) {
            return NULL;
        }
        cursor->next++;
        return row;
    }
    while (cursor->arr && cursor->next < cursor->arr->count) {
        const CBMResolvedCall *row = &cursor->arr->items[cursor->next++];
        if (cbm_pipeline_lsp_field_row_usable(row) &&
            cbm_pipeline_lsp_field_key_cmp(row, cursor->caller_qn, cursor->member) == 0) {
            return row;
        }
    }
    return NULL;
}

/* The graph node of an owner row, or NULL when the owner is not a project
 * Field (a libc struct, say). Exact QN only: a name fallback here would undo
 * the typing the row carries. */
static inline const cbm_gbuf_node_t *cbm_pipeline_lsp_field_node(const cbm_gbuf_t *gbuf,
                                                                 const char *project_name,
                                                                 const CBMResolvedCall *row) {
    const cbm_gbuf_node_t *node = cbm_pipeline_lsp_target_node(gbuf, project_name, row->callee_qn);
    return node && node->label && strcmp(node->label, "Field") == 0 ? node : NULL;
}

/* The Field a C/C++ member call (`cb.close(ctx)`) lands on, decided by the
 * type of its object: among the owner rows of (enclosing function, member
 * name) that name a project Field, the one with the smallest QN, so the
 * sequential scan and the sorted index agree. *typed says whether the LSP
 * typed the object at all; NULL with *typed set means "typed, and no project
 * Field is meant", NULL without it means the caller may try the member name. */
static inline const cbm_gbuf_node_t *cbm_pipeline_c_member_call_field(
    const CBMResolvedCallArray *arr, const cbm_pipeline_lsp_field_index_t *index,
    const cbm_gbuf_t *gbuf, const char *project_name, const char *enclosing_func_qn,
    const char *callee_text, bool *typed) {
    cbm_pipeline_lsp_field_cursor_t owners = cbm_pipeline_lsp_field_cursor(
        arr, index, enclosing_func_qn, cbm_lsp_bare_segment(callee_text));
    const cbm_gbuf_node_t *best = NULL;
    const CBMResolvedCall *owner;
    *typed = false;
    while ((owner = cbm_pipeline_lsp_field_next(&owners)) != NULL) {
        *typed = true;
        const cbm_gbuf_node_t *field = cbm_pipeline_lsp_field_node(gbuf, project_name, owner);
        if (field && (!best || strcmp(field->qualified_name, best->qualified_name) < 0)) {
            best = field;
        }
    }
    return best;
}

/* Confidence of a member call bound by the type of its object, and of one
 * bound because the project holds exactly one Field of that name. */
#define CBM_CONF_MEMBER_TYPED 0.95
#define CBM_CONF_MEMBER_UNIQUE 0.75

/* The complete rule for a C/C++ member call: the Field the object's type
 * names; for an object the LSP could not type, the one Field of that name in
 * the project, where allow_unique_name says the file follows the C member rule
 * (cbm_c_member_rule_file) -- in other C++ files an untyped `u->size()` is a
 * method of a type the project does not hold far more often than a call
 * through some struct's member; otherwise NULL. On a hit *res is rewritten to
 * that Field. */
static inline const cbm_gbuf_node_t *cbm_pipeline_c_member_call_resolve(
    const CBMResolvedCallArray *arr, const cbm_pipeline_lsp_field_index_t *index,
    const cbm_gbuf_t *gbuf, const cbm_registry_t *registry, const char *project_name,
    const char *enclosing_func_qn, const char *callee_text, bool allow_unique_name,
    cbm_resolution_t *res) {
    bool typed = false;
    const cbm_gbuf_node_t *field = cbm_pipeline_c_member_call_field(
        arr, index, gbuf, project_name, enclosing_func_qn, callee_text, &typed);
    if (!field && !typed && allow_unique_name) {
        const char *only =
            cbm_registry_unique_field_qn(registry, cbm_lsp_bare_segment(callee_text));
        field = only ? cbm_gbuf_find_by_qn(gbuf, only) : NULL;
    }
    if (field) {
        res->qualified_name = field->qualified_name;
        res->strategy = typed ? "lsp_field_access" : "unique_name";
        res->confidence = typed ? CBM_CONF_MEMBER_TYPED : CBM_CONF_MEMBER_UNIQUE;
        res->candidate_count = SKIP_ONE;
    }
    return field;
}

/* Resolve an LSP-emitted callee_qn to a graph-buffer node.
 *
 * Per-file LSPs sometimes emit `callee_qn` as the raw package-shaped
 * import path the source code uses rather than the project-qualified QN
 * the gbuf actually stores. The rule is:
 *   1. try the LSP-emitted QN as-is;
 *   2. retry with `<project>.<callee_qn>` when needed;
 *   3. then the C-preprocessor macro of that name (see below).
 *
 * Returns the matching node, or NULL if no lookup hits. */
static inline const cbm_gbuf_node_t *cbm_pipeline_lsp_target_node(const cbm_gbuf_t *gbuf,
                                                                  const char *project_name,
                                                                  const char *callee_qn) {
    if (!gbuf || !callee_qn) {
        return NULL;
    }
    const cbm_gbuf_node_t *direct = cbm_gbuf_find_by_qn(gbuf, callee_qn);
    if (direct) {
        return direct;
    }
    /* Exact retries, in tie-rule order (CBM_MACRO_QN_SUFFIX): the definition
     * first -- the QN as given, then with the project prefix -- and only when
     * neither names a node the C-preprocessor macro of that name, in the same
     * two spellings. The macro case is a prototype the C resolver knows whose
     * only node in the graph is its rename macro (`extern T f(...);` plus
     * `#define f f_v2`). One buffer, "<project>.<callee_qn>#macro", serves all
     * three retries. */
    size_t proj_len = (project_name && project_name[0]) ? strlen(project_name) : 0;
    size_t callee_len = strlen(callee_qn);
    size_t suffix_len = sizeof(CBM_MACRO_QN_SUFFIX) - 1U;
    bool add_prefix = proj_len > 0 && !(strncmp(callee_qn, project_name, proj_len) == 0 &&
                                        callee_qn[proj_len] == '.');
    if (proj_len <= SIZE_MAX - callee_len - suffix_len - 2U) {
        char *buf = (char *)malloc(proj_len + 1U + callee_len + suffix_len + 1U);
        if (buf) {
            char *own = buf + proj_len + 1U; /* callee_qn inside the buffer */
            if (proj_len > 0) {
                memcpy(buf, project_name, proj_len);
            }
            buf[proj_len] = '.';
            memcpy(own, callee_qn, callee_len + 1U);
            const cbm_gbuf_node_t *hit = add_prefix ? cbm_gbuf_find_by_qn(gbuf, buf) : NULL;
            if (!hit) {
                memcpy(own + callee_len, CBM_MACRO_QN_SUFFIX, suffix_len + 1U);
                hit = cbm_gbuf_find_by_qn(gbuf, own);
                if (!hit && add_prefix) {
                    hit = cbm_gbuf_find_by_qn(gbuf, buf);
                }
            }
            free(buf);
            if (hit) {
                return hit;
            }
        }
    }
    return NULL;
}

#endif /* CBM_PIPELINE_LSP_RESOLVE_H */
