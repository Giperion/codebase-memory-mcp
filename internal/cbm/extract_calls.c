#include "cbm.h"
#include "arena.h" // CBMArena, cbm_arena_sprintf
#include "helpers.h"
#include "lang_specs.h"
#include "extract_unified.h"
#include "foundation/constants.h"
#include "extract_node_stack.h"
#include "tree_sitter/api.h" // TSNode, ts_node_*
#include <stdint.h>          // uint32_t
#include <string.h>
#include <ctype.h>
#include "resolve_stats.h"

/* Check if a node type is a string literal */
static int is_string_like(const char *kind) {
    return strcmp(kind, "string_literal") == 0 || strcmp(kind, "raw_string_literal") == 0 ||
           strcmp(kind, "string_content") == 0;
}

/* Strip surrounding quotes from a string, return arena-allocated copy */
static const char *strip_quotes(CBMArena *a, const char *text) {
    if (!text || !text[0]) {
        return NULL;
    }
    int len = (int)strlen(text);
    if (len >= CBM_QUOTE_PAIR && (text[0] == '"' || text[0] == '\'')) {
        return cbm_arena_strndup(a, text + CBM_QUOTE_OFFSET, (size_t)(len - CBM_QUOTE_PAIR));
    }
    return text;
}

// Strip a trailing generic argument list ("<...>" / "[...]") from a type name,
// returning the bare type identifier. Mutates an arena-owned copy in place.
static char *strip_generic_args(char *t) {
    if (!t) {
        return NULL;
    }
    char *angle = strchr(t, '<');
    if (angle) {
        *angle = '\0';
    }
    char *brack = strchr(t, '[');
    if (brack) {
        *brack = '\0';
    }
    return t;
}

// Pull the constructed type name out of a constructor/instantiation node:
//   new_expression               (C++) -> `type` field or first type child
//   object_creation_expression   (C#)  -> `type` field or first type child
// Returns the bare type name (generic args stripped) or NULL if not a
// constructor node / no type found. Constructor calls resolve to the class's
// constructor (or the class node) downstream, producing a CALLS edge.
static char *extract_constructor_callee(CBMArena *a, TSNode node, const char *source,
                                        const char *nk) {
    if (strcmp(nk, "new_expression") != 0 && strcmp(nk, "object_creation_expression") != 0) {
        return NULL;
    }

    // Preferred: explicit fields used by the various grammars.
    static const char *type_fields[] = {"type", "name", NULL};
    for (const char **f = type_fields; *f; f++) {
        TSNode tn = ts_node_child_by_field_name(node, *f, (uint32_t)strlen(*f));
        if (!ts_node_is_null(tn)) {
            const char *tk = ts_node_type(tn);
            // For a generic_type wrapper, descend to the bare name child.
            if (strcmp(tk, "generic_type") == 0 && ts_node_named_child_count(tn) > 0) {
                tn = ts_node_named_child(tn, 0);
            }
            char *t = strip_generic_args(cbm_node_text(a, tn, source));
            if (t && t[0]) {
                return t;
            }
        }
    }

    // Fallback: first type-like named child (covers grammars that don't expose
    // a field).
    uint32_t nc = ts_node_named_child_count(node);
    for (uint32_t i = 0; i < nc; i++) {
        TSNode child = ts_node_named_child(node, i);
        const char *ck = ts_node_type(child);
        if (strcmp(ck, "type_identifier") == 0 || strcmp(ck, "identifier") == 0 ||
            strcmp(ck, "qualified_name") == 0 || strcmp(ck, "scoped_type_identifier") == 0 ||
            strcmp(ck, "qualified_identifier") == 0 || strcmp(ck, "type") == 0 ||
            strcmp(ck, "generic_type") == 0) {
            // Descend through a generic_type wrapper to the bare name.
            if (strcmp(ck, "generic_type") == 0 && ts_node_named_child_count(child) > 0) {
                child = ts_node_named_child(child, 0);
            }
            char *t = strip_generic_args(cbm_node_text(a, child, source));
            if (t && t[0]) {
                return t;
            }
        }
    }
    return NULL;
}

