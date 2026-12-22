/* How well one fragment matches one name. The result is a penalty: 0 is best, CBM_NM_NONE means no match.
 *
 * A fragment matches a name if it is a part of it, or if it is an abbreviation: its characters appear in the name in
 * order, the first one at the start of a word, and after every gap the next one stands at the start of a later word or
 * further on in the word already entered. "gtwrld" is G(e)t W(o)rld; "tick" is not s(t)at(i)(c) (k)ey. */
#ifndef CBM_NAME_MATCH_H
#define CBM_NAME_MATCH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    CBM_NM_EXACT_CASE = 0, /* same letters, same case; only told apart if the fragment has a capital */
    CBM_NM_EXACT = 1,
    CBM_NM_EXACT_NO_PREFIX = 4, /* "world" for UWorld */
    CBM_NM_PREFIX = 10,         /* also right behind the prefix letter */
    CBM_NM_ALL_INITIALS = 13, /* the first character of every word: "gw" for GetWorld, "tgi" for FTaskGraphInterface */
    CBM_NM_WORD = 20,         /* starts at a word */
    CBM_NM_PARTIAL_WORD = 2,  /* added to PREFIX and WORD when the match ends inside a word */
    CBM_NM_INITIALS = 30,     /* an abbreviation of the first words without a gap inside a word: "getwor" */
    CBM_NM_INSIDE = 40,       /* any other part of the name */
    CBM_NM_ABBREVIATION = 60, /* plus a cost per gap */
    CBM_NM_MAX_COST = 24,
    CBM_NM_NONE = 255
};

enum { CBM_NM_READABLE = 64 }; /* bytes that must be readable from the start of a name, whatever its length */

typedef struct {
    const char *text; /* as typed; not owned */
    char *lower;      /* owned */
    uint32_t len;
    uint64_t letters; /* cbm_name_letters() of the text */
    bool has_upper;
} cbm_name_pattern_t;

bool cbm_name_pattern_init(cbm_name_pattern_t *pattern, const char *text, size_t len);
void cbm_name_pattern_free(cbm_name_pattern_t *pattern);

/* Which characters a name has: 26 letters, 26 letters occurring at least twice, 10 digits, '_', anything else. A name
 * can only match a pattern whose bits are a subset of its own. */
uint64_t cbm_name_letters(const char *text, size_t len);

uint8_t cbm_name_match(const cbm_name_pattern_t *pattern, const char *name, uint32_t len);
/* The same by the book, character by character: used for names over 64 characters and to test the fast one. */
uint8_t cbm_name_match_slow(const cbm_name_pattern_t *pattern, const char *name, uint32_t len);

/* 1 if the name starts with an Unreal prefix letter (FName, bIsSet), else 0. */
uint32_t cbm_name_prefix_len(const char *name, uint32_t len);

static inline char cbm_name_lower(char c) {
    return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c;
}

#endif
