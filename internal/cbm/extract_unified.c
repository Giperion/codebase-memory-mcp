#include "extract_unified.h"
#include "arena.h" // cbm_arena_sprintf
#include "cbm.h"   // CBMExtractCtx
#include "helpers.h"
#include "lang_specs.h"      // CBMLangSpec, cbm_lang_spec, CBM_LANG_*
#include "tree_sitter/api.h" // TSNode, TSTreeCursor, ts_tree_cursor_*, ts_node_*
#include "foundation/constants.h"
#include "foundation/compat.h" // cbm_thread_cpu_time_ns
#include <stdlib.h>
#include <stdint.h> // uint32_t, uint8_t
#include <string.h>
#include "resolve_stats.h"

// --- Scope stack management ---

static bool ensure_scope_capacity(WalkState *state) {
    if (state->scope_top < state->scope_capacity) {
        return true;
    }
    int new_capacity = state->scope_capacity > 0 ? state->scope_capacity * 2 : MAX_SCOPES;
    CBMWalkScope *grown =
        (CBMWalkScope *)cbm_arena_alloc(state->arena, (size_t)new_capacity * sizeof(*grown));
    if (!grown) {
        return false;
    }
    memcpy(grown, state->scopes, (size_t)state->scope_top * sizeof(*grown));
    state->scopes = grown;
    state->scope_capacity = new_capacity;
    return true;
}

static const CBMLexicalScope *lexical_scope_by_id(const WalkState *state, uint32_t id) {
    return state && id > 0 && id <= (uint32_t)state->lexical_scope_count
               ? &state->lexical_scopes[id - 1U]
               : NULL;
}

static CBMLexicalScope *mutable_lexical_scope_by_id(WalkState *state, uint32_t id) {
    return state && id > 0 && id <= (uint32_t)state->lexical_scope_count
               ? &state->lexical_scopes[id - 1U]
               : NULL;
}

static uint32_t current_lexical_scope_id(const WalkState *state) {
    if (!state) {
        return 0;
    }
    for (int i = state->scope_top - 1; i >= 0; i--) {
        if (state->scopes[i].lexical_scope_id != 0) {
            return state->scopes[i].lexical_scope_id;
        }
    }
    return state->root_lexical_scope_id;
}

static bool ensure_lexical_scope_capacity(WalkState *state) {
    if (state->lexical_scope_count < state->lexical_scope_capacity) {
        return true;
    }
    if (state->lexical_scope_capacity > INT32_MAX / PAIR_LEN) {
        state->lexical_binding_tracking_failed = true;
        return false;
    }
    int new_capacity = state->lexical_scope_capacity * PAIR_LEN;
    CBMLexicalScope *grown =
        (CBMLexicalScope *)cbm_arena_alloc(state->arena, (size_t)new_capacity * sizeof(*grown));
    if (!grown) {
        state->lexical_binding_tracking_failed = true;
        return false;
    }
    memcpy(grown, state->lexical_scopes, (size_t)state->lexical_scope_count * sizeof(*grown));
    state->lexical_scopes = grown;
    state->lexical_scope_capacity = new_capacity;
    return true;
}

static uint32_t add_lexical_scope(WalkState *state, TSNode node, CBMLexicalScopeKind kind) {
    if (!state || ts_node_is_null(node) || !ensure_lexical_scope_capacity(state)) {
        return 0;
    }
    uint32_t parent_id = current_lexical_scope_id(state);
    CBMLexicalScope *scope = &state->lexical_scopes[state->lexical_scope_count];
    scope->id = (uint32_t)state->lexical_scope_count + 1U;
    scope->parent_id = parent_id;
    scope->start_byte = ts_node_start_byte(node);
    scope->end_byte = ts_node_end_byte(node);
    scope->kind = (uint8_t)kind;
    state->lexical_scope_count++;
    return scope->id;
}

