/*
 * test_ecu.c - the flash-programming sequence end to end, the bootloader
 * check, and the corner cases of RequestDownload/TransferData.
 */
#include <string.h>

#include "ecu_fixture.h"
#include "image.h"
#include "osprey/uds.h"
#include "test.h"

static uint8_t image[24 * 1024];
static size_t image_len;

static void make_image(const char *version)
{
    static uint8_t payload[24 * 1024 - IMAGE_HEADER_SIZE];
    size_t i;
    for (i = 0; i < sizeof payload; i++) {
        payload[i] = (uint8_t)(i ^ (i >> 8));
    }
    image_len = image_build(image, sizeof image, version, 1767225600u, payload, sizeof payload);
}

/* Erase the application region and wait for the pending answer. */
static void erase_all(void)
{
    REQ(0x31, 0x01, 0xFF, 0x00);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x31, 0x78);       /* responsePending */
    late_count = 0;
    advance(16 * ECU_ERASE_MS_PER_SECTOR + 10);
    CHECK_EQ(late_count, 2);                           /* one repeated 0x78, then done */
    CHECK_BYTES(late, late_len, 0x71, 0x01, 0xFF, 0x00, 0x00);
}

static void download(const uint8_t *data, size_t len, uint32_t addr)
{
    uint8_t req[0x402];
    size_t off = 0;
    uint8_t bsc = 1;
    uint8_t rd[11] = { 0x34, 0x00, 0x44 };
    rd[3] = (uint8_t)(addr >> 24); rd[4] = (uint8_t)(addr >> 16);
    rd[5] = (uint8_t)(addr >> 8);  rd[6] = (uint8_t)addr;
    rd[7] = (uint8_t)(len >> 24);  rd[8] = (uint8_t)(len >> 16);
    rd[9] = (uint8_t)(len >> 8);   rd[10] = (uint8_t)len;
    (void)request(rd, sizeof rd, false);
    CHECK_BYTES(rsp, rsp_len, 0x74, 0x20, 0x04, 0x02);  /* max block 1026 */
    while (off < len) {
        size_t n = len - off > 1024 ? 1024 : len - off;
        req[0] = 0x36;
        req[1] = bsc;
        memcpy(&req[2], &data[off], n);
        (void)request(req, n + 2, false);
        CHECK_BYTES(rsp, rsp_len, 0x76, bsc);
        off += n;
        bsc++;
    }
    REQ(0x37);
    CHECK_BYTES(rsp, rsp_len, 0x77);
}

TEST(ecu_boots_factory_image)
{
    ecu_fixture_reset();
    CHECK(g_ecu.app_running);
    CHECK(strcmp(g_ecu.sw_version, "1.0.0") == 0);
}

TEST(ecu_full_reprogramming_sequence)
{
    ecu_fixture_reset();
    make_image("1.1.0");

    /* pre-programming, in the extended session */
    REQ(0x10, 0x03);
    REQ(0x85, 0x82);                                   /* DTC setting off, no reply */
    CHECK_EQ(rsp_len, 0);
    REQ(0x28, 0x83, 0x01);                             /* silence normal messages */
    CHECK_EQ(rsp_len, 0);

    unlock_programming();
    REQ(0x2E, 0xF1, 0x5B, 0x26, 0x12, 0x11, 'T', 'S', 'T', '0', '0', '1');
    CHECK_BYTES(rsp, rsp_len, 0x6E, 0xF1, 0x5B);       /* fingerprint */

    erase_all();
    download(image, image_len, ECU_FLASH_BASE);

    REQ(0x31, 0x01, 0xFF, 0x01);
    CHECK_BYTES(rsp, rsp_len, 0x71, 0x01, 0xFF, 0x01, 0x00);   /* image correct */

    REQ(0x11, 0x01);
    CHECK_BYTES(rsp, rsp_len, 0x51, 0x01);
    CHECK(g_ecu.app_running);
    CHECK(strcmp(g_ecu.sw_version, "1.1.0") == 0);
    CHECK_EQ(g_ecu.uds.session, UDS_SESSION_DEFAULT);
    REQ(0x22, 0xF1, 0x95);
    CHECK_BYTES(rsp, rsp_len, 0x62, 0xF1, 0x95, '1', '.', '1', '.', '0', ' ', ' ', ' ');
    REQ(0x22, 0xF1, 0x5B);
    CHECK_BYTES(rsp, 6, 0x62, 0xF1, 0x5B, 0x26, 0x12, 0x11);
}

TEST(ecu_interrupted_flash_boots_into_bootloader)
{
    ecu_fixture_reset();
    make_image("1.1.0");
    unlock_programming();
    erase_all();
    REQ(0x11, 0x01);                                   /* power lost mid-update */
    CHECK(!g_ecu.app_running);
    CHECK(strcmp(g_ecu.sw_version, "BOOT") == 0);
    REQ(0x22, 0xF4, 0x0C);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x22, 0x22);       /* no live data in boot */
    REQ(0x19, 0x02, 0x08);                             /* P0601 confirmed */
    CHECK_BYTES(rsp, rsp_len, 0x59, 0x02, 0xFF, 0x06, 0x01, 0x00, 0xAF);

    /* The bootloader can still be reprogrammed: recovery path. */
    unlock_programming();
    erase_all();
    download(image, image_len, ECU_FLASH_BASE);
    REQ(0x31, 0x01, 0xFF, 0x01);
    CHECK_BYTES(rsp, rsp_len, 0x71, 0x01, 0xFF, 0x01, 0x00);
    REQ(0x11, 0x01);
    CHECK(g_ecu.app_running);
}

