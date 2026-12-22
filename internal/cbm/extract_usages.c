#include "cbm.h"
#include "helpers.h"
#include "lang_specs.h"
#include "extract_unified.h"
#include "tree_sitter/api.h" // TSNode, ts_node_*
#include "foundation/constants.h"

#include <stdint.h> // uint32_t
#include <stdlib.h> // qsort
#include <string.h>

// Is this an identifier-like node that represents a reference?
static bool is_reference_node(TSNode node, CBMLanguage lang) {
    const char *kind = ts_node_type(node);

    /* A Rust scoped_identifier owns the complete path occurrence. Its nested
     * path/identifier children are grammar structure, not additional value
     * references; keeping them would let a short-name fallback bind a decoy. */
    if (lang == CBM_LANG_RUST &&
        (strcmp(kind, "identifier") == 0 || strcmp(kind, "scoped_identifier") == 0)) {
        TSNode parent = cbm_node_parent(node);
        if (!ts_node_is_null(parent) && strcmp(ts_node_type(parent), "scoped_identifier") == 0) {
            return false;
        }
    }

    // Common identifier types across languages
    if (strcmp(kind, "identifier") == 0 || strcmp(kind, "type_identifier") == 0) {
        return true;
    }

    // Language-specific reference types
    switch (lang) {
    case CBM_LANG_RUST:
        return strcmp(kind, "field_identifier") == 0 || strcmp(kind, "scoped_identifier") == 0;
    case CBM_LANG_C:
    case CBM_LANG_CPP:
        return strcmp(kind, "field_identifier") == 0;
    default:
        return false;
    }
}

static bool node_contains(TSNode outer, TSNode inner) {
    return !ts_node_is_null(outer) && !ts_node_is_null(inner) &&
           ts_node_start_byte(outer) <= ts_node_start_byte(inner) &&
           ts_node_end_byte(outer) >= ts_node_end_byte(inner);
}

static const char *field_name_for_node(TSNode parent, TSNode child) {
    const char *field = NULL;
    TSTreeCursor cursor = ts_tree_cursor_new(parent);
    if (ts_tree_cursor_goto_first_child(&cursor)) {
        do {
            if (ts_node_eq(ts_tree_cursor_current_node(&cursor), child)) {
                field = ts_tree_cursor_current_field_name(&cursor);
                break;
            }
        } while (ts_tree_cursor_goto_next_sibling(&cursor));
    }
    ts_tree_cursor_delete(&cursor);
    return field;
}

/* The unified walk already owns the exact cursor path to the current node.
 * Reset one reusable scratch cursor to that path before each occurrence
 * classifier, then walk its parents without restarting a sibling scan at
 * every level. Legacy extraction callers retain the node-based fallback. */
static TSTreeCursor *reset_occurrence_cursor(WalkState *state, TSNode node) {
    if (!state || !state->current_cursor || !state->occurrence_cursor ||
        !ts_node_eq(ts_tree_cursor_current_node(state->current_cursor), node)) {
        return NULL;
    }
    ts_tree_cursor_reset_to(state->occurrence_cursor, state->current_cursor);
    return state->occurrence_cursor;
}

/* Grammars with few fields let a classifier climb to the root from every identifier,
 * so nesting d levels deep costs d per identifier. A climb that reaches the root
 * undecided settles every node on its way for all nodes below them: a level's answer
 * depends only on the path through it, and a node with any extent lies in one child of
 * its parent. The next climb stops where it meets that path: a node no deeper than the
 * settled one and covering it is the settled one or above it. */
static bool occurrence_climb_settled(const CBMOccurrenceClimb *climb, TSNode current,
                                     uint32_t depth) {
    return climb && depth <= climb->depth && node_contains(current, climb->node);
}

static CBMOccurrenceClimb *occurrence_climb_for(TSNode node, CBMOccurrenceClimb *climb) {
    return ts_node_end_byte(node) > ts_node_start_byte(node) ? climb : NULL;
}

static bool occurrence_parent(TSTreeCursor *cursor, TSNode current, TSNode *parent,
                              const char **field) {
    if (cursor) {
        *field = ts_tree_cursor_current_field_name(cursor);
        if (!ts_tree_cursor_goto_parent(cursor)) {
            *parent = (TSNode){0};
            return false;
        }
        *parent = ts_tree_cursor_current_node(cursor);
        return true;
    }

    *parent = cbm_node_parent(current);
    if (ts_node_is_null(*parent)) {
        *field = NULL;
        return false;
    }
    *field = field_name_for_node(*parent, current);
    return true;
}

