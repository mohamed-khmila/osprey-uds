/*
 * test_isotp.c - segmentation, reassembly, flow control and timing rules.
 *
 * Frames sent by a link are captured in a small "wire" log instead of going
 * to a bus, so each test can inspect them byte by byte, drop them, reorder
 * them or deliver them late.
 */
#include <string.h>

#include "osprey/isotp.h"
#include "test.h"

#define WIRE_MAX 700

typedef struct {
    osp_can_frame_t frames[WIRE_MAX];
    size_t n;
} wire_t;

typedef struct {
    uint8_t data[ISOTP_MAX_PAYLOAD];
    size_t len;
    int count;
    isotp_result_t last_tx;
    int tx_done;
    isotp_result_t last_rx_err;
    int rx_errs;
} sink_t;

static int wire_tx(void *ctx, const osp_can_frame_t *f)
{
    wire_t *w = (wire_t *)ctx;
    if (w->n < WIRE_MAX) {
        w->frames[w->n++] = *f;
    }
    return 0;
}

static void sink_rx(void *user, const uint8_t *data, size_t len)
{
    sink_t *s = (sink_t *)user;
    memcpy(s->data, data, len);
    s->len = len;
    s->count++;
}

static void sink_txdone(void *user, isotp_result_t r)
{
    sink_t *s = (sink_t *)user;
    s->last_tx = r;
    s->tx_done++;
}

static void sink_rxerr(void *user, isotp_result_t r)
{
    sink_t *s = (sink_t *)user;
    s->last_rx_err = r;
    s->rx_errs++;
}

static wire_t w_tester, w_ecu;
static sink_t s_tester, s_ecu;
static isotp_link_t tester, ecu;

static void setup(uint8_t ecu_bs, uint8_t ecu_stmin)
{
    isotp_config_t c;
    memset(&w_tester, 0, sizeof w_tester);
    memset(&w_ecu, 0, sizeof w_ecu);
    memset(&s_tester, 0, sizeof s_tester);
    memset(&s_ecu, 0, sizeof s_ecu);

    isotp_default_config(&c, 0x7E0, 0x7E8);
    isotp_init(&tester, &c, wire_tx, &w_tester);
    isotp_set_callbacks(&tester, sink_rx, sink_txdone, sink_rxerr, &s_tester);

    isotp_default_config(&c, 0x7E8, 0x7E0);
    c.block_size = ecu_bs;
    c.st_min = ecu_stmin;
    isotp_init(&ecu, &c, wire_tx, &w_ecu);
    isotp_set_callbacks(&ecu, sink_rx, sink_txdone, sink_rxerr, &s_ecu);
}

/* Deliver every frame each side has emitted since the last call. */
static void pump(uint32_t now, size_t *ti, size_t *ei)
{
    int progress = 1;
    while (progress) {
        progress = 0;
        isotp_poll(&tester, now);      /* lets pending CFs go out */
        isotp_poll(&ecu, now);
        while (*ti < w_tester.n) {
            isotp_on_can_frame(&ecu, &w_tester.frames[(*ti)++], now);
            progress = 1;
        }
        while (*ei < w_ecu.n) {
            isotp_on_can_frame(&tester, &w_ecu.frames[(*ei)++], now);
            progress = 1;
        }
    }
}

TEST(isotp_single_frame_is_padded)
{
    static const uint8_t req[] = { 0x22, 0xF1, 0x90 };
    setup(8, 0);
    CHECK_EQ(isotp_send(&tester, req, sizeof req, 0), ISOTP_OK);
    CHECK_EQ(w_tester.n, 1);
    CHECK_EQ(w_tester.frames[0].id, 0x7E0);
    CHECK_BYTES(w_tester.frames[0].data, w_tester.frames[0].dlc,
                0x03, 0x22, 0xF1, 0x90, 0xCC, 0xCC, 0xCC, 0xCC);
    CHECK_EQ(s_tester.tx_done, 1);
    isotp_on_can_frame(&ecu, &w_tester.frames[0], 0);
    CHECK_EQ(s_ecu.count, 1);
    CHECK_BYTES(s_ecu.data, s_ecu.len, 0x22, 0xF1, 0x90);
}

