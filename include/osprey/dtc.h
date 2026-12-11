/*
 * osprey/dtc.h - Diagnostic Trouble Code memory, in the spirit of the
 * AUTOSAR Diagnostic Event Manager (Dem).
 *
 * A monitor (for example "is the coolant hotter than 110 degC?") reports a
 * raw PASSED or FAILED result every time it runs. Raw results are noisy, so
 * they first go through a counter-based debouncer: the Fault Detection
 * Counter (FDC) climbs towards +127 on failures and falls towards -128 on
 * passes. Only when it saturates does the DTC status byte change.
 *
 * The status byte follows ISO 14229-1 Annex D:
 *
 *   bit 0  testFailed                          (TF)
 *   bit 1  testFailedThisOperationCycle        (TFTOC)
 *   bit 2  pendingDTC                          (PDTC)
 *   bit 3  confirmedDTC                        (CDTC)
 *   bit 4  testNotCompletedSinceLastClear      (TNCSLC)
 *   bit 5  testFailedSinceLastClear            (TFSLC)
 *   bit 6  testNotCompletedThisOperationCycle  (TNCTOC)
 *   bit 7  warningIndicatorRequested           (WIR, the "check engine" lamp)
 */
#ifndef OSPREY_DTC_H
#define OSPREY_DTC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DTC_TF      0x01u
#define DTC_TFTOC   0x02u
#define DTC_PDTC    0x04u
#define DTC_CDTC    0x08u
#define DTC_TNCSLC  0x10u
#define DTC_TFSLC   0x20u
#define DTC_TNCTOC  0x40u
#define DTC_WIR     0x80u

#define DTC_STATUS_AVAILABILITY_MASK 0xFFu
#define DTC_GROUP_ALL 0xFFFFFFu

#define DTC_FDC_FAILED  127
#define DTC_FDC_PASSED  (-128)

#define DTC_SNAPSHOT_MAX 16u

typedef enum { DTC_RESULT_PASSED, DTC_RESULT_FAILED, DTC_RESULT_PREPASSED, DTC_RESULT_PREFAILED } dtc_result_t;

/* Static description of one DTC (would come from the ECU extract/ODX). */
typedef struct {
    uint32_t code;            /* 3-byte ISO 14229 DTC, e.g. 0x021700 = P0217-00 */
    const char *name;
    uint8_t  confirm_cycles;  /* failed operation cycles before confirmation  */
    uint8_t  aging_cycles;    /* fault-free cycles before a confirmed DTC ages */
    int8_t   step_up;         /* FDC increment on PREFAILED                    */
    int8_t   step_down;       /* FDC decrement on PREPASSED (positive number)  */
    bool     mil;             /* request the warning lamp once confirmed       */
} dtc_def_t;

/* Run-time state of one DTC (kept in non-volatile memory). */
typedef struct {
    int16_t fdc;
    uint8_t status;
    uint8_t failed_cycles;    /* consecutive cycles with a failure             */
    uint8_t aging_counter;
    uint8_t occurrences;
    uint8_t snapshot_len;     /* 0 = no freeze frame stored                    */
    uint8_t snapshot[DTC_SNAPSHOT_MAX];
} dtc_state_t;

/* Fills a freeze frame when a DTC first fails; returns bytes written.
 * The bytes are stored verbatim and returned by ReadDTCInformation 0x04. */
typedef size_t (*dtc_snapshot_fn)(void *app, uint8_t *out, size_t cap);

typedef struct {
    const dtc_def_t *defs;
    dtc_state_t     *states;
    size_t           count;
    bool             setting_enabled;   /* ControlDTCSetting on/off */
    dtc_snapshot_fn  snapshot;
    void            *app;
} dtc_store_t;

void dtc_init(dtc_store_t *store, const dtc_def_t *defs, dtc_state_t *states,
              size_t count, dtc_snapshot_fn snapshot, void *app);
/* Reset all run-time state as after a "clear all" (factory state). */
void dtc_reset_all(dtc_store_t *store);

void dtc_report(dtc_store_t *store, size_t index, dtc_result_t result);
/* Close the current operation cycle (ignition off) and open a new one. */
void dtc_operation_cycle(dtc_store_t *store);
/* Clear one DTC or every DTC (group 0xFFFFFF). Returns false if unknown. */
bool dtc_clear(dtc_store_t *store, uint32_t group);

int dtc_find(const dtc_store_t *store, uint32_t code);

#endif /* OSPREY_DTC_H */
