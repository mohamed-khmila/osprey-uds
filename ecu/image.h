/*
 * image.h - layout of an application image as stored in ECU flash.
 *
 *   offset  size  field
 *   0       4     magic "OSPY"
 *   4       2     header format version (1)
 *   6       2     flags (reserved, 0)
 *   8       4     payload size in bytes             (little endian)
 *   12      4     CRC-32 of the payload             (little endian)
 *   16      8     software version, ASCII, NUL-padded ("1.1.0")
 *   24      4     build timestamp, Unix seconds     (little endian)
 *   28      4     CRC-32 of bytes 0..27             (little endian)
 *   32      ...   payload (the application itself)
 *
 * The bootloader trusts nothing it has not checked: the header CRC proves
 * the header is intact, the payload CRC proves every programmed byte is the
 * byte the tester meant to send. (For authenticity rather than integrity,
 * see the signed-image bootloader in the companion ironboot project.)
 */
#ifndef ECU_IMAGE_H
#define ECU_IMAGE_H

#include <stddef.h>
#include <stdint.h>

#define IMAGE_HEADER_SIZE   32u
#define IMAGE_VERSION_LEN   8u

typedef enum {
    IMAGE_OK = 0,
    IMAGE_BAD_MAGIC = 1,
    IMAGE_BAD_HEADER_CRC = 2,
    IMAGE_BAD_SIZE = 3,
    IMAGE_BAD_PAYLOAD_CRC = 4
} image_status_t;

/* Validate the image at the start of mem (len bytes of flash). On success
 * copies the version string (NUL-terminated) into version[9]. */
image_status_t image_verify(const uint8_t *mem, size_t len, char version[IMAGE_VERSION_LEN + 1u]);

/* Build an image into out (header + payload). Returns total length. */
size_t image_build(uint8_t *out, size_t cap, const char *version, uint32_t timestamp,
                   const uint8_t *payload, size_t payload_len);

#endif /* ECU_IMAGE_H */
