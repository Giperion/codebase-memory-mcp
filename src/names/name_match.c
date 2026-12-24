#include "names/name_match.h"

#include <emmintrin.h>
#include <stdlib.h>
#include <string.h>

/* A match behind the prefix letter costs 1. */
enum { GAP_NEXT_WORD = 1, GAP_IN_WORD = 2, GAP_LATER_WORD = 3, NOT_FIRST_WORD = 2, LEVELS_BACK = 3 };

static bool is_upper(char c) {
    return c >= 'A' && c <= 'Z';
}

static bool is_lower(char c) {
    return c >= 'a' && c <= 'z';
}

static bool is_digit(char c) {
    return c >= '0' && c <= '9';
}

uint64_t cbm_name_letters(const char *text, size_t len) {
    uint64_t bits = 0;
    for (size_t i = 0; i < len; i++) {
        char c = cbm_name_lower(text[i]);
        if (is_lower(c)) {
            uint64_t bit = 1ull << (c - 'a');
            bits |= (bits & bit) << 26 | bit;
        } else if (is_digit(c)) {
            bits |= 1ull << (52 + c - '0');
        } else {
            bits |= 1ull << (c == '_' ? 62 : 63);
        }
    }
    return bits;
}

/* In UTF-8 the small letters are as long as the capitals: 0xC3 is Latin-1, 0xD0 and 0xD1 are Cyrillic. */
static void fold_wide(const char *text, size_t len, char *out) {
    memmove(out, text, len);
    for (size_t i = 0; i + 1 < len; i++) {
        uint8_t lead = (uint8_t)text[i];
        uint8_t next = (uint8_t)text[i + 1];
        if (lead == 0xC3 && next >= 0x80 && next <= 0x9E && next != 0x97) {
            out[i + 1] = (char)(next + 0x20);
        } else if (lead == 0xD0 && next >= 0x80 && next < 0xB0) {
            out[i] = (char)(next >= 0x90 && next < 0xA0 ? 0xD0 : 0xD1);
            out[i + 1] = (char)(next < 0x90 ? next + 0x10 : next < 0xA0 ? next + 0x20 : next - 0x20);
        }
        i += lead >= 0xC0;
    }
}

bool cbm_name_pattern_init(cbm_name_pattern_t *pattern, const char *text, size_t len) {
    *pattern = (cbm_name_pattern_t){.text = text, .len = (uint32_t)len, .lower = malloc(len + 1)};
    if (!pattern->lower) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        pattern->lower[i] = cbm_name_lower(text[i]);
        pattern->has_upper |= is_upper(text[i]);
        pattern->wide |= (text[i] & 0x80) != 0;
    }
    if (pattern->wide) {
        fold_wide(text, len, pattern->lower);
        for (size_t i = 0; i < len; i++) {
            pattern->has_upper |= pattern->lower[i] != text[i];
            pattern->lower[i] = cbm_name_lower(pattern->lower[i]);
        }
    }
    pattern->lower[len] = 0;
    pattern->letters = cbm_name_letters(text, len);
    return true;
}

void cbm_name_pattern_free(cbm_name_pattern_t *pattern) {
    free(pattern->lower);
    pattern->lower = NULL;
}

uint32_t cbm_name_prefix_len(const char *name, uint32_t len) {
    if (len < 3 || !is_upper(name[1]) || !memchr("FUATEISGb", name[0], 9)) {
        return 0;
    }
    for (uint32_t i = 2; i < len; i++) {
        if (is_lower(name[i])) {
            return 1;
        }
    }
    return 0; /* all capitals: a macro or an acronym */
}

static uint8_t whole_name(const cbm_name_pattern_t *p, const char *name) {
    return p->has_upper && memcmp(name, p->text, p->len) == 0 ? CBM_NM_EXACT_CASE : CBM_NM_EXACT;
}

static uint8_t abbreviation(uint32_t cost) {
    return (uint8_t)(CBM_NM_ABBREVIATION + (cost < CBM_NM_MAX_COST ? cost : CBM_NM_MAX_COST));
}

