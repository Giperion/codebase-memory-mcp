/* Vector primitives of the C/C++ scanner. Included once by each build of the core (cpp_avx2.c, cpp_sse2.c). Every
 * function looks at 32 bytes at a time, which the zero bytes behind the source always allow. */

enum { STRIDE = 32 };

/* Characters at which skipping has to stop. */
typedef enum { STOP_BRACES, STOP_PARENS, STOP_SQUARES, STOP_COUNT } stop_set_t;

#ifdef CPP_AVX2

typedef __m256i block_t;

static inline block_t load_block(const char *p) {
    return _mm256_loadu_si256((const __m256i *)(const void *)p);
}
static inline uint32_t equal_mask(block_t v, char c) {
    return (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, _mm256_set1_epi8(c)));
}
/* Bytes from `from` on, `count` values, as unsigned numbers. */
static inline block_t in_range(block_t v, char from, char count) {
    block_t offset = _mm256_sub_epi8(v, _mm256_set1_epi8(from));
    return _mm256_cmpeq_epi8(_mm256_min_epu8(offset, _mm256_set1_epi8((char)(count - 1))), offset);
}
static inline uint32_t range_mask(block_t v, char from, char count) {
    return (uint32_t)_mm256_movemask_epi8(in_range(v, from, count));
}
static inline block_t either(block_t a, block_t b) {
    return _mm256_or_si256(a, b);
}
static inline uint32_t to_mask(block_t v) {
    return (uint32_t)_mm256_movemask_epi8(v);
}
static inline block_t equal_block(block_t v, char c) {
    return _mm256_cmpeq_epi8(v, _mm256_set1_epi8(c));
}
static inline block_t to_lower(block_t v) {
    return _mm256_or_si256(v, _mm256_set1_epi8(0x20));
}
static inline uint32_t high_mask(block_t v) {
    return (uint32_t)_mm256_movemask_epi8(v);
}

/* One bit per high nibble; a character is in the set if its low nibble has the bit of its high nibble. */
#define PAIR16(...) __VA_ARGS__, __VA_ARGS__
static inline uint32_t stop_mask(const char *p, stop_set_t set) {
    /* high nibble 2: 1, 3: 2, 5: 4, 7: 8 */
    static const uint8_t high[32]
        __attribute__((aligned(32))) = {PAIR16(0, 0, 1, 2, 0, 4, 0, 8, 0, 0, 0, 0, 0, 0, 0, 0)};
    /* " # ' / { }        and ( ) ;        or [ ] ; */
    static const uint8_t low[STOP_COUNT][32]
        __attribute__((aligned(32))) = {{PAIR16(0, 0, 1, 1, 0, 0, 0, 1, 0, 0, 0, 8, 0, 8, 0, 1)},
                                        {PAIR16(0, 0, 1, 1, 0, 0, 0, 1, 1, 1, 0, 8 | 2, 0, 8, 0, 1)},
                                        {PAIR16(0, 0, 1, 1, 0, 0, 0, 1, 0, 0, 0, 8 | 4 | 2, 0, 8 | 4, 0, 1)}};
    block_t v = load_block(p);
    block_t nibble = _mm256_set1_epi8(0x0F);
    block_t lo = _mm256_shuffle_epi8(_mm256_load_si256((const __m256i *)(const void *)low[set]), v);
    block_t hi = _mm256_shuffle_epi8(_mm256_load_si256((const __m256i *)(const void *)high),
                                     _mm256_and_si256(_mm256_srli_epi16(v, 4), nibble));
    block_t none = _mm256_cmpeq_epi8(_mm256_and_si256(lo, hi), _mm256_setzero_si256());
    return ~(uint32_t)_mm256_movemask_epi8(none);
}

#else

typedef struct {
    __m128i a, b;
} block_t;