static bool push_scope(WalkState *state, uint8_t kind, uint32_t depth, const char *qn) {
    if (!ensure_scope_capacity(state)) {
        return false;
    }
    CBMWalkScope *f = &state->scopes[state->scope_top];
    f->kind = kind;
    f->depth = depth;
    f->qn = qn;
    f->lexical_scope_id = 0;
    /* Save the complete displaced tuple, then apply this frame's effect --
     * pop_expired_scopes restores verbatim. O(1) either way; see the
     * CBMWalkScope comment for the quadratic recompute this replaces. */
    f->prev_enclosing_func_qn = state->enclosing_func_qn;
    f->prev_enclosing_class_qn = state->enclosing_class_qn;
    f->prev_enclosing_class_node = state->enclosing_class_node;
    f->prev_callee_expr = state->callee_expr;
    f->prev_callee_leaf = state->callee_leaf;
    f->prev_inside_import = state->inside_import;
    f->prev_loop_depth = state->loop_depth;
    f->prev_branch_depth = state->branch_depth;
    switch (kind) {
    case SCOPE_FUNC:
        state->enclosing_func_qn = qn;
        break;
    case SCOPE_CLASS:
    case SCOPE_NAMESPACE:
        state->enclosing_class_qn = qn;
        /* push_lexical_scope records the node; a node-less push has none. */
        state->enclosing_class_node = (TSNode){0};
        break;
    case SCOPE_CALL:
        /* push_call_scope applies the callee pair. */
        break;
    case SCOPE_IMPORT:
        state->inside_import = true;
        break;
    case SCOPE_LOOP:
        state->loop_depth++;
        break;
    case SCOPE_BRANCH:
        state->branch_depth++;
        break;
    default:
        break;
    }
    state->scope_top++;
    return true;
}

static bool push_lexical_scope(WalkState *state, uint8_t walk_kind, uint32_t depth, const char *qn,
                               TSNode node, CBMLexicalScopeKind lexical_kind) {
    if (!push_scope(state, walk_kind, depth, qn)) {
        state->lexical_binding_tracking_failed = true;
        return false;
    }
    if (walk_kind == SCOPE_CLASS || walk_kind == SCOPE_NAMESPACE) {
        state->enclosing_class_node = node;
    }
    state->scopes[state->scope_top - SKIP_ONE].lexical_scope_id =
        add_lexical_scope(state, node, lexical_kind);
    return true;
}

#ifdef CBM_ENABLE_TEST_SEAMS
/* Re-entries of an existing lexical scope left before one fails; -1: none
 * fails. */
static CBM_TLS int scope_reentry_left = -1;
void cbm_extract_test_scope_reentry_fail_after(int successful_pushes) {
    scope_reentry_left = successful_pushes;
}
#endif

static bool push_existing_lexical_scope(WalkState *state, uint8_t walk_kind, uint32_t depth,
                                        const char *qn, uint32_t lexical_scope_id, TSNode node) {
    CBMLexicalScope *scope = mutable_lexical_scope_by_id(state, lexical_scope_id);
    bool seam_fails = false;
#ifdef CBM_ENABLE_TEST_SEAMS
    seam_fails = scope_reentry_left == 0;
    if (scope_reentry_left > 0) {
        scope_reentry_left--;
    }
#endif
    if (!scope || seam_fails || !push_scope(state, walk_kind, depth, qn)) {
        state->lexical_binding_tracking_failed = true;
        return false;
    }
    state->scopes[state->scope_top - SKIP_ONE].lexical_scope_id = lexical_scope_id;
    uint32_t end_byte = ts_node_end_byte(node);
    if (end_byte > scope->end_byte) {
        scope->end_byte = end_byte;
    }
    return true;
}

static uint32_t active_same_function_scope_id(const WalkState *state, const char *function_qn,
                                              TSNode node) {
    if (!state || !function_qn) {
        return 0;
    }
    uint32_t start = ts_node_start_byte(node);
    uint32_t end = ts_node_end_byte(node);
    for (int i = state->scope_top - 1; i >= 0; i--) {
        if (state->scopes[i].kind != SCOPE_FUNC || !state->scopes[i].qn ||
            strcmp(state->scopes[i].qn, function_qn) != 0) {
            continue;
        }
        const CBMLexicalScope *scope =
            lexical_scope_by_id(state, state->scopes[i].lexical_scope_id);
        if (scope && scope->start_byte <= start && end <= scope->end_byte) {
            return scope->id;
        }
    }
    return 0;
}