static uint8_t initials(uint32_t cost) {
    return (uint8_t)(CBM_NM_INITIALS + (cost < 9 ? cost : 9));
}

/* ---- names up to 64 characters: one bit per character ---- */

typedef struct {
    __m128i lower[4];
    uint64_t all;    /* the characters of the name */
    uint64_t starts; /* the first character of every word */
    uint64_t first;  /* where the first word can start: 0, or 1 behind a prefix letter */
    int blocks;
} name_bits_t;

static __m128i in_range(__m128i text, char from, char count) {
    __m128i offset = _mm_sub_epi8(text, _mm_set1_epi8(from));
    return _mm_cmpeq_epi8(_mm_min_epu8(offset, _mm_set1_epi8((char)(count - 1))), offset);
}

static void read_name(name_bits_t *n, const char *name, uint32_t len) {
    uint64_t upper = 0;
    uint64_t lower = 0;
    uint64_t digit = 0;
    n->blocks = (int)((len + 15) / 16);
    n->all = len == 64 ? ~0ull : (1ull << len) - 1;
    for (int i = 0; i < n->blocks; i++) {
        __m128i text = _mm_loadu_si128((const __m128i *)(name + 16 * i));
        __m128i capital = in_range(text, 'A', 26);
        upper |= (uint64_t)(uint32_t)_mm_movemask_epi8(capital) << 16 * i;
        lower |= (uint64_t)(uint32_t)_mm_movemask_epi8(in_range(text, 'a', 26)) << 16 * i;
        digit |= (uint64_t)(uint32_t)_mm_movemask_epi8(in_range(text, '0', 10)) << 16 * i;
        n->lower[i] = _mm_or_si128(text, _mm_and_si128(capital, _mm_set1_epi8(32)));
    }
    upper &= n->all;
    lower &= n->all;
    digit &= n->all;
    uint64_t starts = 1;
    starts |= upper & (~(upper << 1) | lower >> 1); /* "getWorld", and the C in "AIController" */
    starts |= lower & ~((upper | lower) << 1);
    starts |= digit & ~(digit << 1);
    n->first = 1;
    if ((upper & 2) && lower >> 2 && memchr("FUATEISGb", name[0], 9)) {
        n->first = 3;
    }
    n->starts = (starts | n->first) & n->all;
}

static uint64_t find_char(const name_bits_t *n, char c) {
    __m128i wanted = _mm_set1_epi8(c);
    uint64_t found = 0;
    for (int i = 0; i < n->blocks; i++) {
        found |= (uint64_t)(uint32_t)_mm_movemask_epi8(_mm_cmpeq_epi8(n->lower[i], wanted)) << 16 * i;
    }
    return found & n->all;
}

/* All places behind one of `from` in the same word. The addition carries through the rest of the word. */
static uint64_t rest_of_word(uint64_t from, uint64_t starts, uint64_t all) {
    uint64_t inner = all & ~starts;
    uint64_t next = from << 1 & inner;
    return (((next + inner) ^ inner) | next) & inner;
}

/* The start of the word that follows each of `from`. */
static uint64_t next_word(uint64_t from, uint64_t starts, uint64_t all) {
    uint64_t inner = all & ~starts;
    uint64_t next = from << 1;
    return ((next & inner) + inner | next) & starts;
}

static uint64_t behind_first(uint64_t from) {
    return from ? ~(from ^ (from - 1)) : 0;
}

/* The least cost of reading the pattern as an abbreviation. reached[c][i]: where the first i + 1 characters can end at
 * cost c or less. Few abbreviations cost more than 3 or 4, so go by cost. */