static bool is_value_field(const char *field) {
    return field && (strcmp(field, "value") == 0 || strcmp(field, "right") == 0 ||
                     strcmp(field, "initializer") == 0 || strcmp(field, "default_value") == 0 ||
                     strcmp(field, "body") == 0 || strcmp(field, "arguments") == 0 ||
                     strcmp(field, "condition") == 0 || strcmp(field, "consequence") == 0 ||
                     strcmp(field, "alternative") == 0 || strcmp(field, "expression") == 0);
}

static bool kind_in_exact_set(const char *kind, const char *const *set) {
    if (!kind || !set) {
        return false;
    }
    for (const char *const *candidate = set; *candidate; candidate++) {
        if (strcmp(kind, *candidate) == 0) {
            return true;
        }
    }
    return false;
}

static bool field_contains_node(TSNode parent, const char *field, TSNode node) {
    TSNode value = ts_node_child_by_field_name(parent, field, (uint32_t)strlen(field));
    return node_contains(value, node);
}

/* These are exact grammar roles, not name fragments.  Default/value/body
 * fields are barriers, so an initializer nested below one of these containers
 * remains a read. */
static const char *const common_whole_binding_nodes[] = {
    "parameter",          "parameters", "parameter_list", "parameter_declaration",
    "closure_parameters", NULL};

static const char *const field_binding_nodes[] = {"variable_declarator",
                                                  "init_declarator",
                                                  "variable_declaration",
                                                  "property_declaration",
                                                  "field_declaration",
                                                  "let_declaration",
                                                  NULL};

static const char *const binding_fields[] = {"name",       "pattern", "declarator",
                                             "parameters", "left",    NULL};

/* A declaration field whose symbols are reads, not the declared name.
 * A declaration container binds its name/pattern, not the symbols used by its
 * type annotation. The grammars expose that annotation through the exact `type`
 * field; stop before the whole-parameter binding rule can swallow `Config`. The
 * emitted occurrence remains an ordinary USAGE, never a callable reference
 * merely because the target happens to be a type. */
static bool is_non_binding_decl_field(const char *field) {
    return field && strcmp(field, "type") == 0;
}

static bool is_binding_occurrence(TSNode node, const CBMLangSpec *spec, WalkState *state) {
    TSNode current = node;
    TSTreeCursor *cursor = reset_occurrence_cursor(state, node);
    CBMOccurrenceClimb *climb = cursor ? occurrence_climb_for(node, &state->binding_climb) : NULL;
    uint32_t depth = cursor ? state->walk_depth : 0;
    TSNode first_parent = {0};
    while (!ts_node_is_null(current)) {
        TSNode parent;
        const char *field;
        if (occurrence_climb_settled(climb, current, depth)) {
            break;
        }
        if (!occurrence_parent(cursor, current, &parent, &field)) {
            break;
        }
        depth--;
        if (ts_node_is_null(first_parent)) {
            first_parent = parent;
        }
        if (is_value_field(field)) {
            return false;
        }
        if (is_non_binding_decl_field(field)) {
            return false;
        }

        const char *kind = ts_node_type(parent);
        if (kind_in_exact_set(kind, common_whole_binding_nodes)) {
            return true;
        }

        bool variable_container =
            spec->variable_node_types && cbm_kind_in_set(parent, spec->variable_node_types);
        bool declared_container =
            kind_in_exact_set(kind, field_binding_nodes) ||
            (spec->function_node_types && cbm_kind_in_set(parent, spec->function_node_types)) ||
            (spec->class_node_types && cbm_kind_in_set(parent, spec->class_node_types)) ||
            (spec->field_node_types && cbm_kind_in_set(parent, spec->field_node_types)) ||
            variable_container;
        if (declared_container) {
            for (const char *const *binding_field = binding_fields; *binding_field;
                 binding_field++) {
                if (field_contains_node(parent, *binding_field, node)) {
                    return true;
                }
            }
        }
        current = parent;
    }
    if (climb && !ts_node_is_null(first_parent)) {
        *climb = (CBMOccurrenceClimb){first_parent, state->walk_depth - 1};
    }
    return false;
}

static bool assignment_reads_target(TSNode assignment) {
    static const char *const read_write_nodes[] = {
        "compound_assignment_expr", "postfix_unary_expression", "prefix_unary_expression", NULL};
    if (kind_in_exact_set(ts_node_type(assignment), read_write_nodes)) {
        return true;
    }
    static const char *const read_write_operators[] = {"+=",
                                                       "-=",
                                                       "*=",
                                                       "/=",
                                                       "%=",
                                                       "&=",
                                                       "|=",
                                                       "^=",
                                                       "<<=",
                                                       ">>=",
                                                       "?"
                                                       "?=",
                                                       "++",
                                                       "--",
                                                       NULL};
    uint32_t count = ts_node_child_count(assignment);
    for (uint32_t i = 0; i < count; i++) {
        if (kind_in_exact_set(ts_node_type(ts_node_child(assignment, i)), read_write_operators)) {
            return true;
        }
    }
    return false;
}

