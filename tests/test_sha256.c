/*
 * test_sha256.c — published vectors, and the SHA-NI path against the portable one.
 */
#include "test_framework.h"
#include "foundation/sha256.h"

#include <stdint.h>

static const char MILLION_A[] = "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0";

/* Hash len bytes fed in chunk-sized pieces (0 = one update). */
static void chunked_hex(const uint8_t *data, size_t len, size_t chunk,
                        char out[CBM_SHA256_HEX_LEN + 1]) {
    cbm_sha256_ctx ctx;
    cbm_sha256_init(&ctx);
    size_t step = chunk == 0 ? len : chunk;
    for (size_t off = 0; off < len; off += step) {
        cbm_sha256_update(&ctx, data + off, len - off < step ? len - off : step);
    }
    uint8_t digest[CBM_SHA256_DIGEST_LEN];
    cbm_sha256_final(&ctx, digest);
    for (int i = 0; i < CBM_SHA256_DIGEST_LEN; i++) {
        snprintf(out + i * 2, 3, "%02x", digest[i]);
    }
}

/* FIPS 180-4: no input, one block, and padding that needs a second block. */
TEST(sha256_known_vectors) {
    char hex[CBM_SHA256_HEX_LEN + 1];
    cbm_sha256_hex("", 0, hex);
    ASSERT_STR_EQ(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    cbm_sha256_hex("abc", 3, hex);
    ASSERT_STR_EQ(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    cbm_sha256_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 56, hex);
    ASSERT_STR_EQ(hex, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    PASS();
}

/* #2441: SHA-NI must agree with the portable code at every length around the block
 * and padding boundaries, however the input is split. */
TEST(sha256_hardware_matches_portable) {
    enum { MAX_LEN = (1 << 20) + 13, SMALL = 300 };
    static const size_t big[] = {4096, 65535, 65536, 65537, MAX_LEN};
    static const size_t chunks[] = {0, 1, 3, 55, 63, 64, 65, 1000};
    uint8_t *data = malloc(MAX_LEN);
    ASSERT_NOT_NULL(data);
    uint32_t x = 0x2441u;
    for (size_t i = 0; i < MAX_LEN; i++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        data[i] = (uint8_t)x;
    }
    char hw[CBM_SHA256_HEX_LEN + 1];
    char portable[CBM_SHA256_HEX_LEN + 1];
    for (size_t n = 0; n < SMALL + sizeof(big) / sizeof(big[0]); n++) {
        size_t len = n < SMALL ? n : big[n - SMALL];
        for (size_t c = 0; c < sizeof(chunks) / sizeof(chunks[0]); c++) {
            if (len > 70000 && chunks[c] != 0 && chunks[c] < 64) {
                continue; /* costs time, covers nothing new */
            }
            chunked_hex(data, len, chunks[c], hw);
            cbm_sha256_force_portable_for_testing(true);
            chunked_hex(data, len, chunks[c], portable);
            cbm_sha256_force_portable_for_testing(false);
            ASSERT_STR_EQ(hw, portable);
        }
    }
    memset(data, 'a', 1000000);
    chunked_hex(data, 1000000, 0, hw);
    cbm_sha256_force_portable_for_testing(true);
    chunked_hex(data, 1000000, 0, portable);
    cbm_sha256_force_portable_for_testing(false);
    ASSERT_STR_EQ(hw, MILLION_A);
    ASSERT_STR_EQ(portable, MILLION_A);
    free(data);
    PASS();
}

SUITE(sha256) {
    RUN_TEST(sha256_known_vectors);
    RUN_TEST(sha256_hardware_matches_portable);
}
