/* The tools that answer questions about C and C++ from the index of names and references, find_symbol excepted
 * (mcp_names.h). Every function returns the text for the caller, or NULL with *error; free() both. */
#ifndef CBM_MCP_CODE_H
#define CBM_MCP_CODE_H

#include "mcp/mcp_names.h"
#include "names/name_index.h"
#include "refs/refs.h"

#include <stdatomic.h>

/* Which symbol a name was taken for that several have: the next pages of an answer keep to it, whatever has changed. */
enum { CBM_REFS_CHOICES = 16 };
typedef struct {
    char *question, *full_name, *path;
    char *place; /* that was shown for it */
} cbm_refs_choice_t;
typedef struct {
    cbm_refs_choice_t items[CBM_REFS_CHOICES];
    int next;
} cbm_refs_choices_t;
void cbm_refs_choices_free(cbm_refs_choices_t *choices);

typedef struct {
    cbm_name_cache_t *cache;
    const char *project;
    const char *args;   /* JSON */
    const char *notice; /* why the index may be behind the files; NULL if it is not. Every answer shows it */
    const atomic_int *cancelled;
    uint64_t deadline;           /* GetTickCount64(), for the whole call of the tool; 0 = a minute from now */
    cbm_refs_choices_t *choices; /* or NULL */
} cbm_code_request_t;

/* ---- symbols by their exact name or place ---- */

typedef struct {
    cbm_ref_symbol_t *items; /* the best first */
    int count;               /* at most the limit */
    int total;
    void *memory;
} cbm_symbol_list_t;

/* `text`: "UWorld::Tick", "Tick", "::Tick" (only at file level), or "World.cpp:120": the symbol that stands there, else
 * the innermost one around that line. The file may be given by the last part of its path. `kinds`: bit mask of
 * cbm_sym_kind_t, 0 = all. Forward declarations of types only if there is nothing else. False when out of memory. */
bool cbm_symbol_lookup(const cbm_name_index_t *ix, const char *text, uint32_t kinds, int limit, cbm_symbol_list_t *out);
void cbm_symbol_list_free(cbm_symbol_list_t *list);
bool cbm_symbol_is_place(const char *text); /* file:line */
/* "::A<int>::f(int)" as "::A::f"; free() it. */
char *cbm_symbol_clean_name(const char *text);
/* "UWorld::Tick"; free() it. */
char *cbm_symbol_full_name(const cbm_ref_symbol_t *symbol);

/* The text of a scope of the index, with a name behind it unless that is UINT32_MAX; free() it. */
char *cbm_symbol_scope_text(const cbm_name_index_t *ix, uint32_t scope, uint32_t name);

/* ---- tools ---- */

/* find_references. *unknown: the index has no such symbol, perhaps another one does. */
char *cbm_code_references(const cbm_code_request_t *request, bool *unknown, char **error);
/* The callers and callees of a function for trace_path; *unknown as above. */
char *cbm_code_trace(const cbm_code_request_t *request, bool *unknown, char **error);
/* The C and C++ part of search_graph, always as JSON. *total: symbols found. */
char *cbm_code_search(const cbm_code_request_t *request, uint64_t *total, char **error);
/* get_code_snippet; *unknown as above. */
char *cbm_code_snippet(const cbm_code_request_t *request, bool *unknown, char **error);
/* The state of a file or folder for check_index_coverage. False if the index has nothing to say about it: no C or C++.
 */
bool cbm_code_coverage(const cbm_code_request_t *request, const char *path, bool folder, yyjson_mut_doc *doc,
                       yyjson_mut_val *item);

#endif
