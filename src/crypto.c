/*
 * crypto.c - SHA-256 (FIPS 180-4), HMAC (RFC 2104) and CRC-32.
 *
 * Written for clarity and a small footprint rather than speed: the ECU
 * hashes a handful of bytes per SecurityAccess attempt, and CRCs an image
 * once per programming session.
 */
#include "osprey/crypto.h"

#include <string.h>

static uint32_t rotr(uint32_t x, uint32_t n)
{
    return (x >> n) | (x << (32u - n));
}

static void compress(osp_sha256_t *ctx, const uint8_t *p)
{
    static const uint32_t K[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u,
        0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
        0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u,
        0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
        0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
        0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
        0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au,
        0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    };
    uint32_t w[64];
    uint32_t a;
    uint32_t b;
    uint32_t c;
    uint32_t d;
    uint32_t e;
    uint32_t f;
    uint32_t g;
    uint32_t h;
    uint32_t i;

    for (i = 0u; i < 16u; i++) {
        w[i] = ((uint32_t)p[4u * i] << 24) | ((uint32_t)p[(4u * i) + 1u] << 16) |
               ((uint32_t)p[(4u * i) + 2u] << 8) | (uint32_t)p[(4u * i) + 3u];
    }
    for (i = 16u; i < 64u; i++) {
        uint32_t s0 = rotr(w[i - 15u], 7u) ^ rotr(w[i - 15u], 18u) ^ (w[i - 15u] >> 3);
        uint32_t s1 = rotr(w[i - 2u], 17u) ^ rotr(w[i - 2u], 19u) ^ (w[i - 2u] >> 10);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }
    a = ctx->state[0]; b = ctx->state[1]; c = ctx->state[2]; d = ctx->state[3];
    e = ctx->state[4]; f = ctx->state[5]; g = ctx->state[6]; h = ctx->state[7];
    for (i = 0u; i < 64u; i++) {
        uint32_t S1 = rotr(e, 6u) ^ rotr(e, 11u) ^ rotr(e, 25u);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + K[i] + w[i];
        uint32_t S0 = rotr(a, 2u) ^ rotr(a, 13u) ^ rotr(a, 22u);
        uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + mj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += d;
    ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}

void osp_sha256_init(osp_sha256_t *ctx)
{
    static const uint32_t iv[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };
    (void)memcpy(ctx->state, iv, sizeof iv);
    ctx->total_len = 0u;
    ctx->block_len = 0u;
}

void osp_sha256_update(osp_sha256_t *ctx, const uint8_t *data, size_t len)
{
    size_t i;
    for (i = 0u; i < len; i++) {
        ctx->block[ctx->block_len] = data[i];
        ctx->block_len++;
        if (ctx->block_len == 64u) {
            compress(ctx, ctx->block);
            ctx->block_len = 0u;
        }
    }
    ctx->total_len += (uint64_t)len;
}

void osp_sha256_final(osp_sha256_t *ctx, uint8_t out[OSP_SHA256_LEN])
{
    uint64_t bits = ctx->total_len * 8u;
    uint8_t pad = 0x80u;
    uint8_t zero = 0u;
    uint8_t len_be[8];
    uint32_t i;

    osp_sha256_update(ctx, &pad, 1u);
    while (ctx->block_len != 56u) {
        osp_sha256_update(ctx, &zero, 1u);
    }
    for (i = 0u; i < 8u; i++) {
        uint32_t shift = 56u - (8u * i);
        len_be[i] = (uint8_t)(bits >> shift);
    }
    osp_sha256_update(ctx, len_be, 8u);
    for (i = 0u; i < 8u; i++) {
        out[4u * i]        = (uint8_t)(ctx->state[i] >> 24);
        out[(4u * i) + 1u] = (uint8_t)(ctx->state[i] >> 16);
        out[(4u * i) + 2u] = (uint8_t)(ctx->state[i] >> 8);
        out[(4u * i) + 3u] = (uint8_t)ctx->state[i];
    }
}

void osp_hmac_sha256(const uint8_t *key, size_t key_len,
                     const uint8_t *msg, size_t msg_len,
                     uint8_t out[OSP_SHA256_LEN])
{
    uint8_t k[64];
    uint8_t pad[64];
    uint8_t inner[OSP_SHA256_LEN];
    osp_sha256_t ctx;
    size_t i;

    (void)memset(k, 0, sizeof k);
    if (key_len > sizeof k) {
        osp_sha256_init(&ctx);
        osp_sha256_update(&ctx, key, key_len);
        osp_sha256_final(&ctx, k);
    } else {
        (void)memcpy(k, key, key_len);
    }

    for (i = 0u; i < 64u; i++) {
        pad[i] = (uint8_t)(k[i] ^ 0x36u);
    }
    osp_sha256_init(&ctx);
    osp_sha256_update(&ctx, pad, sizeof pad);
    osp_sha256_update(&ctx, msg, msg_len);
    osp_sha256_final(&ctx, inner);

    for (i = 0u; i < 64u; i++) {
        pad[i] = (uint8_t)(k[i] ^ 0x5cu);
    }
    osp_sha256_init(&ctx);
    osp_sha256_update(&ctx, pad, sizeof pad);
    osp_sha256_update(&ctx, inner, sizeof inner);
    osp_sha256_final(&ctx, out);
}

uint32_t osp_crc32_update(uint32_t crc, const uint8_t *data, size_t len)
{
    uint32_t c = ~crc;
    size_t i;
    uint32_t bit;
    for (i = 0u; i < len; i++) {
        c ^= data[i];
        for (bit = 0u; bit < 8u; bit++) {
            uint32_t mask = 0u - (c & 1u);      /* all ones if the low bit is set */
            c = (c >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~c;
}

uint32_t osp_crc32(const uint8_t *data, size_t len)
{
    return osp_crc32_update(0u, data, len);
}

int osp_ct_equal(const uint8_t *a, const uint8_t *b, size_t len)
{
    uint8_t diff = 0u;
    size_t i;
    for (i = 0u; i < len; i++) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return (diff == 0u) ? 1 : 0;
}
