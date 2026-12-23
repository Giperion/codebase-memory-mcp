#include "mcp/mcp_same_name.h"

#include "mcp/compact_out.h"
#include "mcp/mcp_code.h"
#include "mcp/mcp_internal.h"
#include "store/store.h"

#include <stdlib.h>
#include <string.h>

/* So many are named: qualified names of C# are long. */
enum { NAMED_GRAPH = 1, NAMED_CODE = 2 };

/* The last part of "A::f<int>(x)" or "A.f"; free() it. `*scope`: "A", or NULL. */
static char *last_part(const char *name, char **scope) {
    char *clean = cbm_symbol_clean_name(name);
    char *at = clean;
    *scope = NULL;
    if (!clean || strstr(clean, "operator")) {
        free(clean);
        return NULL;
    }
    for (char *p = clean; *p; p++) {
        at = *p == '.' || *p == ':' ? p + 1 : at;
    }
    char *last = _strdup(at);
    *at = '\0';
    while (at > clean && (at[-1] == '.' || at[-1] == ':')) {
        *--at = '\0';
    }
    for (char *p = clean; *p; p++) {
        if (*p == '.' || *p == ':') { /* the scope next to the name is enough */
            memmove(clean, p + 1, strlen(p + 1) + 1);
            p = clean - 1;
        }
    }
    *scope = *clean ? clean : NULL;
    if (!*scope) {
        free(clean);
    }
    return last;
}

static bool is_symbol(const cbm_node_t *node) {
    static const char *const others[] = {"File", "Folder", "Module", "Project", "Package", "Section"};
    for (size_t i = 0; i < sizeof(others) / sizeof(others[0]); i++) {
        if (node->label && strcmp(node->label, others[i]) == 0) {
            return false;
        }
    }
    return node->name && node->qualified_name;
}

/* Is the name in this scope? The qualified name has dots between its parts. */
static bool is_within(const cbm_node_t *node, const char *scope) {
    size_t all = strlen(node->qualified_name), name = strlen(node->name), len = scope ? strlen(scope) : 0;
    if (!scope) {
        return true;
    }
    if (all < name + len + 2) {
        return false;
    }
    const char *at = node->qualified_name + all - name - 1 - len;
    return at[-1] == '.' && memcmp(at, scope, len) == 0 && at[len] == '.';
}

static char *finish(cbm_sb_t *list, int count, int named, const char *what, const char *advice) {
    char *names = cbm_sb_finish(list);
    if (!count || !names) {
        free(names);
        return NULL;
    }
    size_t size = strlen(names) + strlen(what) + strlen(advice) + 128;
    char *text = malloc(size);
    if (text) {
        snprintf(text, size, "%d in %s, not counted here: %s%s; %s", count, what, names, count > named ? ", ..." : "",
                 advice);
    }
    free(names);
    return text;
}

/* `path` may be NULL. */
static void add_place(cbm_sb_t *list, int before, const char *name, const char *kind, const char *path, unsigned line) {
    char number[24];
    snprintf(number, sizeof(number), path ? ":%u" : "line %u", line);
    const char *const parts[] = {before ? ", " : "", name, " ", kind, " ", path ? path : "", number};
    for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) {
        cbm_sb_append(list, parts[i]);
    }
}

char *cbm_same_name_in_graph(const char *db_path, const char *project, const char *name) {
    char *scope = NULL, *last = last_part(name, &scope);
    cbm_store_t *store = last && *last ? cbm_store_open_path_query(db_path) : NULL;
    cbm_node_t *nodes = NULL;
    int count = 0, found = 0;
    cbm_sb_t list;
    cbm_sb_init(&list);
    if (store && cbm_store_find_nodes_by_name(store, project, last, &nodes, &count) == CBM_STORE_OK) {
        for (int i = 0; i < count; i++) {
            if (is_symbol(&nodes[i]) && is_within(&nodes[i], scope) && found++ < NAMED_GRAPH) {
                /* the qualified name says where it is */
                add_place(&list, found - 1, nodes[i].qualified_name, nodes[i].label ? nodes[i].label : "", NULL,
                          (unsigned)nodes[i].start_line);
            }
        }
        cbm_store_free_nodes(nodes, count);
    }
    if (store) {
        cbm_store_close(store);
    }
    free(scope);
    free(last);
    return finish(&list, found, NAMED_GRAPH, "C# or Rust", "ask trace_path with the qualified name");
}

char *cbm_same_name_in_code(const cbm_name_index_t *ix, const char *name) {
    char *scope = NULL, *last = last_part(name, &scope), *full = NULL;
    size_t size = last ? strlen(last) + (scope ? strlen(scope) : 0) + 3 : 0;
    if (size) {
        full = malloc(size);
    }
    cbm_symbol_list_t found = {0};
    cbm_sb_t list;
    cbm_sb_init(&list);
    int total = 0;
    if (full && ix) {
        snprintf(full, size, "%s%s%s", scope ? scope : "", scope ? "::" : "", last);
        if (cbm_symbol_lookup(ix, full, 0, NAMED_CODE, &found)) {
            for (int i = 0; i < found.count; i++) {
                char *shown = cbm_symbol_full_name(&found.items[i]);
                add_place(&list, i, shown ? shown : "", cbm_sym_kind_name((cbm_sym_kind_t)found.items[i].kind),
                          found.items[i].path, found.items[i].line);
                free(shown);
            }
            total = found.total;
            cbm_symbol_list_free(&found);
        }
    }
    free(full);
    free(scope);
    free(last);
    return finish(&list, total, NAMED_CODE, "C or C++", "ask find_references");
}

/* Where a note goes in the text of an answer: behind its head, before the "[exact]" of the places. Other answers have
 * it in front. */
static size_t end_of_head(const char *text) {
    if (strncmp(text, "target:", 7) != 0 && strncmp(text, "ambiguous:", 10) != 0) {
        return 0;
    }
    const char *places = strstr(text, "\n[");
    return places ? (size_t)(places - text) + 1 : strlen(text);
}

char *cbm_mcp_add_note(char *result, const char *key, char *note) {
    char *text = note ? cbm_mcp_result_text(result) : NULL;
    if (!text) {
        free(note);
        return result;
    }
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *own = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, own);
    yyjson_mut_obj_add_str(doc, own, key, note);
    char *noted = NULL;
    if (text[0] == '{') {
        yyjson_doc *answer = yyjson_read(text, strlen(text), 0);
        yyjson_mut_val *all = answer ? yyjson_val_mut_copy(doc, yyjson_doc_get_root(answer)) : NULL;
        if (all && yyjson_mut_is_obj(all)) {
            yyjson_mut_obj_add_str(doc, all, key, note);
            yyjson_mut_doc_set_root(doc, all);
            noted = cbm_mcp_doc_to_str(doc);
        }
        yyjson_doc_free(answer);
    } else {
        cbm_sb_t whole;
        cbm_sb_init(&whole);
        char *json = cbm_mcp_doc_to_str(doc), *line = json ? cbm_json_to_tree(json) : NULL;
        size_t head = end_of_head(text);
        cbm_sb_append_n(&whole, text, head);
        cbm_sb_append(&whole, line);
        cbm_sb_append(&whole, text + head);
        free(json);
        free(line);
        noted = cbm_sb_finish(&whole);
    }
    char *with_note = noted ? cbm_mcp_text_result(noted, false) : NULL;
    yyjson_mut_doc_free(doc);
    free(noted);
    free(text);
    free(note);
    if (!with_note) {
        return result;
    }
    free(result);
    return with_note;
}
