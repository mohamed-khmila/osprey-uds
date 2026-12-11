/*
 * dtc.c - debouncing, status-bit transitions, operation cycles and aging.
 *
 * The transitions below are the ones an interviewer usually asks about:
 *
 *   first qualified failure   -> TF, TFTOC, TFSLC, PDTC set; TNC* cleared;
 *                                freeze frame captured if none is stored
 *   failed in N cycles        -> CDTC set (and WIR if the DTC has a lamp)
 *   qualified pass            -> TF cleared, the rest is history
 *   cycle ends without fail   -> PDTC cleared; a confirmed DTC starts aging
 *   aged out                  -> CDTC and WIR cleared, snapshot dropped
 */
#include "osprey/dtc.h"

#include <string.h>

#define INITIAL_STATUS (DTC_TNCSLC | DTC_TNCTOC)

void dtc_init(dtc_store_t *store, const dtc_def_t *defs, dtc_state_t *states,
              size_t count, dtc_snapshot_fn snapshot, void *app)
{
    store->defs = defs;
    store->states = states;
    store->count = count;
    store->snapshot = snapshot;
    store->app = app;
    store->setting_enabled = true;
}

static void reset_one(dtc_state_t *st)
{
    (void)memset(st, 0, sizeof *st);
    st->status = INITIAL_STATUS;
}

void dtc_reset_all(dtc_store_t *store)
{
    size_t i;
    for (i = 0u; i < store->count; i++) {
        reset_one(&store->states[i]);
    }
}

static void qualify_failed(dtc_store_t *store, size_t index)
{
    const dtc_def_t *def = &store->defs[index];
    dtc_state_t *st = &store->states[index];
    bool first_this_cycle = ((st->status & DTC_TFTOC) == 0u);

    if ((st->status & DTC_TF) == 0u) {
        if (st->occurrences < 0xFFu) {
            st->occurrences++;
        }
    }
    st->status |= (uint8_t)(DTC_TF | DTC_TFTOC | DTC_TFSLC | DTC_PDTC);
    st->status &= (uint8_t)~(DTC_TNCSLC | DTC_TNCTOC);
    st->aging_counter = 0u;

    if (first_this_cycle) {
        st->failed_cycles++;
    }
    if (st->failed_cycles >= def->confirm_cycles) {
        st->status |= DTC_CDTC;
        if (def->mil) {
            st->status |= DTC_WIR;
        }
    }
    if ((st->snapshot_len == 0u) && (store->snapshot != NULL)) {
        size_t n;
        (void)memset(st->snapshot, 0, sizeof st->snapshot);
        n = store->snapshot(store->app, st->snapshot, sizeof st->snapshot);
        st->snapshot_len = (uint8_t)((n > sizeof st->snapshot) ? sizeof st->snapshot : n);
    }
}

static void qualify_passed(dtc_state_t *st)
{
    st->status &= (uint8_t)~DTC_TF;
    st->status &= (uint8_t)~(DTC_TNCSLC | DTC_TNCTOC);
}

void dtc_report(dtc_store_t *store, size_t index, dtc_result_t result)
{
    const dtc_def_t *def;
    dtc_state_t *st;
    int32_t fdc;

    if ((index >= store->count) || (!store->setting_enabled)) {
        return;           /* ControlDTCSetting(off) freezes the DTC memory */
    }
    def = &store->defs[index];
    st = &store->states[index];
    fdc = st->fdc;

    switch (result) {
    case DTC_RESULT_FAILED:
        fdc = DTC_FDC_FAILED;
        break;
    case DTC_RESULT_PASSED:
        fdc = DTC_FDC_PASSED;
        break;
    case DTC_RESULT_PREFAILED:
        fdc = (fdc < 0) ? def->step_up : (fdc + def->step_up);  /* jump-up */
        break;
    case DTC_RESULT_PREPASSED:
    default:
        fdc = (fdc > 0) ? -(int32_t)def->step_down : (fdc - def->step_down);
        break;
    }
    if (fdc >= DTC_FDC_FAILED) {
        fdc = DTC_FDC_FAILED;
    }
    if (fdc <= DTC_FDC_PASSED) {
        fdc = DTC_FDC_PASSED;
    }
    st->fdc = (int16_t)fdc;

    if (fdc == DTC_FDC_FAILED) {
        qualify_failed(store, index);
    } else if (fdc == DTC_FDC_PASSED) {
        qualify_passed(st);
    } else {
        /* still debouncing: status unchanged */
    }
}

void dtc_operation_cycle(dtc_store_t *store)
{
    size_t i;
    for (i = 0u; i < store->count; i++) {
        const dtc_def_t *def = &store->defs[i];
        dtc_state_t *st = &store->states[i];
        bool failed = ((st->status & DTC_TFTOC) != 0u);
        bool tested = ((st->status & DTC_TNCTOC) == 0u);

        if (tested && (!failed)) {
            st->status &= (uint8_t)~DTC_PDTC;
            st->failed_cycles = 0u;
            if ((st->status & DTC_CDTC) != 0u) {
                st->aging_counter++;
                if (st->aging_counter >= def->aging_cycles) {
                    st->status &= (uint8_t)~(DTC_CDTC | DTC_WIR);
                    st->aging_counter = 0u;
                    st->snapshot_len = 0u;
                }
            }
        }
        st->status &= (uint8_t)~DTC_TFTOC;
        st->status |= DTC_TNCTOC;
        st->fdc = 0;
    }
}

int dtc_find(const dtc_store_t *store, uint32_t code)
{
    size_t i;
    int found = -1;
    for (i = 0u; i < store->count; i++) {
        if (store->defs[i].code == code) {
            found = (int)i;
            break;
        }
    }
    return found;
}

bool dtc_clear(dtc_store_t *store, uint32_t group)
{
    bool ok = true;
    if (group == DTC_GROUP_ALL) {
        dtc_reset_all(store);
    } else {
        int idx = dtc_find(store, group);
        if (idx < 0) {
            ok = false;
        } else {
            reset_one(&store->states[(size_t)idx]);
        }
    }
    return ok;
}