static bool push_function_scope(WalkState *state, uint32_t depth, const char *function_qn,
                                TSNode node) {
    uint32_t existing_id = active_same_function_scope_id(state, function_qn, node);
    return existing_id ? push_existing_lexical_scope(state, SCOPE_FUNC, depth, function_qn,
                                                     existing_id, node)
                       : push_lexical_scope(state, SCOPE_FUNC, depth, function_qn, node,
                                            CBM_LEXICAL_SCOPE_FUNCTION);
}

static void push_call_scope(WalkState *state, uint32_t depth,
                            const CBMInvocationDescriptor *invocation) {
    if (!invocation || !invocation->raw_call_emitted ||
        (ts_node_is_null(invocation->callee_expr) && ts_node_is_null(invocation->callee_leaf))) {
        return;
    }
    if (!push_scope(state, SCOPE_CALL, depth, NULL)) {
        return;
    }
    /* Apply the CALL effect (push_scope saved the displaced tuple already). */
    state->callee_expr = invocation->callee_expr;
    state->callee_leaf = invocation->callee_leaf;
}

// Pop scopes that we've ascended out of (depth >= current cursor depth),
// restoring the walk-state tuple each frame displaced. LIFO order keeps the
// restores exact; O(1) per frame.
static void pop_expired_scopes(WalkState *state, uint32_t cur_depth) {
    while (state->scope_top > 0 && state->scopes[state->scope_top - SKIP_ONE].depth >= cur_depth) {
        const CBMWalkScope *f = &state->scopes[--state->scope_top];
        state->enclosing_func_qn = f->prev_enclosing_func_qn;
        state->enclosing_class_qn = f->prev_enclosing_class_qn;
        state->enclosing_class_node = f->prev_enclosing_class_node;
        state->callee_expr = f->prev_callee_expr;
        state->callee_leaf = f->prev_callee_leaf;
        state->inside_import = f->prev_inside_import;
        state->loop_depth = f->prev_loop_depth;
        state->branch_depth = f->prev_branch_depth;
    }
}

/* C# 14 extension block members parse as local functions in the body of a
 * constructor named `extension`, which the def extractor lifts onto the
 * enclosing type as methods (#2071). Climbs the same conditional blocks the
 * def side's member iterator flattens, so #if branches count as members. */
static bool csharp_is_extension_member(const CBMExtractCtx *ctx, TSNode node,
                                       const WalkState *state) {
    const char **conditional = cbm_conditional_block_types(ctx->language);
    TSNode up = cbm_node_parent(node);
    while (conditional && !ts_node_is_null(up) && cbm_kind_in_set(up, conditional)) {
        up = cbm_node_parent(up);
    }
    if (ts_node_is_null(up) || strcmp(ts_node_type(up), "block") != 0 ||
        ts_node_is_null(state->enclosing_class_node)) {
        return false;
    }
    TSNode owner = cbm_node_parent(up);
    return !ts_node_is_null(owner) &&
           cbm_csharp_is_extension_block(owner, state->enclosing_class_node, ctx->source);
}

