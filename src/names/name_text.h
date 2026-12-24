/* Places in the text of a source, as editors count them: lines from 1, and in a line UTF-16 units.
 * A byte that is no UTF-8 counts as one unit, as a character of an old code page does. */
#ifndef CBM_NAME_TEXT_H
#define CBM_NAME_TEXT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Where line `line` starts; `len` if there are not so many. */
size_t cbm_text_line(const char *text, size_t len, uint32_t line);
/* Its length without the line end. */
size_t cbm_text_line_length(const char *text, size_t len, size_t start);
/* How many units these bytes are, and how many bytes these units: at most `len`. */
uint32_t cbm_text_units(const char *text, size_t len);
size_t cbm_text_bytes(const char *text, size_t len, uint32_t units);

/* A character of a name; every one outside of ASCII is taken for one. */
static inline bool cbm_text_is_word(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || (c & 0x80);
}
/* Where the name stands in the line for the first time at or behind `from`, with no letter beside
 * it; `len` if it does not. For "operator==" also "operator ==". */
size_t cbm_text_find(const char *line, size_t len, size_t from, const char *name);

/* "(float DeltaSeconds)" behind the name of a function or macro that stands at `at`, blanks and
 * comments made one blank; NULL if no '(' follows. Cut off after some hundred bytes. free() it. */
char *cbm_text_parameters(const char *text, size_t len, size_t at);

/* The line around `at` without blanks around it, at most 400 bytes and whole characters. `*indent`:
 * how many blanks stood in front. */
const char *cbm_text_trimmed_line(const char *text, size_t len, size_t at, size_t *indent, size_t *length);

#ifdef __cplusplus
}
#endif

#endif
