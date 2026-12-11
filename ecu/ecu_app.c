/*
 * ecu_app.c - the simulated engine ECU: data identifiers, routines, flash,
 * DTC monitors, a small plant model and the boot check.
 *
 * Read it top to bottom: configuration tables first (what a diagnostic
 * engineer would find in the ECU's diagnostic description), then the
 * callbacks those tables point to, then the run-time loop.
 */
#include "ecu_app.h"

#include <string.h>

#include "image.h"

/* ================================================================ secrets */

/* Demo secrets. In a production ECU these live in a hardware security
 * module and differ per vehicle line; never in a public repository. */
const uint8_t ecu_secret_level01[] = "osprey-demo-extended-L01";
const size_t  ecu_secret_level01_len = sizeof ecu_secret_level01 - 1u;
const uint8_t ecu_secret_level11[] = "osprey-demo-programming-L11";
const size_t  ecu_secret_level11_len = sizeof ecu_secret_level11 - 1u;

#define SEC_EXTENDED    0x01u
#define SEC_PROGRAMMING 0x11u

/* ============================================================= helpers */

static ecu_t *self(void *app)
{
    return (ecu_t *)app;
}

static bool time_reached(uint32_t now, uint32_t deadline)
{
    /* Modular arithmetic: "reached" means less than half the range ahead. */
    return (uint32_t)(now - deadline) < 0x80000000u;
}

uint8_t ecu_crc8_j1850(const uint8_t *data, size_t len)
{
    uint8_t crc = 0xFFu;
    size_t i;
    uint8_t bit;
    for (i = 0u; i < len; i++) {
        crc ^= data[i];
        for (bit = 0u; bit < 8u; bit++) {
            uint8_t shifted = (uint8_t)(crc << 1);
            crc = ((crc & 0x80u) != 0u) ? (uint8_t)(shifted ^ 0x1Du) : shifted;
        }
    }
    return (uint8_t)(crc ^ 0xFFu);
}

/* ================================================================ flash */
/* NOR flash semantics: erase sets a whole sector to 0xFF; programming can
 * only clear bits (1 -> 0). Writing a 1 over a 0 is a programming error. */

static bool flash_range_ok(uint32_t addr, size_t len)
{
    return (addr >= ECU_FLASH_BASE) && ((addr - ECU_FLASH_BASE) <= ECU_FLASH_SIZE) &&
           (len <= (size_t)(ECU_FLASH_SIZE - (addr - ECU_FLASH_BASE)));
}

static bool flash_is_erased(const ecu_nvm_t *nvm, uint32_t addr, size_t len)
{
    size_t off = (size_t)(addr - ECU_FLASH_BASE);
    size_t i;
    bool erased = true;
    for (i = 0u; i < len; i++) {
        if (nvm->flash[off + i] != 0xFFu) {
            erased = false;
            break;
        }
    }
    return erased;
}

static void flash_erase_sector(ecu_nvm_t *nvm, uint32_t addr)
{
    size_t off = (size_t)((addr - ECU_FLASH_BASE) & ~(ECU_SECTOR_SIZE - 1u));
    (void)memset(&nvm->flash[off], 0xFF, ECU_SECTOR_SIZE);
}

static bool flash_program(ecu_nvm_t *nvm, uint32_t addr, const uint8_t *data, size_t len)
{
    size_t off = (size_t)(addr - ECU_FLASH_BASE);
    size_t i;
    for (i = 0u; i < len; i++) {
        if ((uint8_t)(nvm->flash[off + i] & data[i]) != data[i]) {
            return false;               /* would need a 0 -> 1 transition */
        }
    }
    for (i = 0u; i < len; i++) {
        nvm->flash[off + i] &= data[i];
    }
    return true;
}

/* ============================================================ DID callbacks */

static uds_nrc_t rd_session(void *app, uint16_t did, uint8_t *out)
{
    (void)did;
    out[0] = self(app)->uds.session;
    return UDS_OK;
}

