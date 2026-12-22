#ifndef CBM_LSP_SCOPE_H
#define CBM_LSP_SCOPE_H

#include "type_rep.h"
#include "../arena.h"
#include "../../../src/foundation/platform.h"
#include <string.h>    /* strcmp (cbm_scope_lookup_binding) */

typedef struct {
    const char* name;
    const CBMType* type;
    /* Exact callable value carried by this lexical binding, or NULL when the
     * binding is not proven to denote one callable.  This is deliberately
     * identity metadata rather than another CBMType kind: aliases need both
     * their ordinary type and the graph QN of the value they reference. */
    const char *callable_qn;
} CBMVarBinding;

#define CBM_SCOPE_CHUNK_BINDINGS 16

typedef struct CBMScopeChunk {
    CBMVarBinding bindings[CBM_SCOPE_CHUNK_BINDINGS];
    int used;
    struct CBMScopeChunk* next;
} CBMScopeChunk;

/* Name index for one frame (#1527). A frame that outgrows one chunk (a module
 * scope binding thousands of classes and functions) is looked up through an
 * open-addressing table of binding pointers instead of a linear chunk scan --
 * the scan made every identifier lookup O(frame size) and a whole file
 * O(n^2). Bindings never move (chunks are arena-allocated and only
 * prepended) and a name is bound at most once per frame (rebinding updates
 * in place), so the table maps each name to exactly the binding the linear
 * scan would have found. The table is an accelerator only: when it cannot be
 * allocated or grown the frame drops it and every lookup falls back to the
 * scan, which is always correct. */
typedef struct {
    CBMVarBinding **slots; // arena-owned; NULL = empty
    int cap;               // power of two, or 0 = no index (linear scan)
    int count;
} CBMScopeIndex;

typedef struct CBMScope {
    struct CBMScope* parent;
    CBMScopeChunk* chunks;
    CBMArena* arena;        // owning arena, propagated to children at push time
    int binding_count;      // bindings recorded in THIS frame
    CBMScopeIndex index;    // built once binding_count exceeds one chunk
} CBMScope;

/* The binding of name in THIS frame only (no parent walk), or NULL. */
const CBMVarBinding *cbm_scope_lookup_local(const CBMScope *scope, const char *name);

/* Return the complete nearest binding in one scope-chain walk, or NULL when
 * unbound. Keep this internal hot-path primitive inline: all language
 * resolvers go through it (cbm_scope_lookup). Each frame is probed through
 * cbm_scope_lookup_local(), which uses the frame's hashed name index once the
 * frame outgrows one chunk (#1527), so a lookup costs one probe per frame
 * rather than a scan of every binding in scope. */
static inline const CBMVarBinding *cbm_scope_lookup_binding(const CBMScope *scope,
                                                            const char *name) {
    if (!name)
        return NULL;
    for (const CBMScope *s = scope; s != NULL; s = s->parent) {
        const CBMVarBinding *b = cbm_scope_lookup_local(s, name);
        if (b)
            return b;
    }
    return NULL;
}

// Bail-to-UNKNOWN depth for type-lookup chains: alias resolution, MRO walks,
// embedded-field/struct-traversal. Exceeding this collapses to cbm_type_unknown
// rather than recursing — guards against pathological hierarchies.
#define CBM_LSP_MAX_LOOKUP_DEPTH 16

CBMScope* cbm_scope_push(CBMArena* a, CBMScope* current);
CBMScope* cbm_scope_pop(CBMScope* scope);
void cbm_scope_bind(CBMScope* scope, const char* name, const CBMType* type);
/* Checked forms: false when the binding could not be recorded in THIS frame
 * (arena exhaustion). The void forms above discard that and return silently,
 * which lets a caller that then does a scope-CHAIN lookup see a PARENT binding
 * of the same name and believe the child was bound -- fabricating callable
 * proof from a shadow that never took effect. Use these, and read the local
 * result, wherever a failed bind must not be mistaken for success. */
bool cbm_scope_bind_checked(CBMScope *scope, const char *name, const CBMType *type);
bool cbm_scope_bind_callable_checked(CBMScope *scope, const char *name, const CBMType *type,
                                     const char *callable_qn);
/* Bind a value whose identity is one exact callable.  A later ordinary
 * cbm_scope_bind of the same name clears this identity, so reassignment fails
 * closed instead of leaking a stale alias target. */
void cbm_scope_bind_callable(CBMScope *scope, const char *name, const CBMType *type,
                             const char *callable_qn);
const CBMType* cbm_scope_lookup(const CBMScope* scope, const char* name);
/* True when any lexical frame contains name, even when its type is UNKNOWN. */
bool cbm_scope_contains(const CBMScope *scope, const char *name);
/* Return the exact callable QN from the nearest binding.  A nearer ordinary
 * binding shadows a parent's callable and therefore returns NULL. */
const char *cbm_scope_lookup_callable(const CBMScope *scope, const char *name);
/* Replace (or clear with NULL) callable identity on the nearest existing
 * lexical binding. Returns false when name is unbound. This is for assignment;
 * declarations should continue to use cbm_scope_bind[_callable]. */
bool cbm_scope_update_callable(CBMScope *scope, const char *name, const char *callable_qn);

#endif // CBM_LSP_SCOPE_H