// Try common field-based callee resolution (function, name, method fields).
static TSNode unwrap_await_callee(TSNode node) {
    if (ts_node_is_null(node) || strcmp(ts_node_type(node), "await_expression") != 0 ||
        ts_node_named_child_count(node) == 0) {
        return node;
    }
    return ts_node_named_child(node, 0);
}

static char *extract_callee_from_fields(CBMArena *a, TSNode node, const char *source,
                                        CBMLanguage lang) {
    // Try "function" field
    TSNode func_node = ts_node_child_by_field_name(node, TS_FIELD("function"));
    func_node = unwrap_await_callee(func_node);
    if (!ts_node_is_null(func_node)) {
        const char *fk = ts_node_type(func_node);
        /* Rust turbofish calls wrap the ordinary callee in a
         * `generic_function` node. Normalize that wrapper before applying the
         * common callee-kind checks so `f::<T>()`, `path::f::<N>()`, and
         * `receiver.method::<T>()` retain the same callee text as plain calls. */
        if (lang == CBM_LANG_RUST && strcmp(fk, "generic_function") == 0) {
            TSNode inner = ts_node_child_by_field_name(func_node, TS_FIELD("function"));
            if (!ts_node_is_null(inner)) {
                func_node = inner;
                fk = ts_node_type(func_node);
            }
        }
        TSNode member = strcmp(fk, "field_expression") == 0
                            ? ts_node_child_by_field_name(func_node, TS_FIELD("field"))
                            : (TSNode){0};
        if (!ts_node_is_null(member) && strcmp(ts_node_type(member), "template_method") == 0) {
            TSNode mname = ts_node_child_by_field_name(member, TS_FIELD("name"));
            if (!ts_node_is_null(mname)) {
                uint32_t start = ts_node_start_byte(func_node);
                return cbm_arena_strndup(a, source + start, ts_node_end_byte(mname) - start);
            }
        }
        if (strcmp(fk, "identifier") == 0 || strcmp(fk, "attribute") == 0 ||
            strcmp(fk, "field_expression") == 0 || strcmp(fk, "member_access_expression") == 0 ||
            strcmp(fk, "scoped_identifier") == 0 || strcmp(fk, "qualified_identifier") == 0) {
            return cbm_node_text(a, func_node, source);
        }
        // C++ explicit template call f<T>(args): the `function` field is a
        // template_function whose `name` child is the bare callee (identifier
        // "identity" or qualified_identifier "ns::f"). Without this the whole
        // "identity<int>" text would never be produced as a textual callee, so
        // no CALLS edge — and the LSP's lsp_template resolution has nothing to
        // attach to. Return the name child so the join recovers the bare method.
        if (strcmp(fk, "template_function") == 0) {
            TSNode tname = ts_node_child_by_field_name(func_node, TS_FIELD("name"));
            if (!ts_node_is_null(tname)) {
                return cbm_node_text(a, tname, source);
            }
        }
    }

    // Try "name" field
    TSNode name_node = ts_node_child_by_field_name(node, TS_FIELD("name"));
    if (!ts_node_is_null(name_node)) {
        return cbm_node_text(a, name_node, source);
    }

    return NULL;
}

static char *extract_callee_name(CBMArena *a, TSNode node, const char *source, CBMLanguage lang) {
    // Constructor / instantiation nodes (new T(), object_creation):
    // resolve to the constructed type so a CALLS edge links to the class/constructor.
    char *ctor = extract_constructor_callee(a, node, source, ts_node_type(node));
    if (ctor) {
        return ctor;
    }

    // Try common field-based resolution first
    char *name = extract_callee_from_fields(a, node, source, lang);
    if (name) {
        return name;
    }

    // Generic fallback: first identifier child
    if (ts_node_child_count(node) > 0) {
        TSNode first = ts_node_child(node, 0);
        if (strcmp(ts_node_type(first), "identifier") == 0) {
            return cbm_node_text(a, first, source);
        }
    }

    return NULL;
}

// --- Unified handler: called once per node by the cursor walk ---