static uds_nrc_t rd_const(void *app, uint16_t did, uint8_t *out)
{
    (void)app;
    switch (did) {
    case 0xF187u: (void)memcpy(out, "OSP-ECU-4711", 12u); break;
    case 0xF18Au: (void)memcpy(out, "OSPREY", 6u); break;
    case 0xF18Cu: (void)memcpy(out, "OSP2600042", 10u); break;
    default: break;
    }
    return UDS_OK;
}

static uds_nrc_t rd_vin(void *app, uint16_t did, uint8_t *out)
{
    (void)did;
    (void)memcpy(out, self(app)->nvm->vin, ECU_VIN_LEN);
    return UDS_OK;
}

static uds_nrc_t wr_vin(void *app, uint16_t did, const uint8_t *in)
{
    size_t i;
    (void)did;
    /* ISO 3779: 17 characters, digits and capitals except I, O and Q. */
    for (i = 0u; i < ECU_VIN_LEN; i++) {
        uint8_t c = in[i];
        bool digit = (c >= (uint8_t)'0') && (c <= (uint8_t)'9');
        bool upper = (c >= (uint8_t)'A') && (c <= (uint8_t)'Z') &&
                     (c != (uint8_t)'I') && (c != (uint8_t)'O') && (c != (uint8_t)'Q');
        if ((!digit) && (!upper)) {
            return UDS_NRC_REQUEST_OUT_OF_RANGE;
        }
    }
    (void)memcpy(self(app)->nvm->vin, in, ECU_VIN_LEN);
    return UDS_OK;
}

static uds_nrc_t rd_sw_version(void *app, uint16_t did, uint8_t *out)
{
    const char *v = self(app)->sw_version;
    size_t n = strlen(v);
    (void)did;
    (void)memset(out, ' ', 8u);          /* space-padded ASCII */
    (void)memcpy(out, v, (n > 8u) ? 8u : n);
    return UDS_OK;
}

static uds_nrc_t rd_fingerprint(void *app, uint16_t did, uint8_t *out)
{
    (void)did;
    (void)memcpy(out, self(app)->nvm->fingerprint, ECU_FINGERPRINT_LEN);
    return UDS_OK;
}

static uds_nrc_t wr_fingerprint(void *app, uint16_t did, const uint8_t *in)
{
    (void)did;
    (void)memcpy(self(app)->nvm->fingerprint, in, ECU_FINGERPRINT_LEN);
    return UDS_OK;
}

/* Live data, encoded exactly like the OBD-II PIDs they mirror (0xF4xx is
 * the ISO 14229 range reserved for OBD data identifiers). */
static uds_nrc_t rd_live(void *app, uint16_t did, uint8_t *out)
{
    ecu_t *e = self(app);
    if (!e->app_running) {
        return UDS_NRC_CONDITIONS_NOT_CORRECT;   /* bootloader: no live data */
    }
    switch (did) {
    case 0xF40Cu: {                                /* rpm * 4 */
        uint16_t raw = (uint16_t)(e->rpm * 4u);
        out[0] = (uint8_t)(raw >> 8);
        out[1] = (uint8_t)raw;
        break;
    }
    case 0xF40Du:                                  /* km/h */
        out[0] = e->speed_kmh;
        break;
    case 0xF405: {                                 /* degC + 40 */
        int32_t t = (e->coolant_mdeg / 1000) + 40;
        out[0] = (uint8_t)((t < 0) ? 0 : ((t > 255) ? 255 : t));
        break;
    }
    case 0xF442u:                                  /* mV */
        out[0] = (uint8_t)(e->voltage_mv >> 8);
        out[1] = (uint8_t)e->voltage_mv;
        break;
    default:
        break;
    }
    return UDS_OK;
}

static uds_nrc_t rd_faults(void *app, uint16_t did, uint8_t *out)
{
    (void)did;
    out[0] = self(app)->faults;
    return UDS_OK;
}

static uds_nrc_t wr_faults(void *app, uint16_t did, const uint8_t *in)
{
    (void)did;
    if ((in[0] & 0xF0u) != 0u) {
        return UDS_NRC_REQUEST_OUT_OF_RANGE;
    }
    self(app)->faults = in[0];
    return UDS_OK;
}