TEST(isotp_multi_frame_vin_response)
{
    /* 62 F1 90 + 17-byte VIN = 20 bytes: FF + 2 CFs, the textbook example */
    uint8_t rsp[20] = { 0x62, 0xF1, 0x90 };
    size_t ti = 0, ei = 0;
    memcpy(&rsp[3], "VF1TN2026SPR00042", 17);
    setup(8, 0);

    CHECK_EQ(isotp_send(&ecu, rsp, sizeof rsp, 0), ISOTP_OK);
    CHECK_EQ(w_ecu.n, 1);
    CHECK_BYTES(w_ecu.frames[0].data, 8, 0x10, 0x14, 0x62, 0xF1, 0x90, 'V', 'F', '1');

    pump(0, &ti, &ei);           /* tester answers FC, ECU sends the CFs */
    CHECK_EQ(w_tester.n, 1);
    CHECK_BYTES(w_tester.frames[0].data, 8, 0x30, 0x08, 0x00, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC);
    CHECK_EQ(w_ecu.n, 3);
    CHECK_BYTES(w_ecu.frames[1].data, 8, 0x21, 'T', 'N', '2', '0', '2', '6', 'S');
    CHECK_BYTES(w_ecu.frames[2].data, 8, 0x22, 'P', 'R', '0', '0', '0', '4', '2');
    CHECK_EQ(s_tester.count, 1);
    CHECK_EQ(s_tester.len, 20);
    CHECK(memcmp(s_tester.data, rsp, 20) == 0);
    CHECK_EQ(s_ecu.last_tx, ISOTP_OK);
}

TEST(isotp_block_size_requests_new_flow_control)
{
    uint8_t msg[100];
    size_t ti = 0, ei = 0, i, fcs = 0;
    for (i = 0; i < sizeof msg; i++) {
        msg[i] = (uint8_t)i;
    }
    setup(4, 0);                 /* ECU receives with BS = 4 */
    CHECK_EQ(isotp_send(&tester, msg, sizeof msg, 0), ISOTP_OK);
    pump(0, &ti, &ei);
    /* 100 bytes = FF(6) + 14 CFs; with BS 4 the ECU must send 1 + 3 FCs */
    for (i = 0; i < w_ecu.n; i++) {
        if ((w_ecu.frames[i].data[0] >> 4) == 3) {
            fcs++;
        }
    }
    CHECK_EQ(fcs, 4);
    CHECK_EQ(s_ecu.count, 1);
    CHECK_EQ(s_ecu.len, 100);
    CHECK(memcmp(s_ecu.data, msg, 100) == 0);
}

TEST(isotp_sequence_number_wraps_after_15)
{
    uint8_t msg[200];
    size_t ti = 0, ei = 0;
    memset(msg, 0x5A, sizeof msg);
    setup(0, 0);
    CHECK_EQ(isotp_send(&tester, msg, sizeof msg, 0), ISOTP_OK);
    pump(0, &ti, &ei);
    /* frames: FF, CF1..CF15, CF0, CF1 ... */
    CHECK_EQ(w_tester.frames[15].data[0], 0x2F);
    CHECK_EQ(w_tester.frames[16].data[0], 0x20);
    CHECK_EQ(w_tester.frames[17].data[0], 0x21);
    CHECK_EQ(s_ecu.count, 1);
    CHECK_EQ(s_ecu.len, 200);
}

TEST(isotp_stmin_spaces_consecutive_frames)
{
    uint8_t msg[30];
    size_t ti = 0, ei = 0;
    memset(msg, 1, sizeof msg);
    setup(0, 10);                /* ECU asks for 10 ms between CFs */
    CHECK_EQ(isotp_send(&tester, msg, sizeof msg, 0), ISOTP_OK);
    pump(0, &ti, &ei);
    CHECK_EQ(w_tester.n, 2);     /* FF + first CF right after the FC */
    isotp_poll(&tester, 9);
    CHECK_EQ(w_tester.n, 2);     /* too early */
    isotp_poll(&tester, 10);
    CHECK_EQ(w_tester.n, 3);
    isotp_poll(&tester, 20);
    CHECK_EQ(w_tester.n, 4);
    isotp_poll(&tester, 30);
    CHECK_EQ(w_tester.n, 5);     /* 6 + 4*7 = 34 >= 30: done */
    CHECK_EQ(s_tester.last_tx, ISOTP_OK);
    pump(30, &ti, &ei);
    CHECK_EQ(s_ecu.len, 30);
}