static bool is_write_occurrence(TSNode node, const CBMLangSpec *spec, WalkState *state) {
    TSNode current = node;
    TSTreeCursor *cursor = reset_occurrence_cursor(state, node);
    CBMOccurrenceClimb *climb = cursor ? occurrence_climb_for(node, &state->write_climb) : NULL;
    uint32_t depth = cursor ? state->walk_depth : 0;
    TSNode first_parent = {0};
    while (!ts_node_is_null(current)) {
        TSNode parent;
        const char *field;
        if (occurrence_climb_settled(climb, current, depth)) {
            break;
        }
        if (!occurrence_parent(cursor, current, &parent, &field)) {
            break;
        }
        depth--;
        if (ts_node_is_null(first_parent)) {
            first_parent = parent;
        }
        if (is_value_field(field)) {
            return false;
        }
        if (spec->assignment_node_types && cbm_kind_in_set(parent, spec->assignment_node_types)) {
            if (assignment_reads_target(parent)) {
                return false;
            }
            return field_contains_node(parent, "left", node);
        }
        current = parent;
    }
    if (climb && !ts_node_is_null(first_parent)) {
        *climb = (CBMOccurrenceClimb){first_parent, state->walk_depth - 1};
    }
    return false;
}

static bool is_argument_container_kind(const char *kind) {
    return kind && (strcmp(kind, "arguments") == 0 || strcmp(kind, "argument_list") == 0);
}

static bool is_direct_argument_value(TSNode node) {
    TSNode parent = cbm_node_parent(node);
    if (ts_node_is_null(parent)) {
        return false;
    }
    TSNode direct_arguments = ts_node_child_by_field_name(parent, TS_FIELD("arguments"));
    if (!ts_node_is_null(direct_arguments) && ts_node_eq(direct_arguments, node)) {
        return true;
    }
    if (is_argument_container_kind(ts_node_type(parent))) {
        return true;
    }
    if (strcmp(ts_node_type(parent), "argument") != 0) {
        return false;
    }
    TSNode grandparent = cbm_node_parent(parent);
    return !ts_node_is_null(grandparent) && is_argument_container_kind(ts_node_type(grandparent));
}

/* The body of the walk above, entered one level in: for a caller that has
 * ALREADY stepped the cursor onto `parent` and knows which `field` of it the
 * node below occupies. A caller that climbed to find its site has that pair in
 * hand, and re-deriving it would mean either stepping the cursor twice or
 * paying ts_node_parent for what the cursor just told us. */
static bool is_direct_argument_value_from(TSNode parent, const char *field, TSTreeCursor *cursor) {
    const char *parent_kind = ts_node_type(parent);
    if (field && strcmp(field, "arguments") == 0)
        return true;
    if (is_argument_container_kind(parent_kind))
        return true;
    if (strcmp(parent_kind, "argument") != 0) {
        return false;
    }
    TSNode grandparent;
    const char *argument_field;
    return occurrence_parent(cursor, parent, &grandparent, &argument_field) &&
           is_argument_container_kind(ts_node_type(grandparent));
}

/* Cursor-backed counterpart for the unified walker. `cursor` must currently
 * point at `node`; it is consumed while walking toward the argument owner. */
static bool is_direct_argument_value_cursor(TSNode node, TSTreeCursor *cursor) {
    TSNode parent;
    const char *field;
    if (!occurrence_parent(cursor, node, &parent, &field))
        return false;
    return is_direct_argument_value_from(parent, field, cursor);
}

static bool is_direct_argument_value_walk(TSNode node, WalkState *state) {
    TSTreeCursor *cursor = reset_occurrence_cursor(state, node);
    return cursor ? is_direct_argument_value_cursor(node, cursor) : is_direct_argument_value(node);
}

static bool language_may_stamp_exact_callable_value_candidate(CBMLanguage language) {
    switch (language) {
    case CBM_LANG_C:
    case CBM_LANG_CPP:
    case CBM_LANG_RUST:
    case CBM_LANG_CSHARP:
        return true;
    default:
        return false;
    }
}

/* A direct identifier passed as an argument is a narrow syntactic candidate
 * only. The language LSP must still prove one target at this exact occurrence
 * before the graph upgrades USAGE to CALL_REFERENCE; unresolved, reassigned, and
 * composite expressions stay USAGE.
 *
 * The climb steps on the walk cursor: ts_node_parent descends from the ROOT, so
 * on the generated .NET JIT tests — single expressions megabytes deep — it was
 * ~85% of the whole unified walk. */
