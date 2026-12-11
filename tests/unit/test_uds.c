/*
 * test_uds.c - ISO 14229 service behaviour, positive and negative paths,
 * exercised against the real ECU configuration.
 */
#include <string.h>

#include "ecu_fixture.h"
#include "osprey/uds.h"
#include "test.h"

/* ------------------------------------------------------------ general */

TEST(uds_unknown_service_is_rejected)
{
    ecu_fixture_reset();
    REQ(0x23, 0x00);                               /* ReadMemoryByAddress */
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x23, 0x11);
}

TEST(uds_functional_request_suppresses_not_supported)
{
    ecu_fixture_reset();
    FREQ(0x23, 0x00);
    CHECK_EQ(rsp_len, 0);                          /* silent on 0x7DF */
    FREQ(0x3E, 0x00);
    CHECK_BYTES(rsp, rsp_len, 0x7E, 0x00);         /* but answers what it supports */
}

TEST(uds_suppress_positive_response_bit)
{
    ecu_fixture_reset();
    REQ(0x3E, 0x80);
    CHECK_EQ(rsp_len, 0);
    REQ(0x3E, 0x81);                               /* NRC is never suppressed */
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x3E, 0x12);
}

TEST(uds_session_control_and_timing_parameters)
{
    ecu_fixture_reset();
    REQ(0x10, 0x03);
    /* P2 = 50 ms (0x0032), P2* = 5000 ms in 10 ms units (0x01F4) */
    CHECK_BYTES(rsp, rsp_len, 0x50, 0x03, 0x00, 0x32, 0x01, 0xF4);
    REQ(0x22, 0xF1, 0x86);
    CHECK_BYTES(rsp, rsp_len, 0x62, 0xF1, 0x86, 0x03);
    REQ(0x10, 0x04);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x10, 0x12);
    REQ(0x10);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x10, 0x13);
}

TEST(uds_programming_session_only_from_extended)
{
    ecu_fixture_reset();
    REQ(0x10, 0x02);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x10, 0x7E);
}

TEST(uds_programming_refused_while_driving)
{
    ecu_fixture_reset();
    REQ(0x10, 0x03);
    REQ(0x2E, 0xFD, 0x00, 0x08);                   /* simulation: driving */
    CHECK_BYTES(rsp, rsp_len, 0x6E, 0xFD, 0x00);
    advance(300);
    REQ(0x10, 0x02);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x10, 0x22);   /* conditionsNotCorrect */
}

TEST(uds_s3_timeout_returns_to_default_session)
{
    ecu_fixture_reset();
    unlock_extended();
    advance(4999);
    CHECK_EQ(g_ecu.uds.session, UDS_SESSION_EXTENDED);
    REQ(0x3E, 0x80);                               /* keeps the session alive */
    advance(4999);
    CHECK_EQ(g_ecu.uds.session, UDS_SESSION_EXTENDED);
    advance(2);
    CHECK_EQ(g_ecu.uds.session, UDS_SESSION_DEFAULT);
    CHECK_EQ(g_ecu.uds.unlocked_level, 0);         /* and locked again */
}

TEST(uds_service_not_supported_in_session)
{
    ecu_fixture_reset();
    REQ(0x27, 0x01);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x27, 0x7F);
    REQ(0x34, 0x00, 0x44, 0, 1, 0, 0, 0, 0, 0x10, 0);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x34, 0x7F);
}

/* ----------------------------------------------------- data by id */

TEST(uds_read_vin)
{
    ecu_fixture_reset();
    REQ(0x22, 0xF1, 0x90);
    CHECK_EQ(rsp_len, 20);
    CHECK_BYTES(rsp, 3, 0x62, 0xF1, 0x90);
    CHECK(memcmp(&rsp[3], "VF1TN2026SPR00042", 17) == 0);
}

TEST(uds_read_multiple_dids_in_one_request)
{
    ecu_fixture_reset();
    REQ(0x22, 0xF1, 0x95, 0xF1, 0x86);
    CHECK_BYTES(rsp, rsp_len, 0x62, 0xF1, 0x95, '1', '.', '0', '.', '0', ' ', ' ', ' ',
                0xF1, 0x86, 0x01);
}

TEST(uds_read_did_negative_cases)
{
    ecu_fixture_reset();
    REQ(0x22, 0x12, 0x34);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x22, 0x31);
    REQ(0x22, 0xF1);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x22, 0x13);
    REQ(0x22, 0x12, 0x34, 0xF1, 0x86);             /* unknown ones are skipped */
    CHECK_BYTES(rsp, rsp_len, 0x62, 0xF1, 0x86, 0x01);
}

TEST(uds_live_data_obd_encoding)
{
    ecu_fixture_reset();
    advance(3000);
    REQ(0x22, 0xF4, 0x0C);
    CHECK_EQ(rsp_len, 5);
    {
        unsigned rpm = ((unsigned)rsp[3] << 8 | rsp[4]) / 4u;
        CHECK(rpm >= 760 && rpm < 800);            /* idling */
    }
    REQ(0x22, 0xF4, 0x05);
    CHECK(rsp[3] > 40 + 40);                       /* warming up past 40 degC */
}