static const uds_did_entry_t did_table[] = {
    /* did     len  read sessions   write sessions        security         */
    { 0xF186u,  1u, UDS_IN_ALL,     0u,                   0u,              rd_session,     NULL },
    { 0xF187u, 12u, UDS_IN_ALL,     0u,                   0u,              rd_const,       NULL },
    { 0xF18Au,  6u, UDS_IN_ALL,     0u,                   0u,              rd_const,       NULL },
    { 0xF18Cu, 10u, UDS_IN_ALL,     0u,                   0u,              rd_const,       NULL },
    { 0xF190u, 17u, UDS_IN_ALL,     UDS_IN_EXTENDED,      SEC_EXTENDED,    rd_vin,         wr_vin },
    { 0xF195u,  8u, UDS_IN_ALL,     0u,                   0u,              rd_sw_version,  NULL },
    { 0xF15Bu,  9u, UDS_IN_ALL,     UDS_IN_PROGRAMMING,   SEC_PROGRAMMING, rd_fingerprint, wr_fingerprint },
    { 0xF40Cu,  2u, UDS_IN_DEFAULT | UDS_IN_EXTENDED, 0u, 0u,              rd_live,        NULL },
    { 0xF40Du,  1u, UDS_IN_DEFAULT | UDS_IN_EXTENDED, 0u, 0u,              rd_live,        NULL },
    { 0xF405u,  1u, UDS_IN_DEFAULT | UDS_IN_EXTENDED, 0u, 0u,              rd_live,        NULL },
    { 0xF442u,  2u, UDS_IN_DEFAULT | UDS_IN_EXTENDED, 0u, 0u,              rd_live,        NULL },
    { 0xFD00u,  1u, UDS_IN_ALL,     UDS_IN_EXTENDED,      0u,              rd_faults,      wr_faults },
};

/* ============================================================== routines */

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) |
           (uint32_t)p[3];
}

/* 0xFF00 eraseMemory. Option record: 0x44 + address(4) + size(4), or empty
 * for "the whole application region". Takes ~150 ms per sector, so the
 * server answers NRC 0x78 and finishes from rt_erase_poll(). */
static uds_nrc_t rt_erase_start(void *app, uint8_t control, const uint8_t *opt,
                                size_t opt_len, uint8_t *out, size_t *out_len)
{
    ecu_t *e = self(app);
    uint32_t addr = ECU_FLASH_BASE;
    uint32_t size = ECU_FLASH_SIZE;
    (void)control;
    (void)out;
    *out_len = 0u;
    if (opt_len != 0u) {
        if ((opt_len != 9u) || (opt[0] != 0x44u)) {
            return UDS_NRC_INCORRECT_LENGTH;
        }
        addr = be32(&opt[1]);
        size = be32(&opt[5]);
    }
    if ((size == 0u) || (!flash_range_ok(addr, size)) ||
        (((addr - ECU_FLASH_BASE) % ECU_SECTOR_SIZE) != 0u)) {
        return UDS_NRC_REQUEST_OUT_OF_RANGE;
    }
    e->nvm->app_valid = 0u;            /* from now on the old app is gone */
    e->erase_active = true;
    e->erase_addr = addr;
    e->erase_end = addr + size;
    e->erase_next = e->now;
    return UDS_NRC_RESPONSE_PENDING;
}

static uds_nrc_t rt_erase_poll(void *app, uint8_t *out, size_t *out_len)
{
    ecu_t *e = self(app);
    uds_nrc_t nrc = UDS_NRC_RESPONSE_PENDING;
    if (time_reached(e->now, e->erase_next)) {
        flash_erase_sector(e->nvm, e->erase_addr);
        e->erase_addr += ECU_SECTOR_SIZE;
        e->erase_next = e->now + ECU_ERASE_MS_PER_SECTOR;
        if (e->erase_addr >= e->erase_end) {
            e->erase_active = false;
            out[0] = 0x00u;              /* routineStatus: erased OK */
            *out_len = 1u;
            nrc = UDS_OK;
        }
    }
    return nrc;
}

