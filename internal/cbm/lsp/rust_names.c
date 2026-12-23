/* rust_names.c — see rust_names.h. */
#include "rust_names.h"
#include "lsp_neg_memo.h"
#include <ctype.h>
#include <string.h>

struct RustNames {
    CBMArena *a;
    const CBMRustLSPDef *defs;
    int def_count;
    CBMIdxMemo by_qn;    /* type QN -> definition */
    CBMIdxMemo by_leaf;  /* type name -> the first definition of that name */
    int *next_leaf;      /* definition -> the next one of the same name, -1 */
    CBMIdxMemo uses;     /* "<module>\t<local>" -> row of use_path */
    CBMIdxMemo globs;    /* module that has a `use other_crate::*` */
    const char **use_path;
    const char **use_module;
    const char **use_local;
    int use_count, use_cap;
};

size_t rust_crate_root_len(const char *module_qn) {
    static const char *const dirs[] = {".src.", ".tests.", ".examples.", ".benches."};
    size_t best = 0;
    for (size_t i = 0; module_qn && i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        for (const char *p = strstr(module_qn, dirs[i]); p; p = strstr(p + 1, dirs[i])) {
            size_t at = (size_t)(p - module_qn);
            best = at > best ? at : best;
        }
    }
    return best;
}

static bool in_own_crate(const char *first) {
    return strcmp(first, "crate") == 0 || strcmp(first, "self") == 0 || strcmp(first, "super") == 0;
}

static void split_use_items(RustNames *n, const char *module, const char *items) {
    char *copy = cbm_arena_strdup(n->a, items);
    for (char *p = copy; p && *p;) {
        char *end = strchr(p, '|');
        if (end) {
            *end = '\0';
        }
        char *eq = strchr(p, '=');
        if (eq) {
            *eq = '\0';
            const char *path = eq + 1;
            size_t len = strlen(path);
            if (len > 0 && path[len - 1] == '*') {
                char *first = cbm_arena_strndup(n->a, path, strcspn(path, ":."));
                if (first && !in_own_crate(first)) {
                    cbm_idxmemo_put_if_absent(&n->globs, n->a, module, 0);
                }
            } else {
                if (n->use_count == n->use_cap) {
                    int cap = n->use_cap ? n->use_cap * 2 : 1024;
                    const char **paths = cbm_arena_alloc(n->a, (size_t)cap * sizeof(*paths));
                    const char **modules = cbm_arena_alloc(n->a, (size_t)cap * sizeof(*modules));
                    const char **locals = cbm_arena_alloc(n->a, (size_t)cap * sizeof(*locals));
                    if (!paths || !modules || !locals) {
                        return;
                    }
                    if (n->use_count) {
                        memcpy(paths, n->use_path, (size_t)n->use_count * sizeof(*paths));
                        memcpy(modules, n->use_module, (size_t)n->use_count * sizeof(*modules));
                        memcpy(locals, n->use_local, (size_t)n->use_count * sizeof(*locals));
                    }
                    n->use_path = paths;
                    n->use_module = modules;
                    n->use_local = locals;
                    n->use_cap = cap;
                }
                const char *key = cbm_arena_sprintf(n->a, "%s\t%s", module, p);
                n->use_path[n->use_count] = path;
                n->use_module[n->use_count] = module;
                n->use_local[n->use_count] = p;
                if (key) {
                    cbm_idxmemo_put_if_absent(&n->uses, n->a, key, n->use_count++);
                }
            }
        }
        p = end ? end + 1 : NULL;
    }
}

RustNames *rust_names_build(CBMArena *a, const CBMRustLSPDef *defs, int def_count) {
    RustNames *n = cbm_arena_calloc(a, sizeof(*n));
    if (!n) {
        return NULL;
    }
    n->a = a;
    n->defs = defs;
    n->def_count = def_count;
    n->next_leaf = cbm_arena_alloc(a, ((size_t)def_count + 1) * sizeof(int));
    if (!n->next_leaf) {
        return NULL;
    }
    for (int i = def_count - 1; i >= 0; i--) {
        const CBMRustLSPDef *d = &defs[i];
        n->next_leaf[i] = -1;
        if (!d->label || !d->qualified_name) {
            continue;
        }
        if (strcmp(d->label, CBM_RUST_USES_LABEL) == 0) {
            if (d->embedded_types) {
                split_use_items(n, d->qualified_name, d->embedded_types);
            }
        } else if (cbm_label_is_type_like(d->label) && d->short_name) {
            cbm_idxmemo_put_if_absent(&n->by_qn, a, d->qualified_name, i);
            int first = cbm_idxmemo_get(&n->by_leaf, d->short_name);
            if (first < 0) {
                cbm_idxmemo_put_if_absent(&n->by_leaf, a, d->short_name, i);
            } else {
                n->next_leaf[i] = n->next_leaf[first];
                n->next_leaf[first] = i;
            }
        }
    }
    return n;
}