TEST(uds_write_vin_needs_session_and_security)
{
    static const uint8_t new_vin[] = "WVWZZZ1KZAW000001";
    uint8_t req[20] = { 0x2E, 0xF1, 0x90 };
    memcpy(&req[3], new_vin, 17);
    ecu_fixture_reset();

    (void)request(req, sizeof req, false);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x2E, 0x31);   /* not writable in default */
    REQ(0x10, 0x03);
    (void)request(req, sizeof req, false);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x2E, 0x33);   /* locked */
    unlock_extended();
    (void)request(req, 10, false);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x2E, 0x13);   /* wrong length */
    (void)request(req, sizeof req, false);
    CHECK_BYTES(rsp, rsp_len, 0x6E, 0xF1, 0x90);
    CHECK(memcmp(g_nvm.vin, new_vin, 17) == 0);
}

TEST(uds_write_vin_validates_characters)
{
    uint8_t req[20] = { 0x2E, 0xF1, 0x90 };
    memcpy(&req[3], "VF1TN2026SPR0004O", 17);      /* letter O is illegal */
    ecu_fixture_reset();
    unlock_extended();
    (void)request(req, sizeof req, false);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x2E, 0x31);
}

/* ------------------------------------------------- security access */

TEST(uds_security_already_unlocked_returns_zero_seed)
{
    ecu_fixture_reset();
    unlock_extended();
    REQ(0x27, 0x01);
    CHECK_BYTES(rsp, rsp_len, 0x67, 0x01, 0, 0, 0, 0, 0, 0, 0, 0);
}

TEST(uds_security_send_key_without_seed)
{
    ecu_fixture_reset();
    REQ(0x10, 0x03);
    REQ(0x27, 0x02, 1, 2, 3, 4, 5, 6, 7, 8);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x27, 0x24);
}

TEST(uds_security_level_not_in_session)
{
    ecu_fixture_reset();
    REQ(0x10, 0x03);
    REQ(0x27, 0x11);                               /* programming level */
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x27, 0x7E);
    REQ(0x27, 0x05);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x27, 0x12);
}

TEST(uds_security_lockout_after_three_bad_keys)
{
    int i;
    ecu_fixture_reset();
    REQ(0x10, 0x03);
    for (i = 0; i < 2; i++) {
        REQ(0x27, 0x01);
        REQ(0x27, 0x02, 0, 0, 0, 0, 0, 0, 0, 0);
        CHECK_BYTES(rsp, rsp_len, 0x7F, 0x27, 0x35);   /* invalidKey */
    }
    REQ(0x27, 0x01);
    REQ(0x27, 0x02, 0, 0, 0, 0, 0, 0, 0, 0);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x27, 0x36);       /* exceededNumberOfAttempts */
    REQ(0x27, 0x01);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x27, 0x37);       /* requiredTimeDelayNotExpired */
    g_now += 10000;                                    /* 10 s later */
    REQ(0x27, 0x01);
    CHECK_EQ(rsp[0], 0x67);
}

TEST(uds_security_seed_is_single_use)
{
    ecu_fixture_reset();
    REQ(0x10, 0x03);
    REQ(0x27, 0x01);
    REQ(0x27, 0x02, 0, 0, 0, 0, 0, 0, 0, 0);           /* burns the seed */
    REQ(0x27, 0x02, 0, 0, 0, 0, 0, 0, 0, 0);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x27, 0x24);
}

TEST(uds_session_change_relocks)
{
    ecu_fixture_reset();
    unlock_extended();
    REQ(0x10, 0x03);                                   /* extended -> extended */
    CHECK_EQ(g_ecu.uds.unlocked_level, 0);
}

/* -------------------------------------------------------------- DTCs */

TEST(uds_read_dtc_count_and_list)
{
    ecu_fixture_reset();
    REQ(0x19, 0x01, 0xFF);
    /* 3 DTCs still report "test not completed"; P0601 was tested at boot */
    CHECK_BYTES(rsp, rsp_len, 0x59, 0x01, 0xFF, 0x01, 0x00, 0x03);
    REQ(0x19, 0x02, 0x09);                             /* TF | CDTC */
    CHECK_BYTES(rsp, rsp_len, 0x59, 0x02, 0xFF);       /* none yet */
    REQ(0x19, 0x0A);
    CHECK_EQ(rsp_len, 3 + 4 * 4);
}