static uint32_t abbreviation_cost(const uint64_t *found, uint32_t count, const name_bits_t *n) {
    uint64_t reached[LEVELS_BACK + 1][64];
    for (int i = 0; i <= LEVELS_BACK; i++) {
        memset(reached[i], 0, count * sizeof(reached[i][0]));
    }
    for (uint32_t cost = found[0] & 1 ? 0 : found[0] & n->first ? 1 : NOT_FIRST_WORD; cost < CBM_NM_MAX_COST; cost++) {
        uint64_t *now = reached[cost & LEVELS_BACK];
        const uint64_t *less1 = reached[(cost - GAP_NEXT_WORD) & LEVELS_BACK];
        const uint64_t *less2 = reached[(cost - GAP_IN_WORD) & LEVELS_BACK];
        const uint64_t *less3 = reached[(cost - GAP_LATER_WORD) & LEVELS_BACK];
        uint64_t before = now[0] = found[0] & (cost >= NOT_FIRST_WORD ? n->starts : cost ? n->first : 1);
        for (uint32_t i = 1; i < count; i++) {
            uint64_t reach = before << 1;
            reach |= next_word(less1[i - 1], n->starts, n->all);
            reach |= rest_of_word(less2[i - 1], n->starts, n->all);
            reach |= behind_first(less3[i - 1]) & n->starts;
            before = now[i] = found[i] & reach;
        }
        if (before) {
            return cost;
        }
    }
    return CBM_NM_MAX_COST;
}

static uint8_t part_of_name(const cbm_name_pattern_t *p, const char *name, uint32_t len, const name_bits_t *n,
                            uint64_t at) {
    if (len == p->len) {
        return whole_name(p, name);
    }
    if (len == p->len + 1 && at & n->first & 2) {
        return CBM_NM_EXACT_NO_PREFIX;
    }
    uint64_t good = at & n->first ? at & n->first : at & n->starts;
    if (!good) {
        return CBM_NM_INSIDE;
    }
    uint64_t word_ends = (n->starts | ~n->all | find_char(n, '_')) >> p->len | 1ull << (64 - p->len);
    uint8_t penalty = at & n->first ? CBM_NM_PREFIX : CBM_NM_WORD;
    return (uint8_t)(penalty + (good & word_ends ? 0 : CBM_NM_PARTIAL_WORD));
}

/* Whether the pattern is the first characters of all words, with or without the prefix letter. */
static bool all_initials(const uint64_t *found, uint32_t count, const name_bits_t *n) {
    uint64_t starts = n->starts;
    uint32_t words = (uint32_t)__builtin_popcountll(starts);
    if (n->first == 3 && words == count + 1) {
        starts &= ~1ull;
        words--;
    }
    if (words != count || count < 2) {
        return false;
    }
    for (uint32_t i = 0; i < count && found[i] & starts & (0 - starts); i++) {
        starts &= starts - 1;
    }
    return !starts;
}

uint8_t cbm_name_match(const cbm_name_pattern_t *p, const char *name, uint32_t len) {
    if (len > 64 || p->wide) {
        return cbm_name_match_slow(p, name, len);
    }
    if (p->len > len || p->len == 0) {
        return p->len == 0 && len > 0 ? CBM_NM_EXACT : CBM_NM_NONE;
    }
    name_bits_t n;
    uint64_t found[64];
    read_name(&n, name, len);
    uint64_t part = found[0] = find_char(&n, p->lower[0]);
    uint64_t gaps = part & n.starts;
    uint64_t words = part & n.first;
    for (uint32_t i = 1; i < p->len; i++) {
        uint64_t f = found[i] = find_char(&n, p->lower[i]);
        part &= f >> i;
        words = f & (words << 1 | next_word(words, n.starts, n.all));
        gaps = f & (rest_of_word(gaps, n.starts, n.all) | (behind_first(gaps) & n.starts));
        if (!(part | gaps)) {
            return CBM_NM_NONE;
        }
    }
    uint8_t penalty = part ? part_of_name(p, name, len, &n, part) : CBM_NM_NONE;
    if (penalty <= CBM_NM_ALL_INITIALS || !gaps || (part && !words)) {
        return penalty;
    }
    if (words && all_initials(found, p->len, &n)) {
        return CBM_NM_ALL_INITIALS;
    }
    if (penalty < CBM_NM_INITIALS) {
        return penalty;
    }
    uint32_t cost = abbreviation_cost(found, p->len, &n);
    return words ? initials(cost) : abbreviation(cost);
}

/* ---- any length ---- */