/* The crate directory "blitz-dom" is the crate `blitz_dom` in source. */
static bool crate_is(const char *module_qn, size_t root, const char *name) {
    size_t start = root;
    while (start > 0 && module_qn[start - 1] != '.') {
        start--;
    }
    size_t len = strlen(name);
    if (root == 0 || root - start != len) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        char c = module_qn[start + i];
        if ((c == '-' ? '_' : c) != name[i]) {
            return false;
        }
    }
    return true;
}

enum { MAX_PATH = 16 };

/* How many modules of the path before its last name are, from the right, those of the type. */
static int same_tail(const char *qn, const char *leaf_end, char *const *segments, int count) {
    int same = 0;
    const char *end = leaf_end;
    for (int s = count - 2; s >= 0 && end > qn; s--) {
        const char *start = end;
        while (start > qn && start[-1] != '.') {
            start--;
        }
        size_t len = strlen(segments[s]);
        if ((size_t)(end - start) != len || strncmp(start, segments[s], len) != 0) {
            break;
        }
        same++;
        end = start > qn ? start - 1 : qn;
    }
    return same;
}

static const char *find_path(RustNames *n, const char *path, const char *module_qn, int depth) {
    char *segments[MAX_PATH];
    int count = 0;
    char *copy = cbm_arena_strdup(n->a, path);
    for (char *p = copy; p && *p && count < MAX_PATH;) {
        while (*p == ':' || *p == '.' || *p == ' ') {
            p++;
        }
        char *end = p + strcspn(p, ":.<");
        bool last = *end == '\0' || *end == '<';
        *end = '\0';
        if (*p) {
            segments[count++] = p;
        }
        p = last ? NULL : end + 1;
    }
    if (count == 0) {
        return NULL;
    }
    const char *leaf = segments[count - 1];
    size_t root = rust_crate_root_len(module_qn);
    bool own = in_own_crate(segments[0]);
    if (!own && count > 1 && depth < 4) { /* `use crate::dom; dom::Node` */
        const char *key = cbm_arena_sprintf(n->a, "%s\t%s", module_qn, segments[0]);
        int row = key ? cbm_idxmemo_get(&n->uses, key) : -1;
        if (row >= 0) {
            const char *full = n->use_path[row];
            for (int s = 1; s < count && full; s++) {
                full = cbm_arena_sprintf(n->a, "%s::%s", full, segments[s]);
            }
            return full ? find_path(n, full, module_qn, depth + 1) : NULL;
        }
    }
    const char *best = NULL;
    int best_tail = -1;
    bool tie = false;
    for (int d = cbm_idxmemo_get(&n->by_leaf, leaf); d >= 0; d = n->next_leaf[d]) {
        const char *qn = n->defs[d].qualified_name;
        const char *module = n->defs[d].def_module_qn ? n->defs[d].def_module_qn : qn;
        size_t r = rust_crate_root_len(module);
        bool match = own ? r == root && strncmp(module, module_qn, root) == 0 : crate_is(module, r, segments[0]);
        if (!match) {
            continue;
        }
        size_t leaf_len = strlen(leaf);
        size_t qn_len = strlen(qn);
        const char *before = qn_len > leaf_len ? qn + qn_len - leaf_len - 1 : qn;
        int tail = same_tail(qn, before, segments, count);
        if (tail > best_tail) {
            best = qn;
            best_tail = tail;
            tie = false;
        } else if (tail == best_tail) {
            tie = true;
        }
    }
    if (!best && !own && count > 1 && islower((unsigned char)segments[0][0]) && depth < 4) {
        /* `mod logger; logger::Logger`: no crate of that name, so a module of this one. */
        const char *inner = cbm_arena_sprintf(n->a, "crate::%s", path);
        const char *found = inner ? find_path(n, inner, module_qn, 4) : NULL;
        size_t at = found ? strlen(found) - strlen(leaf) : 0;
        return found && same_tail(found, found + at - 1, segments, count) > 0 ? found : NULL;
    }
    return tie ? NULL : best;
}