// Compute function QN for scope tracking.
static const char *compute_func_qn(CBMExtractCtx *ctx, TSNode node, const WalkState *state) {
    /* The preprocessed view of a C/C++ file: a body whose lines are a raw
     * GoogleTest definition's is that test, whatever its expanded head reads. */
    if (ctx->pp_test_spans && strcmp(ts_node_type(node), "function_definition") == 0) {
        const char *raw_test = cbm_test_span_owner_qn(ctx->pp_test_spans, node);
        if (raw_test) {
            return raw_test;
        }
    }

    /* C# local functions nested in a member have no graph node. Attribute calls
     * in them to the enclosing function, whose definition span contains the
     * call site, rather than to the file node (#2964); the C# LSP names the
     * same caller, so its resolutions still join. Two local_function_statement
     * shapes ARE nodes and fall through to keep the QN that node carries: a
     * top-level local function (top-level statements, module-qualified) and a
     * C# 14 extension block member (lifted onto the type, class-qualified). */
    if (ctx->language == CBM_LANG_CSHARP &&
        strcmp(ts_node_type(node), "local_function_statement") == 0 && state->enclosing_func_qn &&
        state->enclosing_func_qn != ctx->module_qn &&
        !csharp_is_extension_member(ctx, node, state)) {
        return state->enclosing_func_qn;
    }

    /* Resolve the function name via the single shared resolver (extract_defs) so
     * call-scope attribution agrees with definition extraction. */
    TSNode name_node = cbm_resolve_func_name(node, ctx->language);
    if (ts_node_is_null(name_node)) {
        return NULL;
    }

    char *name = cbm_func_name_node_text(ctx->arena, name_node, ctx->source, ctx->language);
    if (!name || !name[0]) {
        return NULL;
    }

    /* GoogleTest `TEST(Suite, Case) {...}` and its four siblings: the def
     * extractor names the definition TEST_Suite_Case (#1266). Name the call
     * scope through the same helper, or every call in the body names a
     * definition that was never minted and is sourced at the File node. */
    char *test_name = cbm_cpp_test_macro_name(
        ctx->arena, cbm_cpp_test_macro_names_on(ctx->language), name, node, ctx->source);
    if (test_name) {
        name = test_name;
    }

    /* C++ out-of-line method `void Foo::bar() {...}`: the def extractor
     * records this as Method "proj.file.Foo.bar". The call-scope QN must match
     * (be class-qualified) so an in-body call sources to the method, not a bare
     * "proj.file.bar" that no node carries (#554/#621). The class path comes from
     * the qualified declarator, under the enclosing namespace when the definition
     * sits in a namespace block. */
    if (ctx->language == CBM_LANG_CPP && strcmp(ts_node_type(node), "function_definition") == 0) {
        char *scope_name = cbm_cpp_out_of_line_parent_class(ctx->arena, node, ctx->source);
        if (scope_name && scope_name[0]) {
            const char *class_qn =
                state->enclosing_class_qn
                    ? cbm_arena_sprintf(ctx->arena, "%s.%s", state->enclosing_class_qn, scope_name)
                    : cbm_fqn_compute(ctx->arena, ctx->project, ctx->rel_path, scope_name);
            return cbm_arena_sprintf(ctx->arena, "%s.%s", class_qn, name);
        }
    }

    if (state->enclosing_class_qn) {
        return cbm_arena_sprintf(ctx->arena, "%s.%s", state->enclosing_class_qn, name);
    }
    /* This enclosing-func QN matches the def QN and the LSP caller_qn (the
     * lsp_resolve join keys on exact equality). */
    return cbm_fqn_compute_source_lang(ctx->arena, ctx->project, ctx->rel_path, name,
                                       ctx->language);
}

