/* One name can be something in C or C++ and something else in C# or Rust. The two halves of the index do not know each
 * other, so an answer from one of them says what the other one has. */
#ifndef CBM_MCP_SAME_NAME_H
#define CBM_MCP_SAME_NAME_H

#include "names/name_index.h"

/* `name` as it was asked for: "A::f", "A.f" or "f". NULL if there is nothing of this name; free() it. */
char *cbm_same_name_in_graph(const char *db_path, const char *project, const char *name);
char *cbm_same_name_in_code(const cbm_name_index_t *ix, const char *name);

/* Puts the note into the head of the text of a tool result, or into the object if the text is JSON. Frees both and
 * returns the new result; without a note the old one. */
char *cbm_mcp_add_note(char *result, const char *key, char *note);

#endif
