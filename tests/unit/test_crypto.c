/*
 * test_crypto.c - known-answer tests (FIPS 180-4, RFC 4231 style, zlib CRC).
 */
#include <string.h>

#include "osprey/crypto.h"
#include "osprey/uds.h"
#include "test.h"

static void sha(const char *msg, size_t len, uint8_t out[32])
{
    osp_sha256_t c;
    osp_sha256_init(&c);
    osp_sha256_update(&c, (const uint8_t *)msg, len);
    osp_sha256_final(&c, out);
}

TEST(sha256_known_answers)
{
    uint8_t d[32];
    static char a1000[1000];
    sha("abc", 3, d);
    CHECK_BYTES(d, 32, 0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40,
                0xde, 0x5d, 0xae, 0x22, 0x23, 0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a,
                0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad);
    memset(a1000, 'a', sizeof a1000);          /* crosses several 64-byte blocks */
    sha(a1000, sizeof a1000, d);
    CHECK_BYTES(d, 32, 0x41, 0xed, 0xec, 0xe4, 0x2d, 0x63, 0xe8, 0xd9, 0xbf, 0x51, 0x5a,
                0x9b, 0xa6, 0x93, 0x2e, 0x1c, 0x20, 0xcb, 0xc9, 0xf5, 0xa5, 0xd1, 0x34,
                0x64, 0x5a, 0xdb, 0x5d, 0xb1, 0xb9, 0x73, 0x7e, 0xa3);
}

TEST(hmac_sha256_known_answer)
{
    uint8_t d[32];
    const char *msg = "The quick brown fox jumps over the lazy dog";
    osp_hmac_sha256((const uint8_t *)"key", 3, (const uint8_t *)msg, strlen(msg), d);
    CHECK_BYTES(d, 32, 0xf7, 0xbc, 0x83, 0xf4, 0x30, 0x53, 0x84, 0x24, 0xb1, 0x32, 0x98,
                0xe6, 0xaa, 0x6f, 0xb1, 0x43, 0xef, 0x4d, 0x59, 0xa1, 0x49, 0x46, 0x17,
                0x59, 0x97, 0x47, 0x9d, 0xbc, 0x2d, 0x1a, 0x3c, 0xd8);
}

TEST(crc32_check_value)
{
    /* The CRC-32 "check" value of the ASCII string 123456789 */
    CHECK_EQ(osp_crc32((const uint8_t *)"123456789", 9), 0xCBF43926L);
    /* incremental == one-shot */
    CHECK_EQ(osp_crc32_update(osp_crc32((const uint8_t *)"1234", 4),
                              (const uint8_t *)"56789", 5), 0xCBF43926L);
}

TEST(security_key_matches_python_tester)
{
    /* Same vector is asserted in tester/tests/test_security.py */
    static const uint8_t seed[8] = { 0, 1, 2, 3, 4, 5, 6, 7 };
    uint8_t key[8];
    const char *secret = "osprey-demo-extended-L01";
    uds_compute_key((const uint8_t *)secret, strlen(secret), seed, key);
    CHECK_BYTES(key, 8, 0x4d, 0x85, 0xc8, 0x14, 0xaa, 0x27, 0xf2, 0xdc);
}

TEST(constant_time_compare)
{
    static const uint8_t a[4] = { 1, 2, 3, 4 };
    static const uint8_t b[4] = { 1, 2, 3, 5 };
    CHECK_EQ(osp_ct_equal(a, a, 4), 1);
    CHECK_EQ(osp_ct_equal(a, b, 4), 0);
}
