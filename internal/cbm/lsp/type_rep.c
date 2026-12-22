#include "type_rep.h"
#include <stdint.h>
#include <string.h>

/* No real allocation lives in the first page; values below this are garbage
 * (e.g. small integers or truncated string bytes misread as pointers). */
enum { TR_MIN_PLAUSIBLE_PTR = 4096 };

// Singleton UNKNOWN type (no allocation needed).
static const CBMType unknown_singleton = {.kind = CBM_TYPE_UNKNOWN};

const CBMType *cbm_type_unknown(void) {
    return &unknown_singleton;
}

const CBMType *cbm_type_named(CBMArena *a, const char *qualified_name) {
    CBMType *t = (CBMType *)cbm_arena_alloc(a, sizeof(CBMType));
    if (!t)
        return &unknown_singleton;
    memset(t, 0, sizeof(CBMType));
    t->kind = CBM_TYPE_NAMED;
    t->data.named.qualified_name = cbm_arena_strdup(a, qualified_name);
    return t;
}

const CBMType *cbm_type_pointer(CBMArena *a, const CBMType *elem) {
    CBMType *t = (CBMType *)cbm_arena_alloc(a, sizeof(CBMType));
    if (!t)
        return &unknown_singleton;
    memset(t, 0, sizeof(CBMType));
    t->kind = CBM_TYPE_POINTER;
    t->data.pointer.elem = elem;
    return t;
}

const CBMType *cbm_type_slice(CBMArena *a, const CBMType *elem) {
    CBMType *t = (CBMType *)cbm_arena_alloc(a, sizeof(CBMType));
    if (!t)
        return &unknown_singleton;
    memset(t, 0, sizeof(CBMType));
    t->kind = CBM_TYPE_SLICE;
    t->data.slice.elem = elem;
    return t;
}

const CBMType *cbm_type_func(CBMArena *a, const char **param_names, const CBMType **param_types,
                             const CBMType **return_types) {
    CBMType *t = (CBMType *)cbm_arena_alloc(a, sizeof(CBMType));
    if (!t)
        return &unknown_singleton;
    memset(t, 0, sizeof(CBMType));
    t->kind = CBM_TYPE_FUNC;

    // Copy all arrays into arena memory to avoid dangling stack pointers.
    if (return_types) {
        int count = 0;
        while (return_types[count])
            count++;
        const CBMType **arr =
            (const CBMType **)cbm_arena_alloc(a, (count + 1) * sizeof(const CBMType *));
        if (arr) {
            for (int i = 0; i < count; i++)
                arr[i] = return_types[i];
            arr[count] = NULL;
            t->data.func.return_types = arr;
        }
    }
    if (param_types) {
        int count = 0;
        while (param_types[count])
            count++;
        const CBMType **arr =
            (const CBMType **)cbm_arena_alloc(a, (count + 1) * sizeof(const CBMType *));
        if (arr) {
            for (int i = 0; i < count; i++)
                arr[i] = param_types[i];
            arr[count] = NULL;
            t->data.func.param_types = arr;
        }
    }
    if (param_names) {
        int count = 0;
        while (param_names[count])
            count++;
        const char **arr = (const char **)cbm_arena_alloc(a, (count + 1) * sizeof(const char *));
        if (arr) {
            for (int i = 0; i < count; i++)
                arr[i] = param_names[i];
            arr[count] = NULL;
            t->data.func.param_names = arr;
        }
    }
    return t;
}

const CBMType **cbm_type_materialize_signature_params(CBMArena *a, const char *const *type_texts,
                                                      int count, CBMTypeTextParser parser,
                                                      void *parser_ctx) {
    if (count <= 0)
        return NULL;

    const CBMType **types =
        (const CBMType **)cbm_arena_alloc(a, ((size_t)count + 1) * sizeof(const CBMType *));
    if (!types)
        return NULL;

    for (int i = 0; i < count; i++) {
        const char *text = type_texts ? type_texts[i] : NULL;
        if (!text || text[0] == '\0' || strcmp(text, "?") == 0) {
            types[i] = cbm_type_unknown();
            continue;
        }

        const CBMType *parsed = parser ? parser(a, text, parser_ctx) : NULL;
        types[i] = parsed ? parsed : cbm_type_unknown();
    }
    types[count] = NULL;
    return types;
}