// Compute class QN for scope tracking.
static const char *compute_class_qn(CBMExtractCtx *ctx, TSNode node, const WalkState *state) {
    TSNode name_node = ts_node_child_by_field_name(node, TS_FIELD("name"));
    /* Rust: impl_item has no `name` field; the implementing type is in the `type`
     * field (`impl Calc {...}` / `impl Trait for Calc {...}` both -> Calc). Without a class scope,
     * an impl method's QN drops the type (proj.file.method) and no longer matches the
     * class-qualified def-side Method node, so in-body calls fall back to the Module. */
    if (ts_node_is_null(name_node) && ctx->language == CBM_LANG_RUST &&
        strcmp(ts_node_type(node), "impl_item") == 0) {
        name_node = ts_node_child_by_field_name(node, TS_FIELD("type"));
    }
    if (ts_node_is_null(name_node)) {
        return NULL;
    }

    char *name = cbm_node_text(ctx->arena, name_node, ctx->source);
    if (!name || !name[0]) {
        return NULL;
    }
    /* Rust: the impl's type text carries its generic arguments (`impl<T> Gen<T>`,
     * `impl<'a> Parser<'a>`), which the def side strips before naming the type
     * (extract_defs.c extract_rust_impl: `Buffer<T>` -> `Buffer`). Strip them the
     * same way, or every method of a generic impl gets a scope QN no node carries
     * and all its calls fall back to the File node. */
    if (ctx->language == CBM_LANG_RUST && strcmp(ts_node_type(node), "impl_item") == 0) {
        char *lt = strchr(name, '<');
        if (lt == name) {
            return NULL; /* `<T as Tr>`-style self type: no name to scope by */
        }
        if (lt) {
            *lt = '\0';
        }
    }

    /* C#: a generic type's QN carries its arity (X`1), as the def walk names
     * it (extract_defs.c emit_class_def); the two must agree or the type's
     * calls source to no node. */
    if (ctx->language == CBM_LANG_CSHARP) {
        int arity = cbm_csharp_type_arity(node);
        if (arity > 0) {
            name = cbm_arena_sprintf(ctx->arena, "%s`%d", name, arity);
            if (!name) {
                return NULL;
            }
        }
    }

    /* Nested class: prefix with the enclosing class QN (Outer.Inner) so this
     * scope QN matches the def-side class QN (extract_defs.c compute_class_qn /
     * extract_class_def), which the lsp_resolve join requires for nested types. */
    if (state && state->enclosing_class_qn) {
        return cbm_arena_sprintf(ctx->arena, "%s.%s", state->enclosing_class_qn, name);
    }

    return cbm_fqn_compute_source_lang(ctx->arena, ctx->project, ctx->rel_path, name,
                                       ctx->language);
}

// --- Main unified cursor walk ---

/* Extra nodes are grammar-declared trivia (most commonly comments). They still
 * participate in cursor traversal and scope expiry, but none of the unified
 * semantic handlers consumes their contents; documentation is collected by
 * the definition/LSP passes. */
static bool is_unified_trivia_node(TSNode node) {
    return ts_node_is_extra(node);
}

// Static node-kind membership is not enough to make a whole subtree an import
// scope.
static bool is_actual_import_boundary(CBMExtractCtx *ctx, TSNode node, const CBMLangSpec *spec) {
    bool direct_import = spec->import_node_types && cbm_kind_in_set(node, spec->import_node_types);
    bool from_import = spec->import_from_types && cbm_kind_in_set(node, spec->import_from_types);
    if (!direct_import && !from_import) {
        return false;
    }

    switch (ctx->language) {
    case CBM_LANG_CSHARP:
        /* cs_import_types also lists namespace_declaration (so the import pass
         * can map namespace names) and using_statement (C#'s RAII block, a
         * grammar-name collision with using_directive). Neither is an import
         * CONTEXT: treating them as one put every namespaced C# file's whole
         * body behind inside_import, which both suppressed ordinary usage
         * extraction there and sent every identifier through the ancestor-
         * walking import-binding check — 92% of extract time on wide files
         * (dotnet/runtime JIT torture tests, 490 s for one 147 KB file). Only
         * the using DIRECTIVE opens an import scope. */
        return strcmp(ts_node_type(node), "using_directive") == 0;
    default:
        return true;
    }
}

static bool unified_kind_in_set(const char *kind, const char *const *set) {
    for (int i = 0; kind && set && set[i]; i++) {
        if (strcmp(kind, set[i]) == 0) {
            return true;
        }
    }
    return false;
}

static bool lexical_boundary_kind(TSNode node, CBMLexicalScopeKind *out_kind) {
    const char *kind = ts_node_type(node);
    static const char *const block_kinds[] = {
        "block",         "compound_statement", "switch_body",     "catch_clause", "finally_clause",
        "for_statement", "foreach_statement",  "loop_expression", "match_block",  NULL};
    static const char *const anonymous_function_kinds[] = {
        "lambda_expression", "anonymous_method_expression", "closure_expression", NULL};
    /* Rust inline modules own independent item/import namespaces. Without a
     * concrete module scope, `mod inner { use ... as x; }` leaks x into every
     * sibling function in the file. */
    if (strcmp(kind, "mod_item") == 0) {
        *out_kind = CBM_LEXICAL_SCOPE_MODULE;
        return true;
    }
    if (unified_kind_in_set(kind, anonymous_function_kinds)) {
        *out_kind = CBM_LEXICAL_SCOPE_FUNCTION;
        return true;
    }
    if (unified_kind_in_set(kind, block_kinds)) {
        *out_kind = CBM_LEXICAL_SCOPE_BLOCK;
        return true;
    }
    return false;
}