/* Extract all arguments from a call expression into call->args[]. */
static void extract_call_args(CBMExtractCtx *ctx, TSNode args, CBMCall *call) {
    uint32_t argc = ts_node_named_child_count(args);
    int positional_idx = 0;
    for (uint32_t ai = 0; ai < argc && call->arg_count < CBM_MAX_CALL_ARGS; ai++) {
        TSNode arg_node = ts_node_named_child(args, ai);
        const char *ak = ts_node_type(arg_node);
        /* tree-sitter lists a comment inside the argument list as a named
         * child (Rust block_comment/line_comment, C-family comment). It is
         * not an argument. */
        if (strcmp(ak, "comment") == 0 || strcmp(ak, "line_comment") == 0 ||
            strcmp(ak, "block_comment") == 0) {
            continue;
        }
        if (!call->args) {
            call->args = cbm_arena_calloc(ctx->arena, CBM_MAX_CALL_ARGS * sizeof(CBMCallArg));
            if (!call->args) {
                return;
            }
        }
        CBMCallArg *ca = &call->args[call->arg_count];
        memset(ca, 0, sizeof(*ca));

        if (strcmp(ak, "spread_element") == 0) {
            positional_idx++;
        } else {
            ca->expr = cbm_node_text(ctx->arena, arg_node, ctx->source);
            ca->index = positional_idx++;
            if (is_string_like(ak) && ca->expr) {
                ca->value = strip_quotes(ctx->arena, ca->expr);
            }
            call->arg_count++;
        }
    }
}

static void push_cpp_semantic_call_candidate(CBMExtractCtx *ctx, TSNode node,
                                             const char *callee_name,
                                             const char *enclosing_func_qn) {
    if (!callee_name || !callee_name[0] || !enclosing_func_qn) {
        return;
    }
    CBMCall call = {0};
    call.callee_name = callee_name;
    call.enclosing_func_qn = enclosing_func_qn;
    call.start_line = (int)ts_node_start_point(node).row + TS_LINE_OFFSET;
    call.site_start_byte = ts_node_start_byte(node);
    call.site_end_byte = ts_node_end_byte(node);
    call.requires_lsp_resolution = true;
    cbm_calls_push(&ctx->result->calls, ctx->arena, call);
}

static const char *cpp_operator_token(CBMExtractCtx *ctx, TSNode node) {
    for (uint32_t i = 0; i < ts_node_child_count(node); i++) {
        TSNode child = ts_node_child(node, i);
        if (!ts_node_is_named(child)) {
            const char *token = cbm_node_text(ctx->arena, child, ctx->source);
            if (token && token[0]) {
                return token;
            }
        }
    }
    return NULL;
}

static bool cpp_is_compound_assignment_token(const char *token) {
    return token &&
           (strcmp(token, "+=") == 0 || strcmp(token, "-=") == 0 || strcmp(token, "*=") == 0 ||
            strcmp(token, "/=") == 0 || strcmp(token, "%=") == 0 || strcmp(token, "<<=") == 0 ||
            strcmp(token, ">>=") == 0 || strcmp(token, "&=") == 0 || strcmp(token, "|=") == 0 ||
            strcmp(token, "^=") == 0);
}