/* 0xFF01 checkProgrammingDependencies: verify the downloaded image. */
static uds_nrc_t rt_check_deps(void *app, uint8_t control, const uint8_t *opt,
                               size_t opt_len, uint8_t *out, size_t *out_len)
{
    ecu_t *e = self(app);
    char version[IMAGE_VERSION_LEN + 1u];
    image_status_t st;
    (void)control;
    (void)opt;
    (void)opt_len;
    st = image_verify(e->nvm->flash, ECU_FLASH_SIZE, version);
    e->nvm->app_valid = (st == IMAGE_OK) ? 1u : 0u;
    out[0] = (uint8_t)st;               /* 0 = correct, else the failure */
    *out_len = 1u;
    return UDS_OK;
}

/* 0x0203 cooling-fan actuator test: start(duty %), stop, results. */
static uds_nrc_t rt_fan(void *app, uint8_t control, const uint8_t *opt,
                        size_t opt_len, uint8_t *out, size_t *out_len)
{
    ecu_t *e = self(app);
    uint32_t runtime;
    *out_len = 0u;
    if (!e->app_running) {
        return UDS_NRC_CONDITIONS_NOT_CORRECT;
    }
    if (control == UDS_ROUTINE_START) {
        if ((opt_len != 1u) || (opt[0] > 100u)) {
            return UDS_NRC_REQUEST_OUT_OF_RANGE;
        }
        if (e->fan_on) {
            return UDS_NRC_REQUEST_SEQUENCE_ERROR;
        }
        e->fan_on = true;
        e->fan_duty = opt[0];
        e->fan_started = e->now;
        e->fan_runtime_ms = 0u;
        out[0] = 0x01u;                  /* running */
        *out_len = 1u;
    } else if (control == UDS_ROUTINE_STOP) {
        if (!e->fan_on) {
            return UDS_NRC_REQUEST_SEQUENCE_ERROR;
        }
        e->fan_on = false;
        e->fan_runtime_ms = e->now - e->fan_started;
        out[0] = 0x00u;                  /* stopped */
        *out_len = 1u;
    } else {
        runtime = e->fan_on ? (e->now - e->fan_started) : e->fan_runtime_ms;
        out[0] = e->fan_on ? 0x01u : 0x00u;
        out[1] = e->fan_duty;
        out[2] = (uint8_t)(runtime >> 24);
        out[3] = (uint8_t)(runtime >> 16);
        out[4] = (uint8_t)(runtime >> 8);
        out[5] = (uint8_t)runtime;
        *out_len = 6u;
    }
    return UDS_OK;
}

static const uds_routine_entry_t routine_table[] = {
    { 0xFF00u, UDS_IN_PROGRAMMING, SEC_PROGRAMMING, rt_erase_start, NULL, NULL, rt_erase_poll },
    { 0xFF01u, UDS_IN_PROGRAMMING, SEC_PROGRAMMING, rt_check_deps,  NULL, NULL, NULL },
    { 0x0203u, UDS_IN_EXTENDED,    0u,              rt_fan,         rt_fan, rt_fan, NULL },
};

/* ============================================================== download */

static uds_nrc_t dl_begin(void *app, uint32_t addr, uint32_t size)
{
    const ecu_t *e = self(app);
    if (e->erase_active || (!flash_is_erased(e->nvm, addr, size))) {
        return UDS_NRC_CONDITIONS_NOT_CORRECT;   /* erase first */
    }
    return UDS_OK;
}

static uds_nrc_t dl_write(void *app, uint32_t addr, const uint8_t *data, size_t len)
{
    ecu_t *e = self(app);
    if ((!flash_range_ok(addr, len)) || (!flash_program(e->nvm, addr, data, len))) {
        return UDS_NRC_GENERAL_PROGRAMMING_FAILURE;
    }
    return UDS_OK;
}