enum { NO_COST = 0xFFFF };

/* A name taken apart: lower case, and for every place whether a word starts there. */
typedef struct {
    const char *name;
    char *lower;
    bool *starts;
    uint16_t *rows[2];
    uint32_t len, prefix;
} slow_name_t;

static bool starts_word(const char *s, uint32_t i, uint32_t len, uint32_t prefix) {
    if (i <= prefix) {
        return true;
    }
    if (is_upper(s[i])) {
        return !is_upper(s[i - 1]) || (i + 1 < len && is_lower(s[i + 1]));
    }
    if (is_lower(s[i])) {
        return !is_lower(s[i - 1]) && !is_upper(s[i - 1]);
    }
    return is_digit(s[i]) && !is_digit(s[i - 1]);
}

/* Every kind of match needs the characters in this order. */
static bool has_in_order(const cbm_name_pattern_t *p, const char *name, uint32_t len) {
    uint32_t i = 0;
    for (uint32_t k = 0; k < len && i < p->len; k++) {
        i += cbm_name_lower(name[k]) == p->lower[i];
    }
    return i == p->len || p->wide;
}

static uint8_t slow_part_at(const cbm_name_pattern_t *p, const slow_name_t *n, uint32_t at) {
    if (n->lower[at] != p->lower[0] || memcmp(n->lower + at, p->lower, p->len) != 0) {
        return CBM_NM_NONE;
    }
    if (at <= n->prefix && n->len == p->len + at) {
        return at == 0 ? whole_name(p, n->name) : CBM_NM_EXACT_NO_PREFIX;
    }
    if (!n->starts[at]) {
        return CBM_NM_INSIDE;
    }
    uint32_t end = at + p->len;
    bool whole_word = end == n->len || n->starts[end] || n->lower[end] == '_';
    return (uint8_t)((at <= n->prefix ? CBM_NM_PREFIX : CBM_NM_WORD) + (whole_word ? 0 : CBM_NM_PARTIAL_WORD));
}

static uint32_t least(uint32_t a, uint32_t b) {
    return a < b ? a : b;
}

/* cost[k]: the least cost of a reading whose last character stands at k. One step adds one character. */
static void slow_step(const slow_name_t *n, char c, bool words_only, const uint16_t *cost, uint16_t *next) {
    uint32_t in_word = NO_COST;   /* best end in the current word, without the last place */
    uint32_t last_word = NO_COST; /* best end in the word before */
    uint32_t earlier = NO_COST;   /* best end in the words before that */
    uint32_t last = NO_COST;
    for (uint32_t k = 0; k < n->len; k++) {
        uint32_t best = last;
        if (n->starts[k]) {
            earlier = least(earlier, last_word);
            last_word = least(in_word, last);
            in_word = NO_COST;
            best = least(best, last_word + GAP_NEXT_WORD);
            best = words_only ? best : least(best, earlier + GAP_LATER_WORD);
        } else {
            best = words_only ? best : least(best, in_word + GAP_IN_WORD);
            in_word = least(in_word, last);
        }
        next[k] = (uint16_t)(n->lower[k] == c ? least(best, NO_COST) : NO_COST);
        last = cost[k];
    }
}

static uint32_t slow_cost(const cbm_name_pattern_t *p, slow_name_t *n, bool words_only) {
    uint16_t *cost = n->rows[0];
    uint16_t *next = n->rows[1];
    for (uint32_t k = 0; k < n->len; k++) {
        bool can_start = words_only ? k <= n->prefix : n->starts[k];
        cost[k] = n->lower[k] == p->lower[0] && can_start ? (k <= n->prefix ? k : NOT_FIRST_WORD) : NO_COST;
    }
    for (uint32_t i = 1; i < p->len; i++) {
        slow_step(n, p->lower[i], words_only, cost, next);
        uint16_t *swap = cost;
        cost = next;
        next = swap;
    }
    uint32_t best = NO_COST;
    for (uint32_t k = 0; k < n->len; k++) {
        best = least(best, cost[k]);
    }
    return best;
}