// C++ operators represented by expression nodes are real invocations only when
// overload resolution finds a concrete function. Emit exact-occurrence raw
// candidates here; requires_lsp_resolution keeps primitive/pointer syntax from
// falling through to textual registry lookup and fabricating CALLS edges.
static void extract_cpp_operator_call(CBMExtractCtx *ctx, TSNode node, const char *kind,
                                      const char *enclosing_func_qn) {
    if (strcmp(kind, "subscript_expression") == 0) {
        TSNode receiver = ts_node_child_by_field_name(node, TS_FIELD("argument"));
        TSNode index = ts_node_child_by_field_name(node, TS_FIELD("index"));
        if (ts_node_is_null(receiver) && ts_node_named_child_count(node) > 0) {
            receiver = ts_node_named_child(node, 0);
        }
        if (ts_node_is_null(index) && ts_node_named_child_count(node) > 1) {
            index = ts_node_named_child(node, 1);
        }
        if (!ts_node_is_null(receiver) && !ts_node_is_null(index)) {
            push_cpp_semantic_call_candidate(ctx, node, "operator[]", enclosing_func_qn);
        }
        return;
    }

    if (strcmp(kind, "unary_expression") == 0 || strcmp(kind, "pointer_expression") == 0 ||
        strcmp(kind, "update_expression") == 0) {
        TSNode operand = ts_node_child_by_field_name(node, TS_FIELD("argument"));
        if (ts_node_is_null(operand)) {
            operand = ts_node_child_by_field_name(node, TS_FIELD("operand"));
        }
        if (ts_node_is_null(operand) && ts_node_named_child_count(node) > 0) {
            operand = ts_node_named_child(node, 0);
        }
        const char *token = cpp_operator_token(ctx, node);
        bool unary_token = token && (strcmp(token, "-") == 0 || strcmp(token, "*") == 0 ||
                                     strcmp(token, "!") == 0);
        bool update_token = token && (strcmp(token, "++") == 0 || strcmp(token, "--") == 0);
        /* `this` has the built-in pointer type in C++. Consequently `*this` is
         * always pointer dereference and can never dispatch an overloaded
         * operator*. Do not manufacture a semantic candidate for it. */
        if (!ts_node_is_null(operand) && token && strcmp(token, "*") == 0 &&
            strcmp(ts_node_type(operand), "this") == 0) {
            return;
        }
        if (!ts_node_is_null(operand) &&
            ((strcmp(kind, "update_expression") == 0 && update_token) ||
             (strcmp(kind, "update_expression") != 0 && unary_token))) {
            push_cpp_semantic_call_candidate(
                ctx, node, cbm_arena_sprintf(ctx->arena, "operator%s", token), enclosing_func_qn);
        }
        return;
    }

    if (strcmp(kind, "field_expression") == 0) {
        TSNode receiver = ts_node_child_by_field_name(node, TS_FIELD("argument"));
        TSNode member = ts_node_child_by_field_name(node, TS_FIELD("field"));
        const char *token = cpp_operator_token(ctx, node);
        if (!ts_node_is_null(receiver) && !ts_node_is_null(member) && token &&
            strcmp(token, "->") == 0) {
            push_cpp_semantic_call_candidate(ctx, node, "operator->", enclosing_func_qn);
        }
        return;
    }

    if (strcmp(kind, "assignment_expression") == 0) {
        TSNode lhs = ts_node_child_by_field_name(node, TS_FIELD("left"));
        TSNode rhs = ts_node_child_by_field_name(node, TS_FIELD("right"));
        const char *token = cpp_operator_token(ctx, node);
        if (!ts_node_is_null(lhs) && !ts_node_is_null(rhs) &&
            cpp_is_compound_assignment_token(token)) {
            push_cpp_semantic_call_candidate(
                ctx, node, cbm_arena_sprintf(ctx->arena, "operator%s", token), enclosing_func_qn);
        }
        return;
    }

    if (strcmp(kind, "binary_expression") != 0) {
        return;
    }
    TSNode lhs = ts_node_child_by_field_name(node, TS_FIELD("left"));
    TSNode rhs = ts_node_child_by_field_name(node, TS_FIELD("right"));
    const char *token = cpp_operator_token(ctx, node);
    if (!ts_node_is_null(lhs) && !ts_node_is_null(rhs) && token) {
        push_cpp_semantic_call_candidate(
            ctx, node, cbm_arena_sprintf(ctx->arena, "operator%s", token), enclosing_func_qn);
    }
}