static const uds_download_t download_cfg = {
    ECU_FLASH_BASE, ECU_FLASH_SIZE, SEC_PROGRAMMING, 0x0402u, dl_begin, dl_write, NULL
};

/* ============================================================== security */

static const uds_security_level_t level_table[] = {
    { SEC_EXTENDED,    UDS_IN_EXTENDED,    ecu_secret_level01, sizeof ecu_secret_level01 - 1u },
    { SEC_PROGRAMMING, UDS_IN_PROGRAMMING, ecu_secret_level11, sizeof ecu_secret_level11 - 1u },
};

static void sec_random(void *app, uint8_t *buf, size_t len)
{
    ecu_t *e = self(app);
    e->random(e->random_ctx, buf, len);
}

/* Programming is refused while the vehicle moves: a classic OEM
 * precondition, and a good example of NRC 0x22. */
static uds_nrc_t session_check(void *app, uint8_t session)
{
    const ecu_t *e = self(app);
    uds_nrc_t nrc = UDS_OK;
    if ((session == UDS_SESSION_PROGRAMMING) && e->app_running && (e->speed_kmh != 0u)) {
        nrc = UDS_NRC_CONDITIONS_NOT_CORRECT;
    }
    return nrc;
}

/* ================================================================== DTCs */

static const dtc_def_t dtc_table[ECU_NUM_DTCS] = {
    /* code       name                                         conf aging up  down  MIL  */
    { 0x021700u, "P0217 Engine coolant over-temperature",      1u,  3u,  16, 32,  true  },
    { 0x056200u, "P0562 System voltage low",                   2u,  3u,  32, 32,  false },
    { 0x403500u, "C0035 Left front wheel speed sensor",        1u,  3u,  127, 127, true },
    { 0x060100u, "P0601 Control module memory checksum error", 1u,  1u,  127, 127, true },
};

/* Freeze frame: 4 identifiers, as returned by ReadDTCInformation 0x04. */
static size_t take_snapshot(void *app, uint8_t *out, size_t cap)
{
    ecu_t *e = self(app);
    static const uint16_t dids[4] = { 0xF40Cu, 0xF40Du, 0xF405u, 0xF442u };
    static const uint8_t lens[4] = { 2u, 1u, 1u, 2u };
    size_t n = 0u;
    size_t i;
    uint8_t tmp[2];
    if (cap < 15u) {
        return 0u;
    }
    out[n] = 4u;
    n++;
    for (i = 0u; i < 4u; i++) {
        out[n] = (uint8_t)(dids[i] >> 8);
        out[n + 1u] = (uint8_t)dids[i];
        n += 2u;
        if (rd_live(app, dids[i], tmp) != UDS_OK) {
            tmp[0] = 0u;
            tmp[1] = 0u;
        }
        (void)memcpy(&out[n], tmp, lens[i]);
        n += lens[i];
    }
    (void)e;
    return n;
}

static const uds_server_config_t uds_cfg_template = {
    did_table, sizeof did_table / sizeof did_table[0],
    routine_table, sizeof routine_table / sizeof routine_table[0],
    level_table, sizeof level_table / sizeof level_table[0],
    &download_cfg,
    NULL,                               /* DTC store: filled in per instance */
    sec_random,
    session_check
};

/* ================================================================ boot */

void ecu_nvm_factory(ecu_nvm_t *nvm)
{
    static uint8_t payload[20000];
    size_t i;
    uint32_t x = 0x12345678u;

    (void)memset(nvm, 0, sizeof *nvm);
    nvm->magic = ECU_NVM_MAGIC;
    nvm->layout_version = ECU_NVM_LAYOUT;
    (void)memcpy(nvm->vin, "VF1TN2026SPR00042", ECU_VIN_LEN);
    (void)memset(nvm->flash, 0xFF, sizeof nvm->flash);
    for (i = 0u; i < sizeof payload; i++) {
        x = (x * 1103515245u) + 12345u;     /* deterministic "machine code" */
        payload[i] = (uint8_t)(x >> 16);
    }
    (void)image_build(nvm->flash, sizeof nvm->flash, "1.0.0", 1767225600u,
                      payload, sizeof payload);
    nvm->app_valid = 1u;
    for (i = 0u; i < ECU_NUM_DTCS; i++) {
        nvm->dtcs[i].status = (uint8_t)(DTC_TNCSLC | DTC_TNCTOC);
    }
}