TEST(isotp_stmin_decoding)
{
    CHECK_EQ(isotp_stmin_to_ms(0x00), 0);
    CHECK_EQ(isotp_stmin_to_ms(0x7F), 127);
    CHECK_EQ(isotp_stmin_to_ms(0xF1), 1);   /* 100 us rounds up */
    CHECK_EQ(isotp_stmin_to_ms(0xF9), 1);
    CHECK_EQ(isotp_stmin_to_ms(0x80), 127); /* reserved */
    CHECK_EQ(isotp_stmin_to_ms(0xFA), 127);
}

TEST(isotp_missing_flow_control_times_out)
{
    uint8_t msg[20] = { 0 };
    setup(8, 0);
    CHECK_EQ(isotp_send(&tester, msg, sizeof msg, 0), ISOTP_OK);
    isotp_poll(&tester, 999);
    CHECK_EQ(s_tester.tx_done, 0);
    isotp_poll(&tester, 1000);
    CHECK_EQ(s_tester.tx_done, 1);
    CHECK_EQ(s_tester.last_tx, ISOTP_ERR_TIMEOUT_BS);
    CHECK(!isotp_busy(&tester));
}

TEST(isotp_missing_consecutive_frame_times_out)
{
    uint8_t msg[20] = { 0 };
    setup(8, 0);
    CHECK_EQ(isotp_send(&tester, msg, sizeof msg, 0), ISOTP_OK);
    isotp_on_can_frame(&ecu, &w_tester.frames[0], 0);   /* FF only */
    CHECK(isotp_busy(&ecu));
    isotp_poll(&ecu, 1000);
    CHECK_EQ(s_ecu.rx_errs, 1);
    CHECK_EQ(s_ecu.last_rx_err, ISOTP_ERR_TIMEOUT_CR);
    CHECK_EQ(s_ecu.count, 0);
}

TEST(isotp_wrong_sequence_number_aborts)
{
    uint8_t msg[30] = { 0 };
    size_t ti = 0, ei = 0;
    setup(0, 0);
    CHECK_EQ(isotp_send(&tester, msg, sizeof msg, 0), ISOTP_OK);
    isotp_on_can_frame(&ecu, &w_tester.frames[ti++], 0);    /* FF */
    isotp_on_can_frame(&tester, &w_ecu.frames[ei++], 0);    /* FC -> CFs */
    isotp_poll(&tester, 0);
    /* deliver CF1 then CF3 (CF2 "lost") */
    isotp_on_can_frame(&ecu, &w_tester.frames[1], 0);
    isotp_on_can_frame(&ecu, &w_tester.frames[3], 0);
    CHECK_EQ(s_ecu.rx_errs, 1);
    CHECK_EQ(s_ecu.last_rx_err, ISOTP_ERR_WRONG_SN);
    CHECK_EQ(s_ecu.count, 0);
}

TEST(isotp_flow_control_wait_and_overflow)
{
    uint8_t msg[20] = { 0 };
    osp_can_frame_t fc = { 0x7E8, 3, { 0x31, 0, 0 } };   /* FC.WAIT */
    int i;
    setup(8, 0);
    CHECK_EQ(isotp_send(&tester, msg, sizeof msg, 0), ISOTP_OK);
    for (i = 0; i < 8; i++) {                              /* wft_max = 8 */
        isotp_on_can_frame(&tester, &fc, (uint32_t)i * 900u);
    }
    isotp_poll(&tester, 7200);
    CHECK_EQ(s_tester.tx_done, 0);                        /* still alive */
    isotp_on_can_frame(&tester, &fc, 7250);
    CHECK_EQ(s_tester.last_tx, ISOTP_ERR_WFT_OVRN);

    setup(8, 0);
    CHECK_EQ(isotp_send(&tester, msg, sizeof msg, 0), ISOTP_OK);
    fc.data[0] = 0x32;                                     /* FC.OVFLW */
    isotp_on_can_frame(&tester, &fc, 0);
    CHECK_EQ(s_tester.last_tx, ISOTP_ERR_OVERFLOW);
}