static TSNode csharp_callable_value_site(TSNode node, TSNode parent, const char *parent_field,
                                         TSTreeCursor *cursor) {
    const char *kind = ts_node_type(node);
    if (strcmp(kind, "identifier") != 0) {
        return (TSNode){0};
    }

    /* The caller has already resolved node's parent (and the field it occupies)
     * with the cursor, so the climb starts from that pair instead of asking for
     * it again. Invariant below: `parent`/`field` always describe `site`. */
    TSNode site = node;
    const char *field = parent_field;
    if (!ts_node_is_null(parent) && strcmp(ts_node_type(parent), "generic_name") == 0) {
        TSNode name = ts_node_child_by_field_name(parent, TS_FIELD("name"));
        if (ts_node_is_null(name) && ts_node_named_child_count(parent) > 0) {
            name = ts_node_named_child(parent, 0);
        }
        if (ts_node_is_null(name) || !ts_node_eq(name, node)) {
            return (TSNode){0};
        }
        site = parent;
        if (!occurrence_parent(cursor, site, &parent, &field)) {
            return (TSNode){0};
        }
    }

    if (!ts_node_is_null(parent) && strcmp(ts_node_type(parent), "member_access_expression") == 0) {
        TSNode member = ts_node_child_by_field_name(parent, TS_FIELD("name"));
        if (ts_node_is_null(member) || !ts_node_eq(member, site)) {
            return (TSNode){0};
        }
        site = parent;
        if (!occurrence_parent(cursor, site, &parent, &field)) {
            return (TSNode){0};
        }
    }

    while (!ts_node_is_null(parent) &&
           strcmp(ts_node_type(parent), "parenthesized_expression") == 0) {
        TSNode inner = ts_node_child_by_field_name(parent, TS_FIELD("expression"));
        if (ts_node_is_null(inner) && ts_node_named_child_count(parent) == 1) {
            inner = ts_node_named_child(parent, 0);
        }
        if (ts_node_is_null(inner) || !ts_node_eq(inner, site)) {
            return (TSNode){0};
        }
        site = parent;
        if (!occurrence_parent(cursor, site, &parent, &field)) {
            return (TSNode){0};
        }
    }

    /* The wrapper chain proves admission, but the semantic row is keyed to the
     * terminal method-name identifier. Keep the raw carrier on that leaf. */
    if (ts_node_is_null(parent)) {
        return (TSNode){0};
    }
    return is_direct_argument_value_from(parent, field, cursor) ? node : (TSNode){0};
}

/* Climb out of the parentheses wrapping a direct argument and return the
 * outermost wrapper, or null when the node is not a parenthesised direct
 * argument. */
static TSNode paren_wrapped_direct_argument_site(TSNode node, TSNode parent, TSTreeCursor *cursor,
                                                 WalkState *state) {
    /* The caller already resolved `parent`; checking its kind first keeps the
     * common case (an identifier that is not parenthesised at all) free of any
     * extra parent resolution. Walking up with ts_node_parent here instead
     * costs one slow fallback per identifier in the file, which the linearity
     * guard in test_extraction.c rightly rejects. */
    if (ts_node_is_null(parent) || strcmp(ts_node_type(parent), "parenthesized_expression") != 0) {
        return (TSNode){0};
    }
    TSNode site = node;
    TSNode wrapper = parent;
    for (int depth = 0; depth < 64; depth++) {
        TSNode inner = ts_node_child_by_field_name(wrapper, TS_FIELD("expression"));
        if (ts_node_is_null(inner) && ts_node_named_child_count(wrapper) == 1) {
            inner = ts_node_named_child(wrapper, 0);
        }
        if (ts_node_is_null(inner) || !ts_node_eq(inner, site)) {
            return (TSNode){0};
        }
        site = wrapper;
        TSNode next = {0};
        const char *field = NULL;
        if (cursor) {
            if (!occurrence_parent(cursor, site, &next, &field)) {
                next = (TSNode){0};
            }
        } else {
            next = cbm_node_parent(site);
        }
        if (ts_node_is_null(next) || strcmp(ts_node_type(next), "parenthesized_expression") != 0) {
            break;
        }
        wrapper = next;
    }
    return is_direct_argument_value_walk(site, state) ? site : (TSNode){0};
}