static bool node_already_has_lexical_scope(const WalkState *state, TSNode node) {
    uint32_t start = ts_node_start_byte(node);
    uint32_t end = ts_node_end_byte(node);
    for (int i = state->scope_top - 1; i >= 0; i--) {
        const CBMLexicalScope *scope =
            lexical_scope_by_id(state, state->scopes[i].lexical_scope_id);
        if (scope && scope->start_byte == start && scope->end_byte == end) {
            return true;
        }
    }
    return false;
}

static void push_lexical_boundary(TSNode node, WalkState *state, uint32_t depth) {
    CBMLexicalScopeKind kind;
    if (!node_already_has_lexical_scope(state, node) && lexical_boundary_kind(node, &kind)) {
        (void)push_lexical_scope(state, SCOPE_LEXICAL, depth, NULL, node, kind);
    }
}

// Push scope markers for function, class, call, and import boundary nodes.
static void push_boundary_scopes(CBMExtractCtx *ctx, TSNode node, const CBMLangSpec *spec,
                                 WalkState *state, uint32_t depth,
                                 const CBMInvocationDescriptor *invocation) {
    if (spec->function_node_types && cbm_kind_in_set(node, spec->function_node_types)) {
        const char *fqn = compute_func_qn(ctx, node, state);
        if (fqn) {
            (void)push_function_scope(state, depth, fqn, node);
        }
    } else if (cbm_is_namespace_scope_kind(ctx->language, ts_node_type(node))) {
        const char *namespace_qn = compute_class_qn(ctx, node, state);
        if (namespace_qn) {
            push_lexical_scope(state, SCOPE_NAMESPACE, depth, namespace_qn, node,
                               CBM_LEXICAL_SCOPE_MODULE);
        }
    } else if (spec->class_node_types && cbm_kind_in_set(node, spec->class_node_types)) {
        const char *cqn = compute_class_qn(ctx, node, state);
        if (cqn) {
            push_lexical_scope(state, SCOPE_CLASS, depth, cqn, node, CBM_LEXICAL_SCOPE_CLASS);
        }
    }

    push_lexical_boundary(node, state, depth);
    push_call_scope(state, depth, invocation);
    if (is_actual_import_boundary(ctx, node, spec)) {
        push_scope(state, SCOPE_IMPORT, depth, NULL);
    }
    /* Loop / branch nesting for bottleneck metrics. Loops are gated on named
     * nodes so anonymous `for`/`while` keyword tokens don't count. A loop is NOT
     * also counted as a branch (many specs list loops in branching_node_types,
     * but a loop is not a base-case guard for the unguarded-recursion signal). */
    if (ts_node_is_named(node) && cbm_is_loop_node_type(ts_node_type(node))) {
        push_scope(state, SCOPE_LOOP, depth, NULL);
    } else if (spec->branching_node_types && cbm_kind_in_set(node, spec->branching_node_types)) {
        push_scope(state, SCOPE_BRANCH, depth, NULL);
    }
}