/* What a bootloader does on every power-up: trust the flag, but verify. */
static void boot(ecu_t *e, uint32_t now_ms)
{
    char version[IMAGE_VERSION_LEN + 1u];
    bool ok = (e->nvm->app_valid != 0u) &&
              (image_verify(e->nvm->flash, ECU_FLASH_SIZE, version) == IMAGE_OK);

    e->app_running = ok;
    if (ok) {
        size_t n = strlen(version);
        (void)memcpy(e->sw_version, version, n + 1u);
    } else {
        (void)memcpy(e->sw_version, "BOOT", 5u);
    }
    uds_server_init(&e->uds, &e->uds_cfg, e, now_ms);
    e->dtcs.setting_enabled = true;
    dtc_report(&e->dtcs, DTC_IDX_P0601, ok ? DTC_RESULT_PASSED : DTC_RESULT_FAILED);

    e->rpm = 0u;
    e->speed_kmh = 0u;
    e->coolant_mdeg = 40000;          /* warm restart */
    e->voltage_mv = 12600u;
    e->wheel_signal_ok = true;
    e->fan_on = false;
    e->erase_active = false;
    e->next_sim = now_ms;
    e->next_status = now_ms;
}

void ecu_init(ecu_t *ecu, ecu_nvm_t *nvm, ecu_random_fn random, void *random_ctx,
              uint32_t now_ms)
{
    (void)memset(ecu, 0, sizeof *ecu);
    if ((nvm->magic != ECU_NVM_MAGIC) || (nvm->layout_version != ECU_NVM_LAYOUT)) {
        ecu_nvm_factory(nvm);
    }
    ecu->nvm = nvm;
    ecu->random = random;
    ecu->random_ctx = random_ctx;
    ecu->now = now_ms;
    ecu->lcg = 0xC0FFEEu;
    dtc_init(&ecu->dtcs, dtc_table, nvm->dtcs, ECU_NUM_DTCS, take_snapshot, ecu);
    ecu->uds_cfg = uds_cfg_template;
    ecu->uds_cfg.dtcs = &ecu->dtcs;
    boot(ecu, now_ms);
}

bool ecu_handle_reset(ecu_t *ecu, uint32_t now_ms)
{
    uint8_t type;
    bool reset = uds_server_take_reset(&ecu->uds, &type);
    if (reset) {
        /* A reset ends the operation cycle, exactly like ignition off/on. */
        dtc_operation_cycle(&ecu->dtcs);
        ecu->faults &= (uint8_t)~ECU_SIM_DRIVING;
        ecu->now = now_ms;
        boot(ecu, now_ms);
    }
    return reset;
}

/* =========================================================== plant model */

static uint32_t noise(ecu_t *e, uint32_t range)
{
    e->lcg = (e->lcg * 1664525u) + 1013904223u;
    return (e->lcg >> 16) % range;
}

/* Triangle wave 0..1000..0 over a period, a libm-free stand-in for sin(). */
static uint32_t triangle(uint32_t phase, uint32_t period)
{
    uint32_t p = phase % period;
    uint32_t half = period / 2u;
    return (p < half) ? ((p * 1000u) / half) : (((period - p) * 1000u) / half);
}

