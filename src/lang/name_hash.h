/* The hash of a name, the same in the token sink and in the index. */
#ifndef CBM_NAME_HASH_H
#define CBM_NAME_HASH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

static inline uint64_t cbm_hash_mix(uint64_t a, uint64_t b) {
    unsigned __int128 product = (unsigned __int128)a * b;
    return (uint64_t)product ^ (uint64_t)(product >> 64);
}

/* The first bytes of p[0 .. len), 8 at most. */
static inline uint64_t cbm_hash_load(const char *p, size_t len, bool padded) {
    uint64_t part = 0;
    if (padded) {
        memcpy(&part, p, 8);
        return len < 8 ? part & ((1ull << (len * 8)) - 1) : part;
    }
    memcpy(&part, p, len < 8 ? len : 8);
    return part;
}

/* `padded`: 16 bytes behind the name are readable; that is faster. */
static inline uint64_t cbm_name_hash(const char *text, size_t len, bool padded) {
    uint64_t hash = 0x9E3779B97F4A7C15ull ^ len;
    for (; len > 16; text += 16, len -= 16) {
        hash = cbm_hash_mix(cbm_hash_load(text, 8, true) ^ hash, cbm_hash_load(text + 8, 8, true) ^ 0xA0761D6478BD642Full);
    }
    uint64_t first = cbm_hash_load(text, len, padded);
    uint64_t second = len > 8 ? cbm_hash_load(text + 8, len - 8, padded) : 0;
    hash = cbm_hash_mix(first ^ hash, second ^ 0xE7037ED1A0B428DBull);
    return hash ? hash : 1;
}

#endif