TEST(ecu_corrupted_image_fails_dependency_check)
{
    ecu_fixture_reset();
    make_image("1.1.0");
    image[5000] ^= 0x01;                               /* one flipped bit */
    unlock_programming();
    erase_all();
    download(image, image_len, ECU_FLASH_BASE);
    REQ(0x31, 0x01, 0xFF, 0x01);
    CHECK_BYTES(rsp, rsp_len, 0x71, 0x01, 0xFF, 0x01, IMAGE_BAD_PAYLOAD_CRC);
    REQ(0x11, 0x01);
    CHECK(!g_ecu.app_running);
}

TEST(ecu_download_requires_erase_and_security)
{
    ecu_fixture_reset();
    REQ(0x10, 0x03);
    REQ(0x10, 0x02);
    REQ(0x34, 0x00, 0x44, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x34, 0x33);       /* locked */
    REQ(0x31, 0x01, 0xFF, 0x00);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x31, 0x33);
    unlock_programming();
    REQ(0x34, 0x00, 0x44, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x34, 0x22);       /* not erased */
}

TEST(ecu_download_range_and_format_checks)
{
    ecu_fixture_reset();
    unlock_programming();
    erase_all();
    REQ(0x34, 0x00, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x34, 0x31);       /* below the region */
    REQ(0x34, 0x00, 0x44, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x01);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x34, 0x31);       /* one byte too long */
    REQ(0x34, 0x11, 0x44, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x34, 0x31);       /* compressed: unsupported */
    REQ(0x34, 0x00, 0x44, 0x00, 0x01, 0x00);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x34, 0x13);
    REQ(0x36, 0x01, 0xAA);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x36, 0x24);       /* no download active */
    REQ(0x37);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x37, 0x24);
}

TEST(ecu_transfer_data_sequence_counter_rules)
{
    ecu_fixture_reset();
    unlock_programming();
    erase_all();
    REQ(0x34, 0x00, 0x44, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04);
    REQ(0x36, 0x02, 0x11);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x36, 0x73);       /* must start at 1 */
    REQ(0x36, 0x01, 0x11, 0x22);
    CHECK_BYTES(rsp, rsp_len, 0x76, 0x01);
    REQ(0x36, 0x01, 0x11, 0x22);                       /* repeat: acked, not re-written */
    CHECK_BYTES(rsp, rsp_len, 0x76, 0x01);
    REQ(0x37);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x37, 0x24);       /* only 2 of 4 bytes */
    REQ(0x36, 0x02, 0x33, 0x44, 0x55);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x36, 0x71);       /* would exceed the size */
    REQ(0x36, 0x02, 0x33, 0x44);
    CHECK_BYTES(rsp, rsp_len, 0x76, 0x02);
    REQ(0x37);
    CHECK_BYTES(rsp, rsp_len, 0x77);
    CHECK_BYTES(&g_nvm.flash[0], 4, 0x11, 0x22, 0x33, 0x44);
}

TEST(ecu_flash_refuses_zero_to_one_transition)
{
    ecu_fixture_reset();
    unlock_programming();
    REQ(0x31, 0x01, 0xFF, 0x00, 0x44, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00);
    advance(ECU_ERASE_MS_PER_SECTOR + 5);              /* erase sector 0 only */
    CHECK_BYTES(late, late_len, 0x71, 0x01, 0xFF, 0x00, 0x00);
    REQ(0x34, 0x00, 0x44, 0x00, 0x01, 0x00, 0x10, 0x00, 0x00, 0x00, 0x02);
    CHECK_EQ(rsp[0], 0x74);
    g_nvm.flash[0x10] = 0x00;                          /* a bit that "stuck" at 0 */
    REQ(0x36, 0x01, 0xFF, 0xFF);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x36, 0x72);       /* generalProgrammingFailure */
}

TEST(ecu_busy_while_erasing)
{
    ecu_fixture_reset();
    unlock_programming();
    REQ(0x31, 0x01, 0xFF, 0x00);
    REQ(0x3E, 0x00);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x3E, 0x21);       /* busyRepeatRequest */
    advance(16 * ECU_ERASE_MS_PER_SECTOR + 10);
    REQ(0x3E, 0x00);
    CHECK_BYTES(rsp, rsp_len, 0x7E, 0x00);
}

TEST(ecu_reset_closes_operation_cycle)
{
    ecu_fixture_reset();
    REQ(0x10, 0x03);
    REQ(0x2E, 0xFD, 0x00, 0x02);                       /* low voltage: two-trip DTC */
    advance(2000);
    REQ(0x19, 0x02, 0x04);
    CHECK_BYTES(rsp, rsp_len, 0x59, 0x02, 0xFF, 0x05, 0x62, 0x00, 0x27);  /* pending only */
    REQ(0x11, 0x01);                                   /* ignition cycle */
    REQ(0x10, 0x03);
    REQ(0x2E, 0xFD, 0x00, 0x02);
    advance(2000);
    REQ(0x19, 0x02, 0x08);
    CHECK_BYTES(rsp, rsp_len, 0x59, 0x02, 0xFF, 0x05, 0x62, 0x00, 0x2F);  /* confirmed */
}

TEST(image_verify_detects_each_failure)
{
    char v[9];
    make_image("2.0.0");
    CHECK_EQ(image_verify(image, image_len, v), IMAGE_OK);
    CHECK(strcmp(v, "2.0.0") == 0);
    image[0] = 'X';
    CHECK_EQ(image_verify(image, image_len, v), IMAGE_BAD_MAGIC);
    make_image("2.0.0");
    image[17] ^= 1;
    CHECK_EQ(image_verify(image, image_len, v), IMAGE_BAD_HEADER_CRC);
    make_image("2.0.0");
    CHECK_EQ(image_verify(image, 100, v), IMAGE_BAD_SIZE);
}
