/*
 * test_dtc.c - debouncing and ISO 14229 Annex D status transitions.
 */
#include <string.h>

#include "osprey/dtc.h"
#include "test.h"

static const dtc_def_t defs[2] = {
    { 0x021700u, "P0217", 1u, 3u, 16, 32, true },   /* confirms in 1 cycle, lamp */
    { 0x056200u, "P0562", 2u, 3u, 32, 32, false },  /* two-trip confirmation     */
};
static dtc_state_t states[2];
static dtc_store_t store;
static int snapshots_taken;

static size_t snap(void *app, uint8_t *out, size_t cap)
{
    (void)app;
    (void)cap;
    snapshots_taken++;
    out[0] = 0xAB;
    return 1;
}

static void setup(void)
{
    snapshots_taken = 0;
    dtc_init(&store, defs, states, 2, snap, NULL);
    dtc_reset_all(&store);
}

static void fail_n(size_t idx, int n)
{
    int i;
    for (i = 0; i < n; i++) {
        dtc_report(&store, idx, DTC_RESULT_PREFAILED);
    }
}

TEST(dtc_initial_status_is_not_completed)
{
    setup();
    CHECK_EQ(states[0].status, DTC_TNCSLC | DTC_TNCTOC);
}

TEST(dtc_debounce_needs_saturated_counter)
{
    setup();
    fail_n(0, 7);                         /* 7 * 16 = 112 < 127 */
    CHECK_EQ(states[0].fdc, 112);
    CHECK_EQ(states[0].status & DTC_TF, 0);
    dtc_report(&store, 0, DTC_RESULT_PREFAILED);
    CHECK_EQ(states[0].fdc, 127);
    CHECK_EQ(states[0].status,
             DTC_TF | DTC_TFTOC | DTC_PDTC | DTC_CDTC | DTC_TFSLC | DTC_WIR);
    CHECK_EQ(states[0].occurrences, 1);
    CHECK_EQ(snapshots_taken, 1);
    CHECK_EQ(states[0].snapshot_len, 1);
}

TEST(dtc_prepassed_jumps_counter_down)
{
    setup();
    fail_n(0, 5);                         /* fdc 80 */
    dtc_report(&store, 0, DTC_RESULT_PREPASSED);
    CHECK_EQ(states[0].fdc, -32);         /* jump-down to -step, not 80-32 */
    CHECK_EQ(states[0].status & DTC_TF, 0);
}

TEST(dtc_pass_clears_test_failed_only)
{
    setup();
    dtc_report(&store, 0, DTC_RESULT_FAILED);
    dtc_report(&store, 0, DTC_RESULT_PASSED);
    CHECK_EQ(states[0].status & DTC_TF, 0);
    CHECK(states[0].status & DTC_CDTC);   /* history stays */
    CHECK(states[0].status & DTC_TFTOC);
}

TEST(dtc_two_trip_confirmation)
{
    setup();
    dtc_report(&store, 1, DTC_RESULT_FAILED);
    CHECK(states[1].status & DTC_PDTC);
    CHECK_EQ(states[1].status & DTC_CDTC, 0);   /* only pending after trip 1 */
    dtc_operation_cycle(&store);
    CHECK(states[1].status & DTC_PDTC);         /* failed this cycle: stays pending */
    dtc_report(&store, 1, DTC_RESULT_FAILED);
    CHECK(states[1].status & DTC_CDTC);         /* confirmed on trip 2 */
    CHECK_EQ(states[1].status & DTC_WIR, 0);    /* this DTC has no lamp */
}

TEST(dtc_pending_cleared_after_clean_cycle_then_ages_out)
{
    setup();
    dtc_report(&store, 0, DTC_RESULT_FAILED);
    dtc_report(&store, 0, DTC_RESULT_PASSED);
    dtc_operation_cycle(&store);                  /* cycle 1 had a failure */
    CHECK(states[0].status & DTC_PDTC);
    CHECK(states[0].status & DTC_TNCTOC);

    dtc_report(&store, 0, DTC_RESULT_PASSED);
    dtc_operation_cycle(&store);                  /* clean cycle 1 */
    CHECK_EQ(states[0].status & DTC_PDTC, 0);
    CHECK(states[0].status & DTC_CDTC);
    CHECK_EQ(states[0].aging_counter, 1);

    dtc_report(&store, 0, DTC_RESULT_PASSED);
    dtc_operation_cycle(&store);                  /* clean cycle 2 */
    dtc_report(&store, 0, DTC_RESULT_PASSED);
    dtc_operation_cycle(&store);                  /* clean cycle 3: aged */
    CHECK_EQ(states[0].status & (DTC_CDTC | DTC_WIR), 0);
    CHECK(states[0].status & DTC_TFSLC);          /* "since last clear" stays */
    CHECK_EQ(states[0].snapshot_len, 0);
}

TEST(dtc_untested_cycle_does_not_age)
{
    setup();
    dtc_report(&store, 0, DTC_RESULT_FAILED);
    dtc_operation_cycle(&store);
    dtc_operation_cycle(&store);                  /* monitor never ran */
    dtc_operation_cycle(&store);
    dtc_operation_cycle(&store);
    CHECK(states[0].status & DTC_CDTC);
    CHECK_EQ(states[0].aging_counter, 0);
}

TEST(dtc_setting_off_freezes_memory)
{
    setup();
    store.setting_enabled = false;
    dtc_report(&store, 0, DTC_RESULT_FAILED);
    CHECK_EQ(states[0].status, DTC_TNCSLC | DTC_TNCTOC);
    store.setting_enabled = true;
    dtc_report(&store, 0, DTC_RESULT_FAILED);
    CHECK(states[0].status & DTC_TF);
}

TEST(dtc_clear_single_and_all)
{
    setup();
    dtc_report(&store, 0, DTC_RESULT_FAILED);
    dtc_report(&store, 1, DTC_RESULT_FAILED);
    CHECK(dtc_clear(&store, 0x056200u));
    CHECK_EQ(states[1].status, DTC_TNCSLC | DTC_TNCTOC);
    CHECK(states[0].status & DTC_TF);
    CHECK(!dtc_clear(&store, 0x123456u));
    CHECK(dtc_clear(&store, DTC_GROUP_ALL));
    CHECK_EQ(states[0].status, DTC_TNCSLC | DTC_TNCTOC);
    CHECK_EQ(states[0].occurrences, 0);
}

TEST(dtc_snapshot_taken_once_and_occurrences_counted)
{
    setup();
    dtc_report(&store, 0, DTC_RESULT_FAILED);
    dtc_report(&store, 0, DTC_RESULT_PASSED);
    dtc_report(&store, 0, DTC_RESULT_FAILED);
    dtc_report(&store, 0, DTC_RESULT_FAILED);     /* already failed: no new occurrence */
    CHECK_EQ(states[0].occurrences, 2);
    CHECK_EQ(snapshots_taken, 1);
}