static inline block_t load_block(const char *p) {
    block_t v = {_mm_loadu_si128((const __m128i *)(const void *)p),
                 _mm_loadu_si128((const __m128i *)(const void *)(p + 16))};
    return v;
}
static inline uint32_t to_mask(block_t v) {
    return (uint32_t)_mm_movemask_epi8(v.a) | ((uint32_t)_mm_movemask_epi8(v.b) << 16);
}
static inline block_t equal_block(block_t v, char c) {
    __m128i k = _mm_set1_epi8(c);
    block_t r = {_mm_cmpeq_epi8(v.a, k), _mm_cmpeq_epi8(v.b, k)};
    return r;
}
static inline uint32_t equal_mask(block_t v, char c) {
    return to_mask(equal_block(v, c));
}
static inline block_t in_range(block_t v, char from, char count) {
    __m128i k = _mm_set1_epi8(from);
    __m128i n = _mm_set1_epi8((char)(count - 1));
    __m128i a = _mm_sub_epi8(v.a, k);
    __m128i b = _mm_sub_epi8(v.b, k);
    block_t r = {_mm_cmpeq_epi8(_mm_min_epu8(a, n), a), _mm_cmpeq_epi8(_mm_min_epu8(b, n), b)};
    return r;
}
static inline uint32_t range_mask(block_t v, char from, char count) {
    return to_mask(in_range(v, from, count));
}
static inline block_t either(block_t a, block_t b) {
    block_t r = {_mm_or_si128(a.a, b.a), _mm_or_si128(a.b, b.b)};
    return r;
}
static inline block_t to_lower(block_t v) {
    __m128i k = _mm_set1_epi8(0x20);
    block_t r = {_mm_or_si128(v.a, k), _mm_or_si128(v.b, k)};
    return r;
}
static inline uint32_t high_mask(block_t v) {
    return to_mask(v);
}
static inline uint32_t stop_mask(const char *p, stop_set_t set) {
    block_t v = load_block(p);
    /* '"' and '#' differ in the lowest bit only; so do '[' and '{', ']' and '}' in bit 5. */
    block_t m = either(in_range(v, '"', 2), either(equal_block(v, '\''), equal_block(v, '/')));
    m = either(m, either(equal_block(v, '{'), equal_block(v, '}')));
    if (set == STOP_PARENS) {
        m = either(m, either(in_range(v, '(', 2), equal_block(v, ';')));
    } else if (set == STOP_SQUARES) {
        m = either(m, either(either(equal_block(v, '['), equal_block(v, ']')), equal_block(v, ';')));
    }
    return to_mask(m);
}

#endif

static inline uint32_t first_bit(uint32_t mask) {
    return (uint32_t)__builtin_ctz(mask);
}
static inline uint32_t below(uint32_t bits) {
    return bits < 32 ? (1u << bits) - 1 : ~0u;
}

/* Letters, digits, '_', '$' and every byte of a multi-byte UTF-8 character. */
static inline uint32_t name_mask(block_t v) {
    block_t letters = in_range(to_lower(v), 'a', 26);
    block_t others = either(in_range(v, '0', 10), either(equal_block(v, '_'), equal_block(v, '$')));
    return to_mask(either(letters, others)) | high_mask(v);
}
static inline uint32_t blank_mask(block_t v) {
    return range_mask(v, 0, ' ' + 1);
}

static inline bool is_blank(char c) {
    return (unsigned char)c <= ' ';
}
static inline bool is_digit(char c) {
    return c >= '0' && c <= '9';
}
static inline bool is_upper(char c) {
    return c >= 'A' && c <= 'Z';
}
static inline bool is_lower(char c) {
    return c >= 'a' && c <= 'z';
}
static inline bool is_name_char(char c) {
    return is_upper(c) || is_lower(c) || is_digit(c) || c == '_' || c == '$' || (c & 0x80);
}
static inline bool is_name_start(char c) {
    return is_name_char(c) && !is_digit(c);
}

/* The first occurrence of `c` in [p, end), or end. */
static const char *find_char(const char *p, const char *end, char c) {
    for (; p < end; p += STRIDE) {
        uint32_t m = equal_mask(load_block(p), c);
        if (m) {
            p += first_bit(m);
            return p < end ? p : end;
        }
    }
    return end;
}

static const char *name_end(const char *p, const char *end) {
    for (; p < end; p += STRIDE) {
        uint32_t m = ~name_mask(load_block(p));
        if (m) {
            p += first_bit(m);
            return p < end ? p : end;
        }
    }
    return end;
}

static uint32_t count_lines(const char *from, const char *to) {
    uint32_t lines = 0;
    for (; to - from >= STRIDE; from += STRIDE) {
        lines += (uint32_t)__builtin_popcount(equal_mask(load_block(from), '\n'));
    }
    return lines + (uint32_t)__builtin_popcount(equal_mask(load_block(from), '\n') & below((uint32_t)(to - from)));
}