void cbm_extract_unified(CBMExtractCtx *ctx) {
    const CBMLangSpec *spec = cbm_lang_spec(ctx->language);
    if (!spec) {
        return;
    }

    TSTreeCursor cursor = ts_tree_cursor_new(ctx->root);
    TSTreeCursor occurrence_cursor = ts_tree_cursor_copy(&cursor);
    WalkState state;
    memset(&state, 0, sizeof(state));
    state.current_cursor = &cursor;
    state.occurrence_cursor = &occurrence_cursor;
    state.arena = ctx->arena;
    state.scopes = state.inline_scopes;
    state.scope_capacity = MAX_SCOPES;
    state.lexical_scopes = state.inline_lexical_scopes;
    state.lexical_scope_capacity = INLINE_LEXICAL_SCOPES;
    state.usage_start_index = ctx->result->usages.count;
    state.root_lexical_scope_id = add_lexical_scope(&state, ctx->root, CBM_LEXICAL_SCOPE_MODULE);
    /* Base walk-state tuple (previously established by the first
     * recompute_state call): module scope, nothing else active. */
    state.enclosing_func_qn = ctx->module_qn;
    state.enclosing_class_qn = NULL;
    state.enclosing_class_node = (TSNode){0};
    state.callee_expr = (TSNode){0};
    state.callee_leaf = (TSNode){0};
    state.inside_import = false;
    state.loop_depth = 0;
    state.branch_depth = 0;

    uint32_t depth = 0;
    uint32_t visited = 0;
#ifdef CBM_ENABLE_TEST_SEAMS
    /* CBM_TEST_WALK_BUDGET_NODES=<n>: spend the budget after n nodes. Production
     * now counts nodes too, so this seam only shortens the budget; it no longer
     * has to stand in for a mechanism of its own. */
    uint32_t budget_nodes = ctx->walk_budget_nodes;
    {
        const char *seam = getenv("CBM_TEST_WALK_BUDGET_NODES");
        if (seam && seam[0]) {
            budget_nodes = (uint32_t)strtoul(seam, NULL, 10);
        }
    }
#else
    const uint32_t budget_nodes = ctx->walk_budget_nodes;
#endif

    for (;;) {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        visited++;
        /* The budget is spent in nodes, so the walk of a given file always ends
         * on the same node — on any machine, under any load. A CPU deadline
         * here made the graph differ between two runs on one machine; see
         * CBM_WALK_MAX_NODES_DEFAULT (cbm.c). */
        if (budget_nodes != 0 && visited > budget_nodes) {
            ctx->walk_budget_exhausted = true;
            break;
        }
        bool trivia = is_unified_trivia_node(node);
        /* Pop on extra nodes too. tree-sitter marks ERROR nodes extra, and an
         * ERROR node can hold the rest of the file. Deferring expiry until the
         * next non-extra node left the previous sibling's scope open across
         * that recovered subtree: a #include's import scope stayed active, and
         * every leaf paid nearest_import_ancestor's root-to-node parent walk.
         * Pop restores the displaced tuple in O(1); the old whole-stack
         * recompute here was quadratic on the deep-nesting torture tests. */
        pop_expired_scopes(&state, depth);
        if (!trivia) {
            CBMInvocationDescriptor invocation = handle_calls(ctx, node, spec, &state);

            state.walk_depth = depth;
            handle_usages(ctx, node, spec, &state);
            handle_throws(ctx, node, spec, &state);
            handle_readwrites(ctx, node, spec, &state);

            push_boundary_scopes(ctx, node, spec, &state, depth, &invocation);
        }

        /* Lexer-terminal trivia has no semantic work and no descendants. Avoid
         * asking the cursor to construct a child iterator for every one of
         * hundreds of thousands of flat comment siblings. Structured extras
         * still descend normally. */
        if ((!trivia || ts_node_child_count(node) > 0) &&
            ts_tree_cursor_goto_first_child(&cursor)) {
            depth++;
            continue;
        }
        if (ts_tree_cursor_goto_next_sibling(&cursor)) {
            continue;
        }
        bool found = false;
        while (ts_tree_cursor_goto_parent(&cursor)) {
            depth--;
            if (ts_tree_cursor_goto_next_sibling(&cursor)) {
                found = true;
                break;
            }
        }
        if (!found) {
            break;
        }
    }

    cbm_finalize_lexical_usages(ctx, &state);
    ctx->walk_nodes_visited = visited;
    ts_tree_cursor_delete(&occurrence_cursor);
    ts_tree_cursor_delete(&cursor);
}
