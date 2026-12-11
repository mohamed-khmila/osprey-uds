/*
 * image.c - application image header: verification and construction.
 */
#include "image.h"

#include <string.h>

#include "osprey/crypto.h"

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

image_status_t image_verify(const uint8_t *mem, size_t len, char version[IMAGE_VERSION_LEN + 1u])
{
    uint32_t size;
    image_status_t st = IMAGE_OK;

    if ((len < IMAGE_HEADER_SIZE) || (memcmp(mem, "OSPY", 4u) != 0)) {
        st = IMAGE_BAD_MAGIC;
    } else if (osp_crc32(mem, 28u) != rd32(&mem[28])) {
        st = IMAGE_BAD_HEADER_CRC;
    } else {
        size = rd32(&mem[8]);
        if ((size == 0u) || (size > (len - IMAGE_HEADER_SIZE))) {
            st = IMAGE_BAD_SIZE;
        } else if (osp_crc32(&mem[IMAGE_HEADER_SIZE], size) != rd32(&mem[12])) {
            st = IMAGE_BAD_PAYLOAD_CRC;
        } else {
            (void)memcpy(version, &mem[16], IMAGE_VERSION_LEN);
            version[IMAGE_VERSION_LEN] = '\0';
        }
    }
    return st;
}

size_t image_build(uint8_t *out, size_t cap, const char *version, uint32_t timestamp,
                   const uint8_t *payload, size_t payload_len)
{
    size_t total = IMAGE_HEADER_SIZE + payload_len;
    size_t vlen;
    if (total > cap) {
        return 0u;
    }
    (void)memset(out, 0, IMAGE_HEADER_SIZE);
    (void)memcpy(out, "OSPY", 4u);
    out[4] = 1u;
    wr32(&out[8], (uint32_t)payload_len);
    wr32(&out[12], osp_crc32(payload, payload_len));
    vlen = strlen(version);
    if (vlen > IMAGE_VERSION_LEN) {
        vlen = IMAGE_VERSION_LEN;
    }
    (void)memcpy(&out[16], version, vlen);
    wr32(&out[24], timestamp);
    wr32(&out[28], osp_crc32(out, 28u));
    (void)memcpy(&out[IMAGE_HEADER_SIZE], payload, payload_len);
    return total;
}