static void simulate(ecu_t *e)
{
    bool driving = (e->faults & ECU_SIM_DRIVING) != 0u;
    int32_t target;

    e->sim_phase++;
    if (driving) {
        e->rpm = (uint16_t)(1500u + ((triangle(e->sim_phase, 120u) * 15u) / 10u) + noise(e, 40u));
        e->speed_kmh = (uint8_t)(40u + ((triangle(e->sim_phase, 120u) * 50u) / 1000u));
    } else {
        e->rpm = (uint16_t)(760u + noise(e, 40u));
        e->speed_kmh = 0u;
    }

    target = ((e->faults & ECU_FAULT_OVERHEAT) != 0u) ? 125000 : 90000;
    if (e->fan_on) {
        target -= (int32_t)e->fan_duty * 150;   /* full fan: -15 degC */
    }
    e->coolant_mdeg += (target - e->coolant_mdeg) / 40;

    e->voltage_mv = ((e->faults & ECU_FAULT_LOW_VOLTAGE) != 0u)
                        ? (uint16_t)(10800u + noise(e, 100u))
                        : (uint16_t)(14050u + noise(e, 100u));
    e->wheel_signal_ok = ((e->faults & ECU_FAULT_WHEEL_SENSOR) == 0u);
}

/* Monitors: each reports a pre-debounced result every 100 ms. */
static void run_monitors(ecu_t *e)
{
    dtc_report(&e->dtcs, DTC_IDX_P0217,
               (e->coolant_mdeg > 110000) ? DTC_RESULT_PREFAILED : DTC_RESULT_PREPASSED);
    dtc_report(&e->dtcs, DTC_IDX_P0562,
               (e->voltage_mv < 11500u) ? DTC_RESULT_PREFAILED : DTC_RESULT_PREPASSED);
    dtc_report(&e->dtcs, DTC_IDX_C0035,
               e->wheel_signal_ok ? DTC_RESULT_PASSED : DTC_RESULT_FAILED);
}

size_t ecu_on_request(ecu_t *ecu, const uint8_t *req, size_t len, bool functional,
                      uint32_t now_ms, uint8_t *resp, size_t cap)
{
    ecu->now = now_ms;
    return uds_server_process(&ecu->uds, req, len, functional, now_ms, resp, cap);
}

size_t ecu_tick(ecu_t *ecu, uint32_t now_ms, uint8_t *resp, size_t cap)
{
    ecu->now = now_ms;
    while (ecu->app_running && time_reached(now_ms, ecu->next_sim)) {
        ecu->next_sim += 100u;
        simulate(ecu);
        run_monitors(ecu);
    }
    return uds_server_poll(&ecu->uds, now_ms, resp, cap);
}

bool ecu_take_status_frame(ecu_t *ecu, uint32_t now_ms, osp_can_frame_t *frame)
{
    int32_t t;
    bool mil = false;
    size_t i;

    if ((!ecu->app_running) || (!time_reached(now_ms, ecu->next_status))) {
        return false;
    }
    ecu->next_status = now_ms + ECU_STATUS_PERIOD_MS;
    if (!ecu->uds.comm_tx_enabled) {
        return false;                    /* silenced by CommunicationControl */
    }
    for (i = 0u; i < ECU_NUM_DTCS; i++) {
        if ((ecu->nvm->dtcs[i].status & DTC_WIR) != 0u) {
            mil = true;
        }
    }
    t = (ecu->coolant_mdeg / 1000) + 40;
    (void)memset(frame, 0, sizeof *frame);
    frame->id = ECU_CAN_STATUS;
    frame->dlc = 8u;
    frame->data[0] = (uint8_t)(ecu->rpm >> 8);
    frame->data[1] = (uint8_t)ecu->rpm;
    frame->data[2] = ecu->speed_kmh;
    frame->data[3] = (uint8_t)((t < 0) ? 0 : ((t > 255) ? 255 : t));
    frame->data[4] = (uint8_t)(ecu->voltage_mv / 100u);
    frame->data[5] = (uint8_t)((mil ? 0x01u : 0x00u) | (ecu->fan_on ? 0x02u : 0x00u));
    /* AUTOSAR-E2E-style protection: alive counter + CRC-8 SAE J1850. */
    frame->data[6] = (uint8_t)(ecu->alive_counter & 0x0Fu);
    ecu->alive_counter++;
    frame->data[7] = ecu_crc8_j1850(frame->data, 7u);
    return true;
}