static bool slow_all_initials(const cbm_name_pattern_t *p, const slow_name_t *n, uint32_t from) {
    uint32_t i = 0;
    for (uint32_t k = from; k < n->len; k++) {
        if (n->starts[k] && (i == p->len || n->lower[k] != p->lower[i++])) {
            return false;
        }
    }
    return i == p->len && i > 1;
}

static uint8_t slow_match(const cbm_name_pattern_t *p, slow_name_t *n) {
    uint8_t penalty = CBM_NM_NONE;
    for (uint32_t at = 0; at + p->len <= n->len; at++) {
        penalty = (uint8_t)least(penalty, slow_part_at(p, n, at));
    }
    if (penalty > CBM_NM_ALL_INITIALS && (slow_all_initials(p, n, 0) || slow_all_initials(p, n, n->prefix))) {
        return CBM_NM_ALL_INITIALS;
    }
    if (penalty < CBM_NM_INITIALS) {
        return penalty;
    }
    uint32_t any = slow_cost(p, n, false);
    if (any != NO_COST && slow_cost(p, n, true) != NO_COST) {
        return initials(any);
    }
    return any != NO_COST && penalty == CBM_NM_NONE ? abbreviation(any) : penalty;
}

uint8_t cbm_name_match_slow(const cbm_name_pattern_t *p, const char *name, uint32_t len) {
    if (p->len > len || p->len == 0) {
        return p->len == 0 && len > 0 ? CBM_NM_EXACT : CBM_NM_NONE;
    }
    if (!has_in_order(p, name, len)) {
        return CBM_NM_NONE;
    }
    _Alignas(uint16_t) char small[6 * 256];
    char *memory = len <= 256 ? small : malloc(6ull * len);
    if (!memory) {
        return CBM_NM_NONE;
    }
    uint16_t *rows = (uint16_t *)memory;
    slow_name_t n = {name, memory + 4 * len, (bool *)memory + 5 * len, {rows, rows + len}, len, 0};
    n.prefix = cbm_name_prefix_len(name, len);
    memcpy(n.lower, name, len);
    if (p->wide) {
        fold_wide(name, len, n.lower);
    }
    for (uint32_t i = 0; i < len; i++) {
        n.lower[i] = cbm_name_lower(n.lower[i]);
        n.starts[i] = starts_word(name, i, len, n.prefix);
    }
    uint8_t penalty = slow_match(p, &n);
    if (memory != small) {
        free(memory);
    }
    return penalty;
}

static bool stands_at(const cbm_name_pattern_t *p, const char *name, uint32_t at) {
    for (uint32_t i = 0; i < p->len; i++) {
        if (cbm_name_lower(name[at + i]) != p->lower[i]) {
            return false;
        }
    }
    return true;
}

bool cbm_name_has_part(const cbm_name_pattern_t *p, cbm_name_anchor_t anchor, const char *name, uint32_t len) {
    if (p->len > len) {
        return false;
    }
    if (p->wide) {
        char *folded = malloc(len);
        cbm_name_pattern_t plain = *p;
        plain.wide = false;
        if (folded) {
            fold_wide(name, len, folded);
        }
        bool found = folded && cbm_name_has_part(&plain, anchor, folded, len);
        free(folded);
        return found;
    }
    uint32_t last = len - p->len;
    if (anchor.at_start || anchor.at_end) {
        return (!anchor.at_start || stands_at(p, name, 0)) && (!anchor.at_end || stands_at(p, name, last));
    }
    for (uint32_t i = 0; i <= last; i++) {
        if (stands_at(p, name, i)) {
            return true;
        }
    }
    return false;
}

cbm_name_anchor_t cbm_name_take_anchor(const char **text, size_t *len) {
    cbm_name_anchor_t anchor = {false, false};
    if (*len > 1 && (*text)[0] == '.' && (*text)[1] != '.') {
        anchor.at_start = true;
        ++*text;
        --*len;
    }
    if (*len > 1 && (*text)[*len - 1] == '.' && (*text)[*len - 2] != '.') {
        anchor.at_end = true;
        --*len;
    }
    return anchor;
}
