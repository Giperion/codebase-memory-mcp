/* Parent lookup that remembers where it is in the tree.
 *
 * ts_node_parent() searches from the root and scans the children of every ancestor, so a loop that climbs from each
 * name of a file with thousands of declarations is quadratic or worse: one 933 KB header of OpenGL declarations took
 * more than 20 minutes. cbm_node_parent() keeps the path to the node it was asked about last. Climbing is O(1) and
 * walking forward through a file is O(1) amortised.
 *
 * The remembered path is per thread and valid only between cbm_parent_scope_begin() and cbm_parent_scope_end(); the
 * tree must not be deleted or edited in between. Scopes nest. For any other tree, and without a scope, the function
 * is ts_node_parent(). */
#ifndef CBM_NODE_PARENT_H
#define CBM_NODE_PARENT_H

#include "tree_sitter/api.h"

typedef struct CBMParentScope CBMParentScope;

CBMParentScope *cbm_parent_scope_begin(const TSTree *tree); /* NULL when out of memory: lookups stay slow but right */
void cbm_parent_scope_end(CBMParentScope *scope);

TSNode cbm_node_parent(TSNode node); /* same result as ts_node_parent(node) */

#endif