static TSNode call_reference_candidate_site(CBMExtractCtx *ctx, TSNode node, const char *name,
                                            WalkState *state) {
    if (!ctx || !name || !language_may_stamp_exact_callable_value_candidate(ctx->language)) {
        return (TSNode){0};
    }
    const char *kind = ts_node_type(node);
    TSTreeCursor *cursor = reset_occurrence_cursor(state, node);
    TSNode parent = {0};
    const char *parent_field = NULL;
    /* Resolve the parent AND the field node occupies in it, on both paths. The
     * C# site walk below carries that field into the argument test, and
     * ts_node_parent on its own would leave it NULL there — silently losing the
     * "this node IS the arguments" case whenever no cursor is available. */
    (void)occurrence_parent(cursor, node, &parent, &parent_field);
    if (ctx->language == CBM_LANG_RUST && strcmp(kind, "scoped_identifier") == 0) {
        return is_direct_argument_value_walk(node, state) ? node : (TSNode){0};
    }
    if (ctx->language == CBM_LANG_CSHARP) {
        return csharp_callable_value_site(node, parent, parent_field, cursor);
    }
    if (strcmp(kind, "identifier") != 0) {
        return (TSNode){0};
    }
    if (is_direct_argument_value_walk(node, state)) {
        return node;
    }
    /* `f((handler))` passes handler just as directly as `f(handler)`. The
     * semantic row is recorded on the outermost parenthesised wrapper, so climb
     * to that same wrapper here. */
    return paren_wrapped_direct_argument_site(node, parent, cursor, state);
}

static void stamp_usage_site(CBMExtractCtx *ctx, CBMUsage *usage, TSNode node, const char *name,
                             WalkState *state) {
    TSNode candidate_site = call_reference_candidate_site(ctx, node, name, state);
    TSNode site = ts_node_is_null(candidate_site) ? node : candidate_site;
    usage->site_start_byte = ts_node_start_byte(site);
    usage->site_end_byte = ts_node_end_byte(site);
    usage->may_be_call_reference = !ts_node_is_null(candidate_site);
}

static const CBMLexicalScope *usage_lexical_scope(const WalkState *state, uint32_t id) {
    return state && id > 0 && id <= (uint32_t)state->lexical_scope_count
               ? &state->lexical_scopes[id - 1U]
               : NULL;
}