const char *rust_names_find(RustNames *n, const char *qn, const char *module_qn) {
    if (!n || !qn || !module_qn) {
        return NULL;
    }
    int own = cbm_idxmemo_get(&n->by_qn, qn);
    if (own >= 0) {
        return n->defs[own].qualified_name;
    }
    size_t len = strlen(module_qn);
    const char *name = strncmp(qn, module_qn, len) == 0 && qn[len] == '.' ? qn + len + 1 : NULL;
    if (!name) {
        return strchr(qn, '.') ? find_path(n, qn, module_qn, 0) : NULL;
    }
    if (strchr(name, '.')) {
        return NULL;
    }
    const char *key = cbm_arena_sprintf(n->a, "%s\t%s", module_qn, name);
    int row = key ? cbm_idxmemo_get(&n->uses, key) : -1;
    if (row >= 0) {
        return find_path(n, n->use_path[row], module_qn, 0);
    }
    if (rust_crate_root_len(module_qn) == 0 || cbm_idxmemo_get(&n->globs, module_qn) >= 0 || !name[0] || !name[1]) {
        return NULL; /* it may come from the other crate; a single letter is a type parameter */
    }
    const char *path = cbm_arena_sprintf(n->a, "crate::%s", name);
    return path ? find_path(n, path, module_qn, 0) : NULL;
}

const CBMType *rust_names_in_type(RustNames *n, CBMArena *keep, const CBMType *t, const char *module_qn) {
    if (!n || !t) {
        return t;
    }
    switch (t->kind) {
    case CBM_TYPE_NAMED: {
        const char *found = rust_names_find(n, t->data.named.qualified_name, module_qn);
        return found && strcmp(found, t->data.named.qualified_name) != 0 ? cbm_type_named(keep, found) : t;
    }
    case CBM_TYPE_REFERENCE:
        return cbm_type_reference(keep, rust_names_in_type(n, keep, t->data.reference.elem, module_qn));
    case CBM_TYPE_POINTER:
        return cbm_type_pointer(keep, rust_names_in_type(n, keep, t->data.pointer.elem, module_qn));
    case CBM_TYPE_SLICE:
        return cbm_type_slice(keep, rust_names_in_type(n, keep, t->data.slice.elem, module_qn));
    case CBM_TYPE_TEMPLATE: {
        const CBMType *args[MAX_PATH];
        int count = 0;
        for (; count < t->data.template_type.arg_count && count < MAX_PATH; count++) {
            args[count] = rust_names_in_type(n, keep, t->data.template_type.template_args[count], module_qn);
        }
        const char *head = t->data.template_type.template_name;
        const char *full = strpbrk(head, ".:") ? head : cbm_arena_sprintf(n->a, "%s.%s", module_qn, head);
        const char *found = full ? rust_names_find(n, full, module_qn) : NULL;
        return cbm_type_template(keep, found ? found : head, args, count);
    }
    case CBM_TYPE_TUPLE: {
        const CBMType *parts[MAX_PATH];
        int count = 0;
        for (; count < t->data.tuple.count && count < MAX_PATH; count++) {
            parts[count] = rust_names_in_type(n, keep, t->data.tuple.elems[count], module_qn);
        }
        return cbm_type_tuple(keep, parts, count);
    }
    default:
        return t;
    }
}

void rust_names_each_alias(RustNames *n, CBMArena *keep, void (*fn)(void *, const char *, const char *), void *ctx) {
    for (int i = 0; i < n->use_count; i++) {
        const char *found = find_path(n, n->use_path[i], n->use_module[i], 0);
        if (!found) {
            continue;
        }
        fn(ctx, cbm_arena_sprintf(keep, "%s.%s", n->use_module[i], n->use_local[i]), found);
        /* The path as the walk writes it when the file names it in place. */
        size_t root = rust_crate_root_len(n->use_module[i]);
        if (strncmp(n->use_path[i], "crate::", 7) == 0 && root > 0) {
            char *dotted = cbm_arena_sprintf(keep, "%.*s.src.%s", (int)root, n->use_module[i], n->use_path[i] + 7);
            char *to = dotted;
            for (const char *p = dotted; p && *p; p++) {
                if (p[0] == ':' && p[1] == ':') {
                    *to++ = '.';
                    p++;
                } else {
                    *to++ = *p;
                }
            }
            if (dotted) {
                *to = '\0';
                fn(ctx, dotted, found);
            }
        }
    }
}