const CBMType *cbm_type_func_replace_returns(CBMArena *a, const CBMType *old_signature,
                                             const CBMType *const *new_return_types) {
    if (!old_signature || old_signature->kind != CBM_TYPE_FUNC)
        return cbm_type_unknown();

    /* cbm_type_func only reads and then copies this vector into arena memory. */
    return cbm_type_func(a, old_signature->data.func.param_names,
                         old_signature->data.func.param_types, (const CBMType **)new_return_types);
}

const CBMType *cbm_type_builtin(CBMArena *a, const char *name) {
    CBMType *t = (CBMType *)cbm_arena_alloc(a, sizeof(CBMType));
    if (!t)
        return &unknown_singleton;
    memset(t, 0, sizeof(CBMType));
    t->kind = CBM_TYPE_BUILTIN;
    t->data.builtin.name = cbm_arena_strdup(a, name);
    return t;
}

const CBMType *cbm_type_tuple(CBMArena *a, const CBMType **elems, int count) {
    CBMType *t = (CBMType *)cbm_arena_alloc(a, sizeof(CBMType));
    if (!t)
        return &unknown_singleton;
    memset(t, 0, sizeof(CBMType));
    t->kind = CBM_TYPE_TUPLE;
    // Copy elems array
    const CBMType **arr =
        (const CBMType **)cbm_arena_alloc(a, (count + 1) * sizeof(const CBMType *));
    if (!arr)
        return &unknown_singleton;
    for (int i = 0; i < count; i++)
        arr[i] = elems[i];
    arr[count] = NULL;
    t->data.tuple.elems = arr;
    t->data.tuple.count = count;
    return t;
}

const CBMType *cbm_type_type_param(CBMArena *a, const char *name) {
    CBMType *t = (CBMType *)cbm_arena_alloc(a, sizeof(CBMType));
    if (!t)
        return &unknown_singleton;
    memset(t, 0, sizeof(CBMType));
    t->kind = CBM_TYPE_TYPE_PARAM;
    t->data.type_param.name = cbm_arena_strdup(a, name);
    return t;
}

const CBMType *cbm_type_reference(CBMArena *a, const CBMType *elem) {
    CBMType *t = (CBMType *)cbm_arena_alloc(a, sizeof(CBMType));
    if (!t)
        return &unknown_singleton;
    memset(t, 0, sizeof(CBMType));
    t->kind = CBM_TYPE_REFERENCE;
    t->data.reference.elem = elem;
    return t;
}

const CBMType *cbm_type_rvalue_ref(CBMArena *a, const CBMType *elem) {
    CBMType *t = (CBMType *)cbm_arena_alloc(a, sizeof(CBMType));
    if (!t)
        return &unknown_singleton;
    memset(t, 0, sizeof(CBMType));
    t->kind = CBM_TYPE_RVALUE_REF;
    t->data.reference.elem = elem;
    return t;
}

const CBMType *cbm_type_template(CBMArena *a, const char *name, const CBMType **args,
                                 int arg_count) {
    CBMType *t = (CBMType *)cbm_arena_alloc(a, sizeof(CBMType));
    if (!t)
        return &unknown_singleton;
    memset(t, 0, sizeof(CBMType));
    t->kind = CBM_TYPE_TEMPLATE;
    t->data.template_type.template_name = cbm_arena_strdup(a, name);
    if (args && arg_count > 0) {
        const CBMType **arr =
            (const CBMType **)cbm_arena_alloc(a, (arg_count + 1) * sizeof(const CBMType *));
        if (arr) {
            for (int i = 0; i < arg_count; i++)
                arr[i] = args[i];
            arr[arg_count] = NULL;
            t->data.template_type.template_args = arr;
        }
    }
    t->data.template_type.arg_count = arg_count;
    return t;
}