// C++ implicit calls that produce no textual call node: the destructor
// (`delete p`), the copy/move constructor (`T a = b;` copy-init), and the
// conversion operator (`if (obj)` where obj has `operator bool`). The c-LSP
// resolves each to the corresponding member but there is no call site to join
// to (callable=0). Synthesize a textual call sourced to the enclosing function
// so the lsp_{destructor,copy_constructor,conversion} resolution binds.
//
//   - destructor: the callee QN embeds the type (`T.~T`), which is not textually
//     available from `delete p`. Use a non-textual destructor marker; the exact
//     occurrence is joined only to an LSP-proved, materialized destructor and is
//     rewritten to `~T` when the same-file pass can prove it.
//   - copy constructor: the callee short-name is the constructed type (`T`),
//     which IS textually present as the declaration's type — join by short-name.
//   - conversion: the callee short-name is the type-independent `operator bool`.
//
// Spurious synthesis (a condition/operand that has no such member) resolves to
// nothing and is dropped, so no extra edge is produced.
static void extract_cpp_implicit_calls(CBMExtractCtx *ctx, TSNode node, const char *kind,
                                       const char *enclosing_func_qn) {
    const char *callee = NULL;
    if (strcmp(kind, "delete_expression") == 0) {
        TSNode operand = ts_node_child_by_field_name(node, TS_FIELD("argument"));
        if (ts_node_is_null(operand) && ts_node_named_child_count(node) > 0) {
            operand = ts_node_named_child(node, 0);
        }
        if (!ts_node_is_null(operand)) {
            callee = "~";
        }
    } else if (strcmp(kind, "if_statement") == 0 || strcmp(kind, "while_statement") == 0 ||
               strcmp(kind, "do_statement") == 0) {
        // `if (obj)` invokes obj's `operator bool`. Only a lone-identifier
        // condition triggers it; comparisons/logical exprs evaluate to bool.
        TSNode cond = ts_node_child_by_field_name(node, TS_FIELD("condition"));
        if (!ts_node_is_null(cond)) {
            TSNode inner = cond;
            if (strcmp(ts_node_type(cond), "condition_clause") == 0 &&
                ts_node_named_child_count(cond) == 1) {
                inner = ts_node_named_child(cond, 0);
            }
            if (strcmp(ts_node_type(inner), "identifier") == 0) {
                callee = "operator bool";
            }
        }
    } else if (strcmp(kind, "declaration") == 0) {
        // `T a = b;` — copy-init from an identifier invokes T's copy constructor.
        TSNode type = ts_node_child_by_field_name(node, TS_FIELD("type"));
        TSNode decl = ts_node_child_by_field_name(node, TS_FIELD("declarator"));
        if (!ts_node_is_null(type) && !ts_node_is_null(decl) &&
            strcmp(ts_node_type(decl), "init_declarator") == 0) {
            TSNode value = ts_node_child_by_field_name(decl, TS_FIELD("value"));
            if (!ts_node_is_null(value) && strcmp(ts_node_type(value), "identifier") == 0) {
                char *tn = cbm_node_text(ctx->arena, type, ctx->source);
                if (tn) {
                    const char *colon = strrchr(tn, ':');
                    callee = colon ? colon + 1 : tn;
                }
            }
        }
    }
    if (callee && callee[0]) {
        push_cpp_semantic_call_candidate(ctx, node, callee, enclosing_func_qn);
    }
}

static TSNode first_present_field(TSNode node, const char *const *fields) {
    for (const char *const *field = fields; *field; field++) {
        TSNode child = ts_node_child_by_field_name(node, *field, (uint32_t)strlen(*field));
        if (!ts_node_is_null(child)) {
            return child;
        }
    }
    return (TSNode){0};
}

static bool is_constructor_kind(const char *kind) {
    return strcmp(kind, "new_expression") == 0 || strcmp(kind, "object_creation_expression") == 0;
}

static bool is_dynamic_callee_expr(const CBMExtractCtx *ctx, TSNode expr) {
    if (ts_node_is_null(expr)) {
        return false;
    }
    const char *kind = ts_node_type(expr);
    if (strstr(kind, "subscript") || strstr(kind, "element_access") ||
        strstr(kind, "index_expression") || strstr(kind, "computed")) {
        return true;
    }

    // A bracketed property is an evaluated value, not a static terminal name.
    static const char *const terminal_fields[] = {"field", "name", NULL};
    TSNode terminal = first_present_field(expr, terminal_fields);
    if (!ts_node_is_null(terminal)) {
        uint32_t start = ts_node_start_byte(terminal);
        uint32_t expr_start = ts_node_start_byte(expr);
        while (start > expr_start && isspace((unsigned char)ctx->source[start - 1])) {
            start--;
        }
        if (start > expr_start && ctx->source[start - 1] == '[') {
            return true;
        }
    }
    return false;
}

