#include "node_parent.h"
#include "foundation/compat.h" // CBM_TLS
#include "foundation/mem_core.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

struct CBMParentScope {
    CBMParentScope *outer;
    const TSTree *tree;
    TSTreeCursor cursor; /* stands on path[depth - 1] */
    TSNode *path;        /* path[0] is the root */
    uint32_t depth;
    uint32_t cap;
    uint32_t answered; /* index in path of the parent returned last: a climb continues there */
    bool failed;
};

static CBM_TLS CBMParentScope *g_scope;

static bool path_push(CBMParentScope *s, TSNode node) {
    if (s->depth == s->cap) {
        uint32_t cap = s->cap ? s->cap * 2 : 64;
        TSNode *grown = cbm_realloc(CBM_MEM_CLASS_OTHER, s->path, cap * sizeof(*grown));
        if (!grown) {
            s->failed = true;
            return false;
        }
        s->path = grown;
        s->cap = cap;
    }
    s->path[s->depth++] = node;
    return true;
}

CBMParentScope *cbm_parent_scope_begin(const TSTree *tree) {
    CBMParentScope *s = tree ? cbm_alloc(CBM_MEM_CLASS_OTHER, sizeof(*s)) : NULL;
    if (!s) {
        return NULL;
    }
    memset(s, 0, sizeof(*s));
    TSNode root = ts_tree_root_node(tree);
    s->tree = tree;
    s->cursor = ts_tree_cursor_new(root);
    s->outer = g_scope;
    (void)path_push(s, root);
    g_scope = s;
    return s;
}

void cbm_parent_scope_end(CBMParentScope *s) {
    if (!s) {
        return;
    }
    g_scope = s->outer;
    ts_tree_cursor_delete(&s->cursor);
    cbm_free(CBM_MEM_CLASS_OTHER, s->path);
    cbm_free(CBM_MEM_CLASS_OTHER, s);
}

static TSNode top(const CBMParentScope *s) {
    return s->path[s->depth - 1];
}

/* Moves to the parent. False at the root. */
static bool step_up(CBMParentScope *s) {
    if (s->depth <= 1) {
        return false;
    }
    (void)ts_tree_cursor_goto_parent(&s->cursor);
    s->depth--;
    return true;
}

/* Brings the cursor onto `node`. False when the path to it is ambiguous (empty nodes, nodes of equal extent met in an
 * unexpected order); the caller then asks tree-sitter. */
static bool seek(CBMParentScope *s, TSNode node) {
    uint32_t start = ts_node_start_byte(node);
    uint32_t end = ts_node_end_byte(node);
    if (start == end) {
        return false;
    }
    for (;;) { /* up, or sideways past what ends before the node */
        TSNode at = top(s);
        if (at.id == node.id) {
            return true;
        }
        if (ts_node_start_byte(at) <= start && ts_node_end_byte(at) >= end) {
            break;
        }
        if (s->depth > 1 && ts_node_end_byte(at) <= start && ts_tree_cursor_goto_next_sibling(&s->cursor)) {
            s->path[s->depth - 1] = ts_tree_cursor_current_node(&s->cursor);
            continue;
        }
        if (!step_up(s)) {
            return false;
        }
    }
    uint32_t entered = s->depth;
    for (;;) { /* down */
        TSNode at = top(s);
        if (at.id == node.id) {
            return true;
        }
        if (ts_node_start_byte(at) <= start && ts_node_end_byte(at) >= end &&
            ts_tree_cursor_goto_first_child(&s->cursor)) {
            if (!path_push(s, ts_tree_cursor_current_node(&s->cursor))) {
                return false;
            }
            continue;
        }
        if (ts_node_start_byte(at) > start || s->depth <= entered || !ts_tree_cursor_goto_next_sibling(&s->cursor)) {
            if (entered > 1 && ts_node_start_byte(s->path[entered - 1]) == start &&
                ts_node_end_byte(s->path[entered - 1]) == end) {
                /* The node may be an ancestor with the same extent: start over one level higher. */
                while (s->depth >= entered) {
                    (void)step_up(s);
                }
                entered = s->depth;
                if (top(s).id == node.id) {
                    return true;
                }
                if (ts_tree_cursor_goto_first_child(&s->cursor) &&
                    path_push(s, ts_tree_cursor_current_node(&s->cursor))) {
                    continue;
                }
            }
            return false;
        }
        s->path[s->depth - 1] = ts_tree_cursor_current_node(&s->cursor);
    }
}

TSNode cbm_node_parent(TSNode node) {
    CBMParentScope *s = g_scope;
    if (!s || s->failed || s->tree != node.tree || !node.id) {
        return ts_node_parent(node);
    }
    /* A climb asks for the parent of the parent it just got. Answer from the path and leave the cursor where it is:
     * the next name of the file is near it, not near the root. */
    uint32_t at = s->answered;
    if (at >= s->depth || s->path[at].id != node.id) {
        if (!seek(s, node)) {
            return ts_node_parent(node);
        }
        at = s->depth - 1;
    }
    TSNode parent = at > 0 ? s->path[at - 1] : (TSNode){0};
    s->answered = at > 0 ? at - 1 : 0;
#ifdef CBM_CHECK_NODE_PARENT
    TSNode expected = ts_node_parent(node);
    if (memcmp(&parent, &expected, sizeof(parent)) != 0) {
        abort();
    }
#endif
    return parent;
}
