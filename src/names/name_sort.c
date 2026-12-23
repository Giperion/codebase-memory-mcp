/* A merge sort for many threads, and arrays that grow in place. */
#include "names/name_internal.h"

#include "names/pool.h"

enum { SORT_CHUNK = 8192 };

typedef int (*compare_t)(const void *, const void *);

typedef struct {
    char *from, *to;
    size_t count, size, run;
    compare_t compare;
} sort_t;

static size_t smaller(size_t a, size_t b) {
    return a < b ? a : b;
}

static void sort_chunk(int i, void *ctx) {
    sort_t *s = ctx;
    size_t first = (size_t)i * s->run;
    qsort(s->from + first * s->size, smaller(s->run, s->count - first), s->size, s->compare);
}

/* Merges a[] and b[] up to `limit` elements. */
static void merge(const sort_t *s, const char *a, const char *a_end, const char *b, const char *b_end, char *to,
                  size_t limit) {
    for (; limit; limit--, to += s->size) {
        const char **best = b == b_end || (a != a_end && s->compare(a, b) <= 0) ? &a : &b;
        memcpy(to, *best, s->size);
        *best += s->size;
    }
}

/* How many elements of a[] are among the first `rank` of a[] and b[] together. */
static size_t split(const sort_t *s, const char *a, size_t a_count, const char *b, size_t b_count, size_t rank) {
    size_t low = rank > b_count ? rank - b_count : 0;
    size_t high = smaller(rank, a_count);
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        if (s->compare(a + mid * s->size, b + (rank - mid - 1) * s->size) <= 0) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    return low;
}

/* Every task writes SORT_CHUNK elements of the output, so the last merges run in parallel too. */
static void merge_chunk(int i, void *ctx) {
    sort_t *s = ctx;
    size_t first = (size_t)i * SORT_CHUNK;
    size_t pair = first / (2 * s->run) * (2 * s->run);
    const char *a = s->from + pair * s->size;
    size_t a_count = smaller(s->run, s->count - pair);
    const char *b = a + a_count * s->size;
    size_t b_count = smaller(s->run, s->count - pair - a_count);
    size_t skip_a = split(s, a, a_count, b, b_count, first - pair);
    size_t skip_b = first - pair - skip_a;
    merge(s, a + skip_a * s->size, a + a_count * s->size, b + skip_b * s->size, b + b_count * s->size,
          s->to + first * s->size, smaller(SORT_CHUNK, s->count - first));
}

bool ni_parallel_sort(void *items, size_t count, size_t size, compare_t compare) {
    if (count <= SORT_CHUNK) {
        qsort(items, count, size, compare);
        return true;
    }
    char *spare = malloc(count * size);
    if (!spare) {
        return false;
    }
    int chunks = (int)((count + SORT_CHUNK - 1) / SORT_CHUNK);
    sort_t s = {items, spare, count, size, SORT_CHUNK, compare};
    cbm_pool_for(chunks, 0, sort_chunk, &s);
    for (; s.run < count; s.run *= 2) {
        cbm_pool_for(chunks, 0, merge_chunk, &s);
        char *swap = s.from;
        s.from = s.to;
        s.to = swap;
    }
    if (s.from != items) {
        memcpy(items, s.from, count * size);
    }
    free(spare);
    return true;
}

/* ---- piles ---- */

enum { LEAST_STEP = 256 * 1024, MOST_STEP = 4 * 1024 * 1024 };
#define PILE_RESERVED (1ull << 35)

bool ni_pile_init(ni_pile_t *pile) {
    *pile = (ni_pile_t){VirtualAlloc(NULL, PILE_RESERVED, MEM_RESERVE, PAGE_READWRITE), 0, 0};
    return pile->data != NULL;
}

void *ni_pile_add(ni_pile_t *pile, uint64_t bytes) {
    uint64_t needed = pile->used + bytes;
    if (needed > pile->committed) {
        uint64_t step = pile->committed < MOST_STEP ? LEAST_STEP : MOST_STEP;
        uint64_t more = ((needed - pile->committed) / step + 1) * step;
        if (!pile->data || pile->committed + more > PILE_RESERVED ||
            !VirtualAlloc(pile->data + pile->committed, more, MEM_COMMIT, PAGE_READWRITE)) {
            return NULL;
        }
        pile->committed += more;
    }
    void *place = pile->data + pile->used;
    pile->used = needed;
    return place;
}

void ni_pile_free(ni_pile_t *pile) {
    if (pile->data) {
        VirtualFree(pile->data, 0, MEM_RELEASE);
    }
    *pile = (ni_pile_t){0};
}