static TSNode primary_callee_expr(TSNode node) {
    const char *kind = ts_node_type(node);
    if (is_constructor_kind(kind)) {
        static const char *const constructor_fields[] = {"type", "name", NULL};
        TSNode constructor = first_present_field(node, constructor_fields);
        if (!ts_node_is_null(constructor)) {
            return constructor;
        }
    }

    static const char *const callee_fields[] = {"function", "name", "macro", NULL};
    TSNode callee = first_present_field(node, callee_fields);
    if (!ts_node_is_null(callee)) {
        return callee;
    }
    if (ts_node_named_child_count(node) > 0) {
        return ts_node_named_child(node, 0);
    }
    return (TSNode){0};
}

static TSNode terminal_callee_leaf(const CBMExtractCtx *ctx, TSNode expr) {
    static const char *const terminal_fields[] = {"field", "name", NULL};
    // Each step either returns or moves `expr` to the child the search goes
    // on in. Recursing for that step cost one stack frame per wrapper level of
    // the callee — `((((f))))(...)`, or the head of a curried application —
    // so stack use followed the nesting depth of the indexed file and a deep
    // enough callee ran the worker thread out of stack. The loop visits the
    // same nodes in the same order.
    for (;;) {
        if (ts_node_is_null(expr) || is_dynamic_callee_expr(ctx, expr)) {
            return (TSNode){0};
        }

        TSNode terminal = first_present_field(expr, terminal_fields);
        if (!ts_node_is_null(terminal)) {
            expr = terminal;
            continue;
        }

        const char *kind = ts_node_type(expr);
        if (strcmp(kind, "identifier") == 0 || strcmp(kind, "type_identifier") == 0 ||
            strcmp(kind, "field_identifier") == 0 || strcmp(kind, "attribute") == 0) {
            return expr;
        }

        // Known wrappers keep their static terminal in one of their named
        // children. Prefer the last child for qualified/member/navigation forms
        // and the first for transparent parentheses and generic wrappers whose
        // name field was not exposed by the grammar.
        uint32_t count = ts_node_named_child_count(expr);
        if (count == 0) {
            return (TSNode){0};
        }
        bool terminal_is_last = strstr(kind, "qualified") || strstr(kind, "scoped") ||
                                strstr(kind, "member") || strstr(kind, "selector") ||
                                strstr(kind, "navigation") || strstr(kind, "field_expression");
        expr = ts_node_named_child(expr, terminal_is_last ? count - 1 : 0);
    }
}

typedef struct {
    const char *name;
    TSNode expr;
    TSNode leaf;
} CBMPrimaryCalleeSelection;

// Produce the textual callee and the AST occurrence from one operation. This
// prevents the descriptor from independently guessing that the first named child
// is the callee (often an argument).
static CBMPrimaryCalleeSelection select_primary_callee(CBMExtractCtx *ctx, TSNode node) {
    CBMPrimaryCalleeSelection selection = {0};
    selection.name = extract_callee_name(ctx->arena, node, ctx->source, ctx->language);
    if (!selection.name || !selection.name[0]) {
        return selection;
    }

    const char *site_kind = ts_node_type(node);
    if (strstr(site_kind, "binary") || strstr(site_kind, "infix")) {
        return selection;
    }

    selection.expr = unwrap_await_callee(primary_callee_expr(node));
    if (is_dynamic_callee_expr(ctx, selection.expr)) {
        selection.expr = (TSNode){0};
        return selection;
    }
    selection.leaf = terminal_callee_leaf(ctx, selection.expr);
    return selection;
}

static bool primary_callee_name_is_allowed(const CBMExtractCtx *ctx,
                                           const CBMPrimaryCalleeSelection *callee) {
    if (!callee->name || !callee->name[0]) {
        return false;
    }
    return !cbm_is_keyword(callee->name, ctx->language);
}

static CBMInvocationDescriptor describe_emitted_primary_call(
    const CBMPrimaryCalleeSelection *callee) {
    CBMInvocationDescriptor descriptor = {0};
    descriptor.raw_call_emitted = true;
    descriptor.callee_expr = callee->expr;
    descriptor.callee_leaf = callee->leaf;
    return descriptor;
}