const CBMType *cbm_type_alias(CBMArena *a, const char *alias_qn, const CBMType *underlying) {
    CBMType *t = (CBMType *)cbm_arena_alloc(a, sizeof(CBMType));
    if (!t)
        return &unknown_singleton;
    memset(t, 0, sizeof(CBMType));
    t->kind = CBM_TYPE_ALIAS;
    t->data.alias.alias_qn = cbm_arena_strdup(a, alias_qn);
    t->data.alias.underlying = underlying;
    return t;
}

// Operations

const CBMType *cbm_type_deref(const CBMType *t) {
    if (!t)
        return t;
    // Unwrap references transparently (C++ member access through refs)
    if (t->kind == CBM_TYPE_REFERENCE || t->kind == CBM_TYPE_RVALUE_REF)
        return t->data.reference.elem;
    if (t->kind != CBM_TYPE_POINTER)
        return t;
    return t->data.pointer.elem;
}

bool cbm_type_is_unknown(const CBMType *t) {
    if (!t)
        return true;
    /* Guard against dangling pointers from stale field_types entries.
     * Check alignment before dereferencing — misaligned pointer means garbage. */
    if (((uintptr_t)t & (_Alignof(CBMType) - 1)) != 0)
        return true;
    return t->kind == CBM_TYPE_UNKNOWN;
}

const CBMType *cbm_type_resolve_alias(const CBMType *t) {
    for (int i = 0; i < 16 && t; i++) {
        if (t->kind != CBM_TYPE_ALIAS)
            return t;
        if (!t->data.alias.underlying)
            return t;
        t = t->data.alias.underlying;
    }
    return t;
}