TEST(uds_overheat_sets_dtc_with_freeze_frame_and_clear)
{
    ecu_fixture_reset();
    REQ(0x10, 0x03);
    REQ(0x2E, 0xFD, 0x00, 0x01);                       /* inject overheat */
    advance(20000);
    REQ(0x3E, 0x80);
    advance(4000);
    REQ(0x19, 0x02, 0x08);
    /* P0217-00 with TF TFTOC PDTC CDTC TFSLC WIR */
    CHECK_BYTES(rsp, rsp_len, 0x59, 0x02, 0xFF, 0x02, 0x17, 0x00, 0xAF);

    REQ(0x19, 0x04, 0x02, 0x17, 0x00, 0x01);
    CHECK_EQ(rsp_len, 7 + 15);
    CHECK_BYTES(rsp, 8, 0x59, 0x04, 0x02, 0x17, 0x00, 0xAF, 0x01, 0x04);
    CHECK_BYTES(&rsp[8], 2, 0xF4, 0x0C);               /* first DID in the record */
    CHECK(rsp[8 + 2 + 2 + 2 + 1 + 2] >= 110 + 40);     /* coolant at failure */

    REQ(0x19, 0x06, 0x02, 0x17, 0x00, 0xFF);
    CHECK_BYTES(rsp, 8, 0x59, 0x06, 0x02, 0x17, 0x00, 0xAF, 0x01, 0x01);

    REQ(0x14, 0xFF, 0xFF, 0xFF);
    CHECK_BYTES(rsp, rsp_len, 0x54);
    REQ(0x19, 0x02, 0x08);
    CHECK_BYTES(rsp, rsp_len, 0x59, 0x02, 0xFF);
}

TEST(uds_dtc_negative_cases)
{
    ecu_fixture_reset();
    REQ(0x14, 0x12, 0x34, 0x56);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x14, 0x31);
    REQ(0x19, 0x42);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x19, 0x12);
    REQ(0x19, 0x04, 0x12, 0x34, 0x56, 0x01);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x19, 0x31);
    REQ(0x19, 0x02);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x19, 0x13);
}

TEST(uds_control_dtc_setting_off_freezes)
{
    ecu_fixture_reset();
    REQ(0x10, 0x03);
    REQ(0x85, 0x02);
    CHECK_BYTES(rsp, rsp_len, 0xC5, 0x02);
    REQ(0x2E, 0xFD, 0x00, 0x04);                       /* wheel sensor fault */
    advance(1000);
    REQ(0x19, 0x02, 0x01);
    CHECK_BYTES(rsp, rsp_len, 0x59, 0x02, 0xFF);       /* nothing recorded */
    REQ(0x10, 0x01);                                   /* default re-enables */
    advance(300);
    REQ(0x19, 0x02, 0x01);
    CHECK_BYTES(rsp, rsp_len, 0x59, 0x02, 0xFF, 0x40, 0x35, 0x00, 0xAF);
}

/* ------------------------------------------------- communication control */

TEST(uds_communication_control_silences_status_frame)
{
    osp_can_frame_t f;
    ecu_fixture_reset();
    advance(150);
    CHECK(ecu_take_status_frame(&g_ecu, g_now, &f));
    CHECK_EQ(f.id, 0x0C9);
    CHECK_EQ(f.data[7], ecu_crc8_j1850(f.data, 7));
    REQ(0x10, 0x03);
    REQ(0x28, 0x03, 0x01);
    CHECK_BYTES(rsp, rsp_len, 0x68, 0x03);
    advance(150);
    CHECK(!ecu_take_status_frame(&g_ecu, g_now, &f));
    REQ(0x28, 0x00, 0x01);
    advance(150);
    CHECK(ecu_take_status_frame(&g_ecu, g_now, &f));
    REQ(0x28, 0x00, 0x00);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x28, 0x31);
}

TEST(crc8_j1850_check_value)
{
    /* SAE J1850 CRC-8 check value for "123456789" is 0x4B */
    CHECK_EQ(ecu_crc8_j1850((const uint8_t *)"123456789", 9), 0x4B);
}

/* ------------------------------------------------------- routines */

TEST(uds_fan_actuator_test_start_stop_results)
{
    ecu_fixture_reset();
    REQ(0x31, 0x01, 0x02, 0x03, 0x64);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x31, 0x31);       /* default session */
    REQ(0x10, 0x03);
    REQ(0x31, 0x01, 0x02, 0x03, 0x64);
    CHECK_BYTES(rsp, rsp_len, 0x71, 0x01, 0x02, 0x03, 0x01);
    REQ(0x31, 0x01, 0x02, 0x03, 0x64);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x31, 0x24);       /* already running */
    advance(1234);
    REQ(0x31, 0x02, 0x02, 0x03);
    CHECK_BYTES(rsp, rsp_len, 0x71, 0x02, 0x02, 0x03, 0x00);
    REQ(0x31, 0x03, 0x02, 0x03);
    CHECK_BYTES(rsp, rsp_len, 0x71, 0x03, 0x02, 0x03, 0x00, 0x64, 0x00, 0x00, 0x04, 0xD2);
}

TEST(uds_routine_negative_cases)
{
    ecu_fixture_reset();
    REQ(0x10, 0x03);
    REQ(0x31, 0x04, 0x02, 0x03);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x31, 0x12);
    REQ(0x31, 0x01, 0xAB, 0xCD);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x31, 0x31);
    REQ(0x31, 0x01, 0x02);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x31, 0x13);
}
