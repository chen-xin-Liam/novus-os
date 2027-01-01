#include "test_harness.h"
#include "nd_hash.h"
#include "internal.h"

ND_TEST(hash_fnv_empty) {
    ND_ASSERT_EQ(nd_fnv1a32((const uint8_t *)"", 0, 0), (long)0x811c9dc5u);
}

ND_TEST(hash_crc_known) {
    ND_ASSERT_EQ(nd_crc32((const uint8_t *)"123456789", 9, 0), (long)0xCBF43926u);
}

ND_TEST(hash_sha256_empty) {
    uint8_t out[32];
    static const uint8_t want[32] = {
        0xe3,0xb0,0xc4,0x42,0x98,0xfc,0x1c,0x14,0x9a,0xfb,0xf4,0xc8,0x99,0x6f,0xb9,0x24,
        0x27,0xae,0x41,0xe4,0x64,0x9b,0x93,0x4c,0xa4,0x95,0x99,0x1b,0x78,0x52,0xb8,0x55
    };
    nd_sha256((const uint8_t *)"", 0, out);
    ND_ASSERT_EQ(nd_memcmp(out, want, 32), 0);
}

ND_TEST(hash_sha256_stream_chunked) {
    uint8_t out[32], one[32];
    nd_sha256_ctx ctx;
    const uint8_t *s = (const uint8_t *)"abc";
    nd_sha256(s, 3, one);
    nd_sha256_init(&ctx);
    nd_sha256_update(&ctx, s, 1);
    nd_sha256_update(&ctx, s + 1, 1);
    nd_sha256_update(&ctx, s + 2, 1);
    nd_sha256_final(&ctx, out);
    ND_ASSERT_EQ(nd_memcmp(out, one, 32), 0);
}

ND_TEST(hash_sha256_abc) {
    uint8_t out[32];
    static const uint8_t want[32] = {
        0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
        0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad
    };
    nd_sha256((const uint8_t *)"abc", 3, out);
    ND_ASSERT_EQ(nd_memcmp(out, want, 32), 0);
}