static uint32_t active_lexical_scope_id(const WalkState *state) {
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

/* The nearest function scope from `start_id` up; a block scope too when
 * `want_block`. */
static uint32_t lexical_ancestor_of_kind(const WalkState *state, uint32_t start_id,
                                         bool want_block) {
    uint32_t id = start_id;
    int remaining = state ? state->lexical_scope_count : 0;
    while (id != 0 && remaining-- > 0) {
        const CBMLexicalScope *scope = usage_lexical_scope(state, id);
        if (!scope) {
            return 0;
        }
        if (scope->kind == CBM_LEXICAL_SCOPE_FUNCTION ||
            (want_block && scope->kind == CBM_LEXICAL_SCOPE_BLOCK)) {
            return id;
        }
        id = scope->parent_id;
    }
    return 0;
}

static bool ensure_lexical_binding_capacity(WalkState *state) {
    if (!state->lexical_bindings) {
        state->lexical_bindings = state->inline_lexical_bindings;
        state->lexical_binding_capacity = INLINE_LEXICAL_BINDINGS;
        memset(state->inline_lexical_bindings, 0, sizeof(state->inline_lexical_bindings));
    }
    if (state->lexical_binding_count < state->lexical_binding_capacity) {
        return true;
    }
    if (state->lexical_binding_capacity > INT32_MAX / PAIR_LEN) {
        state->lexical_binding_tracking_failed = true;
        return false;
    }
    int new_capacity = state->lexical_binding_capacity * PAIR_LEN;
    CBMLexicalBinding *grown =
        (CBMLexicalBinding *)cbm_arena_alloc(state->arena, (size_t)new_capacity * sizeof(*grown));
    if (!grown) {
        state->lexical_binding_tracking_failed = true;
        return false;
    }
    memcpy(grown, state->lexical_bindings, (size_t)state->lexical_binding_count * sizeof(*grown));
    state->lexical_bindings = grown;
    state->lexical_binding_capacity = new_capacity;
    return true;
}

static TSNode declared_function_name_owner(TSNode node, const CBMLangSpec *spec) {
    for (TSNode parent = cbm_node_parent(node); !ts_node_is_null(parent);
         parent = cbm_node_parent(parent)) {
        if (spec->function_node_types && cbm_kind_in_set(parent, spec->function_node_types)) {
            return field_contains_node(parent, "name", node) ? parent : (TSNode){0};
        }
    }
    return (TSNode){0};
}

static bool binding_is_parameter(TSNode node, const CBMLangSpec *spec) {
    for (TSNode parent = cbm_node_parent(node); !ts_node_is_null(parent);
         parent = cbm_node_parent(parent)) {
        if (kind_in_exact_set(ts_node_type(parent), common_whole_binding_nodes)) {
            return true;
        }
        if (spec->function_node_types && cbm_kind_in_set(parent, spec->function_node_types)) {
            return field_contains_node(parent, "parameters", node);
        }
    }
    return false;
}

static bool import_kind_matches(TSNode node, const CBMLangSpec *spec) {
    return (spec->import_node_types && cbm_kind_in_set(node, spec->import_node_types)) ||
           (spec->import_from_types && cbm_kind_in_set(node, spec->import_from_types));
}

static TSNode nearest_import_ancestor(TSNode node, const CBMLangSpec *spec) {
    for (TSNode parent = cbm_node_parent(node); !ts_node_is_null(parent);
         parent = cbm_node_parent(parent)) {
        if (import_kind_matches(parent, spec)) {
            return parent;
        }
    }
    return (TSNode){0};
}

static bool import_alias_contains(TSNode node, TSNode boundary) {
    for (TSNode parent = cbm_node_parent(node);
         !ts_node_is_null(parent) && !ts_node_eq(parent, boundary);
         parent = cbm_node_parent(parent)) {
        if (field_contains_node(parent, "alias", node)) {
            return true;
        }
    }
    return false;
}

static bool rust_use_list_has_direct_self(TSNode list) {
    uint32_t count = ts_node_named_child_count(list);
    for (uint32_t i = 0; i < count; i++) {
        if (strcmp(ts_node_type(ts_node_named_child(list, i)), "self") == 0) {
            return true;
        }
    }
    return false;
}

/* Import subtrees are excluded from ordinary usage emission, but their local
 * names still participate in lexical lookup. Keep this classifier narrow: it
 * identifies only the binding side, never a module path or imported source
 * name. */
static bool is_import_binding_occurrence(CBMExtractCtx *ctx, TSNode node, const CBMLangSpec *spec) {
    TSNode boundary = nearest_import_ancestor(node, spec);
    if (ts_node_is_null(boundary)) {
        return false;
    }
    /* Rust's extern-crate alias is a direct field of the import boundary,
     * unlike the nested use_as_clause. */
    if (field_contains_node(boundary, "alias", node)) {
        return true;
    }
    if (import_alias_contains(node, boundary)) {
        return true;
    }

    switch (ctx->language) {
    case CBM_LANG_RUST: {
        TSNode boundary_alias = ts_node_child_by_field_name(boundary, TS_FIELD("alias"));
        if (!ts_node_is_null(boundary_alias) && field_contains_node(boundary, "name", node)) {
            /* `extern crate source as local` binds only local. */
            return false;
        }
        bool terminal = false;
        for (TSNode parent = cbm_node_parent(node);
             !ts_node_is_null(parent) && !ts_node_eq(parent, boundary);
             parent = cbm_node_parent(parent)) {
            if (field_contains_node(parent, "path", node)) {
                /* `use foo::{self}` imports the module itself under the final
                 * segment of the prefix (`foo`). An aliased `self as x` is a
                 * use_as_clause child rather than a direct self entry and is
                 * already handled by the alias rule above. */
                if (strcmp(ts_node_type(parent), "scoped_use_list") == 0 &&
                    strcmp(ts_node_type(node), "identifier") == 0) {
                    TSNode path = ts_node_child_by_field_name(parent, TS_FIELD("path"));
                    TSNode list = ts_node_child_by_field_name(parent, TS_FIELD("list"));
                    bool terminal_path = terminal || ts_node_eq(path, node);
                    if (terminal_path && !ts_node_is_null(list) &&
                        rust_use_list_has_direct_self(list)) {
                        return true;
                    }
                }
                return false;
            }
            if (field_contains_node(parent, "name", node)) {
                terminal = true;
            }
        }
        return terminal || strcmp(ts_node_type(node), "identifier") == 0;
    }
    default:
        return false;
    }
}

static uint32_t lexical_import_scope(const WalkState *state, uint32_t start_id) {
    uint32_t id = start_id;
    int remaining = state ? state->lexical_scope_count : 0;
    while (id != 0 && remaining-- > 0) {
        const CBMLexicalScope *scope = usage_lexical_scope(state, id);
        if (!scope) {
            return 0;
        }
        if (scope->kind == CBM_LEXICAL_SCOPE_MODULE || scope->kind == CBM_LEXICAL_SCOPE_FUNCTION ||
            scope->kind == CBM_LEXICAL_SCOPE_BLOCK) {
            return id;
        }
        id = scope->parent_id;
    }
    return 0;
}

/* One deferred binding of `name` in `scope_id`, active from `active_start` to
 * the scope's finalized end. */
static void append_lexical_binding(WalkState *state, uint32_t scope_id, uint32_t active_start,
                                   const char *name) {
    if (!usage_lexical_scope(state, scope_id) || !ensure_lexical_binding_capacity(state)) {
        return;
    }
    CBMLexicalBinding *binding = &state->lexical_bindings[state->lexical_binding_count++];
    binding->scope_id = scope_id;
    binding->active_start = active_start;
    binding->name = name;
}

static void record_lexical_binding(CBMExtractCtx *ctx, WalkState *state, TSNode node,
                                   const CBMLangSpec *spec, const char *name, bool import_binding) {
    if (!ctx || !state || !name || !name[0] || state->lexical_binding_tracking_failed) {
        return;
    }
    uint32_t current_id = active_lexical_scope_id(state);
    uint32_t scope_id = 0;
    bool whole_scope = false;

    if (!ts_node_is_null(declared_function_name_owner(node, spec))) {
        uint32_t function_id = lexical_ancestor_of_kind(state, current_id, false);
        const CBMLexicalScope *function_scope = usage_lexical_scope(state, function_id);
        uint32_t parent_id = function_scope ? function_scope->parent_id : 0;

        scope_id = lexical_ancestor_of_kind(state, parent_id, true);
        /* Top-level/class callable declarations are themselves semantic
         * targets, not local-value blockers. Nested declarations still bind
         * their enclosing executable scope and must block raw-name fallback. */
        if (scope_id == 0) {
            return;
        }
        whole_scope = true;
    } else if (binding_is_parameter(node, spec)) {
        scope_id = lexical_ancestor_of_kind(state, current_id, false);
        whole_scope = true;
    } else if (ctx->language == CBM_LANG_RUST && import_binding) {
        scope_id = lexical_import_scope(state, current_id);
        if (scope_id == 0) {
            scope_id = state->root_lexical_scope_id;
        }
        /* A Rust use/extern-crate declaration is an item whose name is in
         * scope for the complete containing block or module, independent of
         * textual declaration order. */
        whole_scope = true;
    } else {
        scope_id = lexical_ancestor_of_kind(state, current_id, true);
        if (scope_id == 0) {
            scope_id = state->root_lexical_scope_id;
        }
    }
    const CBMLexicalScope *scope = usage_lexical_scope(state, scope_id);
    if (!scope) {
        return;
    }
    append_lexical_binding(state, scope_id,
                           whole_scope ? scope->start_byte : ts_node_end_byte(node), name);
}

static int compare_lexical_bindings(const void *left_ptr, const void *right_ptr) {
    const CBMLexicalBinding *left = (const CBMLexicalBinding *)left_ptr;
    const CBMLexicalBinding *right = (const CBMLexicalBinding *)right_ptr;
    if (left->scope_id != right->scope_id) {
        return left->scope_id < right->scope_id ? -1 : 1;
    }
    int name_order = strcmp(left->name, right->name);
    if (name_order != 0) {
        return name_order;
    }
    if (left->active_start != right->active_start) {
        return left->active_start < right->active_start ? -1 : 1;
    }
    return 0;
}

static int compare_binding_key(const CBMLexicalBinding *binding, uint32_t scope_id,
                               const char *name) {
    if (binding->scope_id != scope_id) {
        return binding->scope_id < scope_id ? -1 : 1;
    }
    return strcmp(binding->name, name);
}

static int lexical_binding_lower_bound(const WalkState *state, uint32_t scope_id,
                                       const char *name) {
    int low = 0;
    int high = state->lexical_binding_count;
    while (low < high) {
        int middle = low + (high - low) / PAIR_LEN;
        if (compare_binding_key(&state->lexical_bindings[middle], scope_id, name) < 0) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return low;
}

static bool lexical_binding_active_at(const WalkState *state, uint32_t scope_id, const char *name,
                                      uint32_t position) {
    const CBMLexicalScope *scope = usage_lexical_scope(state, scope_id);
    if (!scope) {
        return false;
    }
    int index = lexical_binding_lower_bound(state, scope_id, name);
    while (index < state->lexical_binding_count) {
        const CBMLexicalBinding *binding = &state->lexical_bindings[index++];
        if (binding->scope_id != scope_id || strcmp(binding->name, name) != 0) {
            break;
        }
        if (binding->active_start <= position && position < scope->end_byte) {
            return true;
        }
    }
    return false;
}

/* The scope whose binding of `name` hides an occurrence at `position` in the
 * lexical scope `scope_id`. */
static const CBMLexicalScope *lexical_binding_scope_at(const WalkState *state, uint32_t scope_id,
                                                       const char *name, uint32_t position) {
    int remaining = state ? state->lexical_scope_count : 0;
    while (scope_id != 0 && remaining-- > 0) {
        const CBMLexicalScope *scope = usage_lexical_scope(state, scope_id);
        if (!scope) {
            return NULL;
        }
        if (lexical_binding_active_at(state, scope_id, name, position)) {
            return scope;
        }
        scope_id = scope->parent_id;
    }
    return NULL;
}

void cbm_finalize_lexical_usages(CBMExtractCtx *ctx, WalkState *state) {
    if (!ctx || !state) {
        return;
    }
    if (state->lexical_binding_count > 1) {
        qsort(state->lexical_bindings, (size_t)state->lexical_binding_count,
              sizeof(*state->lexical_bindings), compare_lexical_bindings);
    }
    for (int i = state->usage_start_index; i < ctx->result->usages.count; i++) {
        CBMUsage *usage = &ctx->result->usages.items[i];
        if (!usage->ref_name || !usage->ref_name[0]) {
            continue;
        }
        const CBMLexicalScope *binding_scope = lexical_binding_scope_at(
            state, usage->lexical_scope_id, usage->ref_name, usage->site_start_byte);
        if (!binding_scope) {
            continue;
        }
        usage->semantic_reference_blocked = true;
        usage->semantic_reference_local_shadow = binding_scope->kind != CBM_LEXICAL_SCOPE_MODULE;
    }

    /* Allocation failure must never widen textual fallback. Exact semantic
     * occurrence proof still runs first, but every unproven value fails closed
     * until the next clean extraction. */
    if (state->lexical_binding_tracking_failed) {
        for (int i = state->usage_start_index; i < ctx->result->usages.count; i++) {
            CBMUsage *usage = &ctx->result->usages.items[i];
            usage->semantic_reference_blocked = true;
            const CBMLexicalScope *scope = usage_lexical_scope(state, usage->lexical_scope_id);
            usage->semantic_reference_local_shadow =
                scope && scope->kind != CBM_LEXICAL_SCOPE_MODULE;
        }
    }
}

// --- Unified handler: called once per node by the cursor walk ---
// Uses WalkState flags instead of parent-chain walks for O(1) context checks.

void handle_usages(CBMExtractCtx *ctx, TSNode node, const CBMLangSpec *spec, WalkState *state) {
    bool reference_node = is_reference_node(node, ctx->language);
    bool possible_binding_leaf =
        ts_node_is_named(node) && ts_node_named_child_count(node) == 0 && state->inside_import;
    if (!reference_node && !possible_binding_leaf) {
        return;
    }

    // An invocation relationship replaces only the exact AST occurrence it
    // consumes. Receivers, qualifiers, computed keys, arguments, and nested
    // bodies remain ordinary value references.
    if ((!ts_node_is_null(state->callee_expr) && ts_node_eq(node, state->callee_expr)) ||
        (!ts_node_is_null(state->callee_leaf) && ts_node_eq(node, state->callee_leaf))) {
        return;
    }
    // Imports do not emit ordinary usages, but their binding occurrence must
    // be recorded before the subtree is skipped.
    if (state->inside_import) {
        if (is_import_binding_occurrence(ctx, node, spec)) {
            char *binding_name = cbm_node_text(ctx->arena, node, ctx->source);
            if (binding_name && binding_name[0] && !cbm_is_keyword(binding_name, ctx->language)) {
                record_lexical_binding(ctx, state, node, spec, binding_name, true);
            }
        }
        return;
    }
    if (is_binding_occurrence(node, spec, state)) {
        char *binding_name = cbm_node_text(ctx->arena, node, ctx->source);
        if (binding_name && binding_name[0] && !cbm_is_keyword(binding_name, ctx->language)) {
            record_lexical_binding(ctx, state, node, spec, binding_name, false);
        }
        return;
    }
    if (!reference_node) {
        return;
    }
    if (is_write_occurrence(node, spec, state)) {
        return;
    }

    char *name = cbm_node_text(ctx->arena, node, ctx->source);
    if (name && name[0] && !cbm_is_keyword(name, ctx->language)) {
        CBMUsage usage = {0};
        usage.ref_name = name;
        usage.enclosing_func_qn = state->enclosing_func_qn;
        usage.lexical_scope_id = active_lexical_scope_id(state);
        /* The member half of a selector is its own reference node
         * (field_identifier); record that shape — the name alone cannot carry
         * it (#1962). */
        usage.is_member_access = strcmp(ts_node_type(node), "field_identifier") == 0;
        stamp_usage_site(ctx, &usage, node, name, state);
        cbm_usages_push(&ctx->result->usages, ctx->arena, usage);
    }
}
