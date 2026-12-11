/*
 * osprey/crypto.h - the small amount of cryptography a diagnostic ECU needs:
 * SHA-256 / HMAC-SHA-256 for the SecurityAccess seed-key exchange, and
 * CRC-32 for verifying a downloaded application image.
 */
#ifndef OSPREY_CRYPTO_H
#define OSPREY_CRYPTO_H

#include <stddef.h>
#include <stdint.h>

#define OSP_SHA256_LEN 32u

typedef struct {
    uint32_t state[8];
    uint64_t total_len;
    uint8_t  block[64];
    size_t   block_len;
} osp_sha256_t;

void osp_sha256_init(osp_sha256_t *ctx);
void osp_sha256_update(osp_sha256_t *ctx, const uint8_t *data, size_t len);
void osp_sha256_final(osp_sha256_t *ctx, uint8_t out[OSP_SHA256_LEN]);

void osp_hmac_sha256(const uint8_t *key, size_t key_len,
                     const uint8_t *msg, size_t msg_len,
                     uint8_t out[OSP_SHA256_LEN]);

/* CRC-32 (IEEE 802.3, reflected, poly 0xEDB88320) - same as zlib.crc32. */
uint32_t osp_crc32_update(uint32_t crc, const uint8_t *data, size_t len);
uint32_t osp_crc32(const uint8_t *data, size_t len);

/* Constant-time comparison, so that a wrong key leaks no timing hint. */
int osp_ct_equal(const uint8_t *a, const uint8_t *b, size_t len);

#endif /* OSPREY_CRYPTO_H */