// Generic substitution: recursively replace TYPE_PARAM with concrete types.
const CBMType *cbm_type_substitute(CBMArena *a, const CBMType *t, const char **type_params,
                                   const CBMType **type_args) {
    if (!t)
        return cbm_type_unknown();
    if (!type_params || !type_args)
        return t;

    /* type_args may be SHORTER than type_params — a class template instantiated
     * with fewer args than declared params, or trailing default template args
     * (e.g. `Box<Widget>` for `template<class T, class U, class V>`). Indexing
     * type_args[i] by the type_params loop index would then read past the args
     * array, yielding a bogus CBMType* that is later dereferenced -> SEGV (#427).
     * type_params is always NULL-terminated; type_args is either parallel-length
     * (some callers pass a fixed positional array that is NOT NULL-terminated) or
     * shorter-and-NULL-terminated. Bound the length walk by the param count so it
     * can never run off a non-terminated args array, then bound every type_args[i]
     * access by the result. */
    int nparams = 0;
    while (type_params[nparams]) {
        nparams++;
    }
    /* Contract: type_args must be NULL-terminated (it may be shorter than
     * type_params). A misaligned or null-page value can never be a real
     * CBMType* — it means a caller passed an unterminated array and the walk
     * is reading uninitialized memory (seen on bitcoin's serialize.h: an
     * explicit-template-arg call bound T to stack garbage that was woven into
     * the registered type graph and dereferenced later -> SIGSEGV). Treat such
     * values as the terminator so garbage can never enter a type graph. */
    int args_len = 0;
    while (args_len < nparams && type_args[args_len] &&
           ((uintptr_t)type_args[args_len] & (sizeof(void *) - 1)) == 0 &&
           (uintptr_t)type_args[args_len] >= TR_MIN_PLAUSIBLE_PTR) {
        args_len++;
    }

    switch (t->kind) {
    case CBM_TYPE_TYPE_PARAM: {
        for (int i = 0; type_params[i]; i++) {
            if (strcmp(t->data.type_param.name, type_params[i]) == 0) {
                return (i < args_len && type_args[i]) ? type_args[i] : t;
            }
        }
        return t; // unmatched param stays as-is
    }
    case CBM_TYPE_NAMED: {
        // Also substitute NAMED types matching template param names.
        // c_parse_return_type_text may parse "A" as NAMED("test.main.A")
        // instead of TYPE_PARAM("A") — check both full QN and short name.
        const char *qn = t->data.named.qualified_name;
        if (qn) {
            const char *short_name = strrchr(qn, '.');
            short_name = short_name ? short_name + 1 : qn;
            for (int i = 0; type_params[i]; i++) {
                if (strcmp(qn, type_params[i]) == 0 || strcmp(short_name, type_params[i]) == 0) {
                    return (i < args_len && type_args[i]) ? type_args[i] : t;
                }
            }
        }
        return t;
    }
    case CBM_TYPE_POINTER:
        return cbm_type_pointer(
            a, cbm_type_substitute(a, t->data.pointer.elem, type_params, type_args));
    case CBM_TYPE_REFERENCE:
        return cbm_type_reference(
            a, cbm_type_substitute(a, t->data.reference.elem, type_params, type_args));
    case CBM_TYPE_RVALUE_REF:
        return cbm_type_rvalue_ref(
            a, cbm_type_substitute(a, t->data.reference.elem, type_params, type_args));
    case CBM_TYPE_SLICE:
        return cbm_type_slice(a,
                              cbm_type_substitute(a, t->data.slice.elem, type_params, type_args));
    case CBM_TYPE_TUPLE: {
        int count = t->data.tuple.count;
        const CBMType **elems =
            (const CBMType **)cbm_arena_alloc(a, (count + 1) * sizeof(const CBMType *));
        if (!elems)
            return t;
        for (int i = 0; i < count; i++) {
            elems[i] = cbm_type_substitute(a, t->data.tuple.elems[i], type_params, type_args);
        }
        elems[count] = NULL;
        return cbm_type_tuple(a, elems, count);
    }
    case CBM_TYPE_FUNC: {
        // Recurse into param_types and return_types. Param/return arrays may be NULL.
        const CBMType **new_params = NULL;
        const CBMType **new_returns = NULL;
        if (t->data.func.param_types) {
            int pc = 0;
            while (t->data.func.param_types[pc])
                pc++;
            new_params =
                (const CBMType **)cbm_arena_alloc(a, (size_t)(pc + 1) * sizeof(const CBMType *));
            if (!new_params)
                return t;
            for (int i = 0; i < pc; i++) {
                new_params[i] =
                    cbm_type_substitute(a, t->data.func.param_types[i], type_params, type_args);
            }
            new_params[pc] = NULL;
        }
        if (t->data.func.return_types) {
            int rc = 0;
            while (t->data.func.return_types[rc])
                rc++;
            new_returns =
                (const CBMType **)cbm_arena_alloc(a, (size_t)(rc + 1) * sizeof(const CBMType *));
            if (!new_returns)
                return t;
            for (int i = 0; i < rc; i++) {
                new_returns[i] =
                    cbm_type_substitute(a, t->data.func.return_types[i], type_params, type_args);
            }
            new_returns[rc] = NULL;
        }
        return cbm_type_func(a, t->data.func.param_names, new_params, new_returns);
    }
    case CBM_TYPE_TEMPLATE: {
        if (!t->data.template_type.template_args || t->data.template_type.arg_count == 0)
            return t;
        int ac = t->data.template_type.arg_count;
        const CBMType **new_args =
            (const CBMType **)cbm_arena_alloc(a, (size_t)(ac + 1) * sizeof(const CBMType *));
        if (!new_args)
            return t;
        for (int i = 0; i < ac; i++) {
            new_args[i] = cbm_type_substitute(a, t->data.template_type.template_args[i],
                                              type_params, type_args);
        }
        new_args[ac] = NULL;
        return cbm_type_template(a, t->data.template_type.template_name, new_args, ac);
    }
    default:
        // BUILTIN, STRUCT, ALIAS — no in-place substitution needed.
        return t;
    }
}