TEST(isotp_receiver_rejects_oversized_first_frame)
{
    /* FF announcing 4095 bytes is fine; escape FF (length 0, >4095) is not */
    osp_can_frame_t ff = { 0x7E0, 8, { 0x10, 0x00, 0, 0, 0, 0, 0, 0 } };
    setup(8, 0);
    isotp_on_can_frame(&ecu, &ff, 0);
    CHECK_EQ(w_ecu.n, 1);
    CHECK_EQ(w_ecu.frames[0].data[0], 0x32);               /* FC.OVFLW */
    CHECK(!isotp_busy(&ecu));
}

TEST(isotp_new_single_frame_interrupts_reception)
{
    uint8_t msg[20] = { 0 };
    osp_can_frame_t sf = { 0x7E0, 8, { 0x02, 0x3E, 0x00, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC } };
    setup(8, 0);
    CHECK_EQ(isotp_send(&tester, msg, sizeof msg, 0), ISOTP_OK);
    isotp_on_can_frame(&ecu, &w_tester.frames[0], 0);     /* FF */
    isotp_on_can_frame(&ecu, &sf, 1);
    CHECK_EQ(s_ecu.rx_errs, 1);
    CHECK_EQ(s_ecu.last_rx_err, ISOTP_ERR_UNEXP_PDU);
    CHECK_EQ(s_ecu.count, 1);
    CHECK_BYTES(s_ecu.data, s_ecu.len, 0x3E, 0x00);
}

TEST(isotp_ignores_other_ids_and_garbage)
{
    osp_can_frame_t other = { 0x123, 8, { 0x02, 0x10, 0x01 } };
    osp_can_frame_t bad_sf = { 0x7E0, 8, { 0x00 } };       /* SF length 0 */
    osp_can_frame_t stray_cf = { 0x7E0, 8, { 0x21, 1, 2, 3, 4, 5, 6, 7 } };
    setup(8, 0);
    isotp_on_can_frame(&ecu, &other, 0);
    isotp_on_can_frame(&ecu, &bad_sf, 0);
    isotp_on_can_frame(&ecu, &stray_cf, 0);
    CHECK_EQ(s_ecu.count, 0);
    CHECK_EQ(s_ecu.rx_errs, 0);
    CHECK_EQ(w_ecu.n, 0);
}

TEST(isotp_send_rejects_bad_lengths_and_busy)
{
    uint8_t msg[20] = { 0 };
    setup(8, 0);
    CHECK_EQ(isotp_send(&tester, msg, 0, 0), ISOTP_ERR_LENGTH);
    CHECK_EQ(isotp_send(&tester, msg, ISOTP_MAX_PAYLOAD + 1u, 0), ISOTP_ERR_LENGTH);
    CHECK_EQ(isotp_send(&tester, msg, sizeof msg, 0), ISOTP_OK);
    CHECK_EQ(isotp_send(&tester, msg, sizeof msg, 0), ISOTP_ERR_BUSY);
}

TEST(isotp_largest_message_round_trip)
{
    static uint8_t msg[ISOTP_MAX_PAYLOAD];
    size_t ti = 0, ei = 0, i;
    for (i = 0; i < sizeof msg; i++) {
        msg[i] = (uint8_t)(i * 7u);
    }
    setup(8, 0);
    CHECK_EQ(isotp_send(&ecu, msg, sizeof msg, 0), ISOTP_OK);
    pump(0, &ti, &ei);
    CHECK_EQ(s_tester.count, 1);
    CHECK_EQ(s_tester.len, ISOTP_MAX_PAYLOAD);
    CHECK(memcmp(s_tester.data, msg, sizeof msg) == 0);
}