const char *cbm_ns_alias_expand(const WalkState *state, CBMArena *arena, const char *name,
                                uint32_t at) {
    for (int i = state->ns_alias_count - 1; name && i >= 0; i--) {
        size_t n = strlen(state->ns_alias_names[i]);
        if (at < state->ns_alias_scope_end[i] && strncmp(name, state->ns_alias_names[i], n) == 0 &&
            (name[n] == '\0' || (name[n] == ':' && name[n + 1] == ':'))) {
            return cbm_arena_sprintf(arena, "%s%s", state->ns_alias_targets[i], name + n);
        }
    }
    return name;
}

/* C#: `Get<Foo>(...)` calls Get; the type arguments are no part of a method's name. */
static const char *without_type_args(CBMArena *a, const char *callee) {
    size_t n = strlen(callee);
    int depth = 0;
    if (n == 0 || callee[n - 1] != '>') {
        return callee;
    }
    for (size_t i = n; i > 0; i--) {
        depth += (callee[i - 1] == '>') - (callee[i - 1] == '<');
        if (depth == 0) {
            const char *name = i > 1 ? cbm_arena_strndup(a, callee, i - 1) : NULL;
            return name ? name : callee;
        }
    }
    return callee;
}

CBMInvocationDescriptor handle_calls(CBMExtractCtx *ctx, TSNode node, const CBMLangSpec *spec,
                                     WalkState *state) {
    CBMInvocationDescriptor invocation = {0};
    if (ctx->language == CBM_LANG_CPP && state->ns_alias_count < CBM_NS_ALIAS_MAX &&
        strcmp(ts_node_type(node), "namespace_alias_definition") == 0 &&
        ts_node_named_child_count(node) >= 2) {
        char *alias = cbm_node_text(ctx->arena, ts_node_named_child(node, 0), ctx->source);
        char *target = cbm_node_text(ctx->arena,
                                     ts_node_named_child(node, ts_node_named_child_count(node) - 1),
                                     ctx->source);
        if (alias && alias[0] && target && target[0]) {
            TSNode scope = cbm_node_parent(node);
            state->ns_alias_names[state->ns_alias_count] = alias;
            state->ns_alias_targets[state->ns_alias_count] =
                cbm_ns_alias_expand(state, ctx->arena, target, ts_node_start_byte(node));
            state->ns_alias_scope_end[state->ns_alias_count] =
                ts_node_is_null(scope) ? UINT32_MAX : ts_node_end_byte(scope);
            state->ns_alias_count++;
        }
    }

    if (spec->call_node_types && spec->call_node_types[0] &&
        cbm_kind_in_set(node, spec->call_node_types)) {
        CBMPrimaryCalleeSelection callee = select_primary_callee(ctx, node);
        // Keyword-filter callees.
        if (primary_callee_name_is_allowed(ctx, &callee)) {
            CBMCall call = {0};
            call.callee_name =
                cbm_ns_alias_expand(state, ctx->arena, callee.name, ts_node_start_byte(node));
            if (ctx->language == CBM_LANG_CSHARP) {
                call.callee_name = without_type_args(ctx->arena, call.callee_name);
            }
            call.enclosing_func_qn = state->enclosing_func_qn;
            call.loop_depth = state->loop_depth;     // enclosing loop nesting at this call
            call.branch_depth = state->branch_depth; // enclosing branch nesting at this call
            call.start_line = (int)ts_node_start_point(node).row + TS_LINE_OFFSET;
            call.site_start_byte = ts_node_start_byte(node);
            call.site_end_byte = ts_node_end_byte(node);

            TSNode args = ts_node_child_by_field_name(node, TS_FIELD("arguments"));
            if (!ts_node_is_null(args)) {
                extract_call_args(ctx, args, &call);
            }
            cbm_calls_push(&ctx->result->calls, ctx->arena, call);
            invocation = describe_emitted_primary_call(&callee);
        }
    }

    if (ctx->language == CBM_LANG_CPP) {
        extract_cpp_operator_call(ctx, node, ts_node_type(node), state->enclosing_func_qn);
        extract_cpp_implicit_calls(ctx, node, ts_node_type(node), state->enclosing_func_qn);
    }
    return invocation;
}
