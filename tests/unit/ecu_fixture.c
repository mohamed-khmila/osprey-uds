/*
 * ecu_fixture.c - see ecu_fixture.h.
 */
#include "ecu_fixture.h"

#include <string.h>

#include "osprey/uds.h"
#include "test.h"

ecu_t g_ecu;
ecu_nvm_t g_nvm;
uint8_t rsp[4096];
size_t rsp_len;
uint8_t late[4096];
size_t late_len;
int late_count;
uint32_t g_now;

static uint8_t g_seed_counter;

/* Predictable "random" seeds so failures are reproducible. */
static void test_random(void *ctx, uint8_t *buf, size_t len)
{
    size_t i;
    (void)ctx;
    for (i = 0; i < len; i++) {
        buf[i] = (uint8_t)(g_seed_counter + i * 17u);
    }
    g_seed_counter++;
}

void ecu_fixture_reset(void)
{
    g_now = 1000;
    g_seed_counter = 1;
    late_len = 0;
    late_count = 0;
    memset(&g_nvm, 0, sizeof g_nvm);           /* -> factory data on init */
    ecu_init(&g_ecu, &g_nvm, test_random, NULL, g_now);
}

size_t request(const uint8_t *req, size_t len, bool functional)
{
    rsp_len = ecu_on_request(&g_ecu, req, len, functional, g_now, rsp, sizeof rsp);
    (void)ecu_handle_reset(&g_ecu, g_now);
    return rsp_len;
}

void advance(uint32_t ms)
{
    uint32_t i;
    uint8_t buf[4096];
    for (i = 0; i < ms; i++) {
        size_t n;
        g_now++;
        n = ecu_tick(&g_ecu, g_now, buf, sizeof buf);
        if (n != 0u) {
            memcpy(late, buf, n);
            late_len = n;
            late_count++;
        }
    }
}

static void unlock(uint8_t level, const uint8_t *secret, size_t secret_len)
{
    uint8_t req[2 + UDS_KEY_LEN];
    uint8_t seed_req[2] = { 0x27, level };
    (void)request(seed_req, 2, false);
    CHECK_EQ(rsp_len, 2 + UDS_SEED_LEN);
    CHECK_EQ(rsp[0], 0x67);
    req[0] = 0x27;
    req[1] = (uint8_t)(level + 1u);
    uds_compute_key(secret, secret_len, &rsp[2], &req[2]);
    (void)request(req, sizeof req, false);
    CHECK_BYTES(rsp, rsp_len, 0x67, (uint8_t)(level + 1u));
}

void unlock_extended(void)
{
    REQ(0x10, 0x03);
    CHECK_EQ(rsp[0], 0x50);
    unlock(0x01, ecu_secret_level01, ecu_secret_level01_len);
}

void unlock_programming(void)
{
    REQ(0x10, 0x03);
    REQ(0x10, 0x02);
    CHECK_BYTES(rsp, rsp_len, 0x50, 0x02, 0x00, 0x32, 0x01, 0xF4);
    unlock(0x11, ecu_secret_level11, ecu_secret_level11_len);
}