static const char k_common[] =
    " abs add all and_then any append as_bytes as_deref as_deref_mut as_mut as_mut_ptr as_mut_slice as_ptr as_ref"
    " as_slice as_str back binary_search borrow borrow_mut bytes ceil chain chars checked_add checked_div checked_mul"
    " checked_sub chunks clamp clear clone cloned cmp collect compare_exchange concat contains contains_key copied"
    " copy_from_slice count cycle dedup default deref deref_mut display drain drop elapsed ends_with entry enumerate eq"
    " err exists expect extend extend_from_slice fetch_add fetch_or fetch_sub fill filter filter_map find find_map first"
    " first_mut flat_map flatten floor flush fmt fold for_each force from from_bits from_iter from_str fuse get"
    " get_mut get_or get_or_init get_or_insert_with get_unchecked hash index insert inspect into into_bytes into_boxed_slice"
    " into_inner into_iter is_alphabetic is_ascii is_char_boundary is_control is_digit is_empty is_err is_file is_finite"
    " is_nan is_none is_none_or is_null is_ok is_some is_some_and is_whitespace iter iter_mut join keys kind last last_mut"
    " leading_zeros len lines load lock log map map_err map_or map_or_else max max_by max_by_key metadata min min_by"
    " min_by_key mul name ne neg next next_back not nth offset ok ok_or ok_or_else open or or_default or_else or_insert"
    " or_insert_with parent parse partial_cmp partition path peek peekable poll pop pop_back pop_front position pow product"
    " ptr push push_back push_front push_str read read_exact read_line read_to_end read_to_string recv register rem remove"
    " remove_entry repeat replace reserve resize resize_with retain rev reverse rfind round rsplit_once run saturating_add"
    " saturating_sub scan send set shl shr shrink_to_fit skip skip_while sort sort_by sort_by_key sort_unstable splice split"
    " split_at split_at_mut split_first split_last split_off split_once split_whitespace sqrt start starts_with step_by stop"
    " store strip_prefix strip_suffix sub sum swap swap_remove take take_while then then_some then_with to_ascii_lowercase"
    " to_bits to_bytes to_le_bytes to_lowercase to_owned to_string to_uppercase to_vec total_cmp transpose trim trim_end"
    " trim_start truncate try_borrow try_borrow_mut try_from try_into try_lock trunc unwrap unwrap_err unwrap_or"
    " unwrap_or_default unwrap_or_else unzip update values values_mut wait windows with with_capacity wrapping_add"
    " wrapping_mul wrapping_sub write write_all write_fmt write_str zip ";

bool rust_common_method(const char *name, size_t len) {
    for (const char *p = k_common; len > 0 && p[1]; p = strchr(p + 1, ' ')) {
        if (strncmp(p + 1, name, len) == 0 && p[1 + len] == ' ') {
            return true;
        }
    }
    return false;
}

static bool segment_is(const char *start, const char *end, const char *want, size_t len) {
    if ((size_t)(end - start) != len) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        if ((start[i] == '-' ? '_' : start[i]) != want[i]) {
            return false;
        }
    }
    return true;
}

RustPathFit rust_path_fits(const char *callee, const char *target_qn) {
    /* The qualifier: the segment before the last `::`, without its type arguments. */
    const char *sep = NULL;
    for (const char *p = strstr(callee, "::"); p; p = strstr(p + 2, "::")) {
        if (p[2] != '<') {
            sep = p;
        }
    }
    if (!sep) {
        return RUST_PATH_NO;
    }
    const char *end = sep;
    if (end > callee && end[-1] == '>') {
        int depth = 0;
        do {
            end--;
            depth += (*end == '>') - (*end == '<');
        } while (end > callee && depth > 0);
        while (end > callee && end[-1] == ':') {
            end--;
        }
    }
    const char *start = end;
    while (start > callee && (isalnum((unsigned char)start[-1]) || start[-1] == '_')) {
        start--;
    }
    size_t len = (size_t)(end - start);
    if (len == 0) {
        return RUST_PATH_NO;
    }
    if ((len == 5 && strncmp(start, "crate", 5) == 0) || (len == 4 && strncmp(start, "self", 4) == 0) ||
        (len == 5 && strncmp(start, "super", 5) == 0) || (len == 4 && strncmp(start, "Self", 4) == 0)) {
        return RUST_PATH_RELATIVE;
    }
    /* That segment names the type or module right above the target; "lib" and "mod" stand for their directory. */
    const char *stop = strrchr(target_qn, '.');
    for (int up = 0; stop && up < 3; up++) {
        const char *from = stop;
        while (from > target_qn && from[-1] != '.') {
            from--;
        }
        if (segment_is(from, stop, start, len)) {
            return RUST_PATH_NAMED;
        }
        bool nameless = segment_is(from, stop, "lib", 3) || segment_is(from, stop, "mod", 3) ||
                        segment_is(from, stop, "src", 3);
        if (!nameless || from == target_qn) {
            return RUST_PATH_NO;
        }
        stop = from - 1;
    }
    return RUST_PATH_NO;
}
