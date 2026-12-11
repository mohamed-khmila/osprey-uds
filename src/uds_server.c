/*
 * uds_server.c - ISO 14229-1 request dispatcher and service handlers.
 *
 * Every handler follows the NRC evaluation order of ISO 14229-1 (section
 * 7.5, "general server response behaviour"), simplified:
 *
 *   1. service supported?                       -> 0x11
 *   2. service allowed in this session?         -> 0x7F
 *   3. long enough to carry a sub-function?     -> 0x13
 *   4. sub-function supported?                  -> 0x12
 *   5. sub-function allowed in this session?    -> 0x7E
 *   6. exact length / format correct?           -> 0x13
 *   7. security, conditions, sequence, range    -> 0x33, 0x22, 0x24, 0x31
 *
 * Handlers write their positive response into a bounded buffer (resp_t) and
 * return UDS_OK, or return an NRC and write nothing.
 */
#include "osprey/uds.h"

#include <string.h>

#include "osprey/crypto.h"

typedef struct {
    uint8_t *buf;
    size_t   cap;
    size_t   len;
    bool     overflow;
    bool     suppress;  /* suppressPosRspMsgIndicationBit was set */
} resp_t;

static void put(resp_t *r, uint8_t b)
{
    if (r->len < r->cap) {
        r->buf[r->len] = b;
        r->len++;
    } else {
        r->overflow = true;
    }
}

static void put16(resp_t *r, uint16_t v)
{
    put(r, (uint8_t)(v >> 8));
    put(r, (uint8_t)v);
}

static void put24(resp_t *r, uint32_t v)
{
    put(r, (uint8_t)(v >> 16));
    put(r, (uint8_t)(v >> 8));
    put(r, (uint8_t)v);
}

static uint16_t get16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint8_t session_bit(uint8_t session)
{
    uint8_t bit = 0u;
    if ((session >= 1u) && (session <= 3u)) {
        bit = (uint8_t)(1u << (session - 1u));
    }
    return bit;
}

static bool allowed_in(const uds_server_t *s, uint8_t mask)
{
    return (mask & session_bit(s->session)) != 0u;
}

static bool security_ok(const uds_server_t *s, uint8_t level)
{
    return (level == 0u) || (s->unlocked_level == level);
}

static bool uds_time_reached(uint32_t now, uint32_t deadline)
{
    /* Modular arithmetic: "reached" means less than half the range ahead. */
    return (uint32_t)(now - deadline) < 0x80000000u;
}

/* --------------------------------------------------------- session */

static void enter_session(uds_server_t *s, uint8_t session)
{
    /* ISO 14229-1 9.2: every transition except default->default locks the
     * server again and ends any running download. */
    if (!((s->session == UDS_SESSION_DEFAULT) && (session == UDS_SESSION_DEFAULT))) {
        s->unlocked_level = 0u;
        s->seed_level = 0u;
        s->dl_active = false;
    }
    if (session == UDS_SESSION_DEFAULT) {
        /* Effects of 0x28 and 0x85 only live in non-default sessions. */
        s->comm_tx_enabled = true;
        if (s->cfg->dtcs != NULL) {
            s->cfg->dtcs->setting_enabled = true;
        }
    }
    s->session = session;
}

void uds_server_init(uds_server_t *s, const uds_server_config_t *cfg, void *app,
                     uint32_t now_ms)
{
    (void)memset(s, 0, sizeof *s);
    s->cfg = cfg;
    s->app = app;
    s->session = UDS_SESSION_DEFAULT;
    s->comm_tx_enabled = true;
    s->s3_deadline = now_ms + UDS_S3_SERVER_MS;
}

bool uds_server_take_reset(uds_server_t *s, uint8_t *type)
{
    bool r = s->reset_requested;
    if (r) {
        *type = s->reset_type;
        s->reset_requested = false;
    }
    return r;
}

/* 0x10 DiagnosticSessionControl */
static uds_nrc_t svc_session(uds_server_t *s, const uint8_t *req, size_t len, resp_t *r)
{
    uint8_t sf;
    uds_nrc_t nrc;
    if (len != 2u) {
        return UDS_NRC_INCORRECT_LENGTH;
    }
    sf = (uint8_t)(req[1] & 0x7Fu);
    if ((sf < UDS_SESSION_DEFAULT) || (sf > UDS_SESSION_EXTENDED)) {
        return UDS_NRC_SUBFUNCTION_NOT_SUPPORTED;
    }
    /* OEM rule shared by most flash specifications: the programming
     * session is only reachable from the extended session. */
    if ((sf == UDS_SESSION_PROGRAMMING) && (s->session == UDS_SESSION_DEFAULT)) {
        return UDS_NRC_SUBFUNCTION_NOT_SUPPORTED_IN_SESSION;
    }
    if (s->cfg->session_check != NULL) {
        nrc = s->cfg->session_check(s->app, sf);
        if (nrc != UDS_OK) {
            return nrc;
        }
    }
    enter_session(s, sf);
    put(r, sf);
    put16(r, (uint16_t)UDS_P2_SERVER_MS);
    put16(r, (uint16_t)(UDS_P2_STAR_SERVER_MS / 10u));
    return UDS_OK;
}

/* 0x11 ECUReset */
static uds_nrc_t svc_reset(uds_server_t *s, const uint8_t *req, size_t len, resp_t *r)
{
    uint8_t sf;
    if (len != 2u) {
        return UDS_NRC_INCORRECT_LENGTH;
    }
    sf = (uint8_t)(req[1] & 0x7Fu);
    if ((sf != 0x01u) && (sf != 0x02u) && (sf != 0x03u)) {
        return UDS_NRC_SUBFUNCTION_NOT_SUPPORTED;
    }
    if (s->dl_active) {
        return UDS_NRC_CONDITIONS_NOT_CORRECT;
    }
    s->reset_requested = true;
    s->reset_type = sf;
    put(r, sf);
    return UDS_OK;
}

/* 0x3E TesterPresent */
static uds_nrc_t svc_tester_present(const uint8_t *req, size_t len, resp_t *r)
{
    if (len != 2u) {
        return UDS_NRC_INCORRECT_LENGTH;
    }
    if ((req[1] & 0x7Fu) != 0x00u) {
        return UDS_NRC_SUBFUNCTION_NOT_SUPPORTED;
    }
    put(r, 0x00u);
    return UDS_OK;
}

/* ------------------------------------------------------ security 0x27 */

void uds_compute_key(const uint8_t *secret, size_t secret_len,
                     const uint8_t seed[UDS_SEED_LEN], uint8_t key[UDS_KEY_LEN])
{
    uint8_t mac[OSP_SHA256_LEN];
    osp_hmac_sha256(secret, secret_len, seed, UDS_SEED_LEN, mac);
    (void)memcpy(key, mac, UDS_KEY_LEN);
}

static const uds_security_level_t *find_level(const uds_server_t *s, uint8_t level)
{
    size_t i;
    const uds_security_level_t *found = NULL;
    for (i = 0u; i < s->cfg->n_levels; i++) {
        if (s->cfg->levels[i].level == level) {
            found = &s->cfg->levels[i];
            break;
        }
    }
    return found;
}

static uds_nrc_t svc_security(uds_server_t *s, const uint8_t *req, size_t len,
                              uint32_t now_ms, resp_t *r)
{
    uint8_t sf;
    uint8_t level;
    const uds_security_level_t *lv;
    size_t i;

    if (len < 2u) {
        return UDS_NRC_INCORRECT_LENGTH;
    }
    sf = (uint8_t)(req[1] & 0x7Fu);
    level = ((sf & 1u) != 0u) ? sf : (uint8_t)(sf - 1u);
    lv = find_level(s, level);
    if ((sf == 0u) || (lv == NULL)) {
        return UDS_NRC_SUBFUNCTION_NOT_SUPPORTED;
    }
    if (!allowed_in(s, lv->sessions)) {
        return UDS_NRC_SUBFUNCTION_NOT_SUPPORTED_IN_SESSION;
    }

    if ((sf & 1u) != 0u) {
        /* requestSeed */
        if (len != 2u) {
            return UDS_NRC_INCORRECT_LENGTH;
        }
        if (s->delay_active) {
            if (!uds_time_reached(now_ms, s->delay_until)) {
                return UDS_NRC_REQUIRED_TIME_DELAY_NOT_EXPIRED;
            }
            s->delay_active = false;
            s->failed_attempts = 0u;
        }
        put(r, sf);
        if (s->unlocked_level == level) {
            /* Already unlocked: ISO says answer with an all-zero seed. */
            for (i = 0u; i < UDS_SEED_LEN; i++) {
                put(r, 0u);
            }
            s->seed_level = 0u;
        } else {
            s->cfg->random(s->app, s->seed, UDS_SEED_LEN);
            s->seed_level = level;
            for (i = 0u; i < UDS_SEED_LEN; i++) {
                put(r, s->seed[i]);
            }
        }
        return UDS_OK;
    }

    /* sendKey */
    if (len != (2u + UDS_KEY_LEN)) {
        return UDS_NRC_INCORRECT_LENGTH;
    }
    if (s->seed_level != level) {
        return UDS_NRC_REQUEST_SEQUENCE_ERROR;
    }
    {
        uint8_t expected[UDS_KEY_LEN];
        uds_compute_key(lv->secret, lv->secret_len, s->seed, expected);
        s->seed_level = 0u;             /* a seed is good for one attempt */
        if (osp_ct_equal(expected, &req[2], UDS_KEY_LEN) == 0) {
            s->failed_attempts++;
            if (s->failed_attempts >= UDS_MAX_ATTEMPTS) {
                s->delay_active = true;
                s->delay_until = now_ms + UDS_SECURITY_DELAY_MS;
                return UDS_NRC_EXCEEDED_NUMBER_OF_ATTEMPTS;
            }
            return UDS_NRC_INVALID_KEY;
        }
    }
    s->failed_attempts = 0u;
    s->unlocked_level = level;
    put(r, sf);
    return UDS_OK;
}

/* 0x28 CommunicationControl */
static uds_nrc_t svc_comm_control(uds_server_t *s, const uint8_t *req, size_t len, resp_t *r)
{
    uint8_t sf;
    if (len != 3u) {
        return UDS_NRC_INCORRECT_LENGTH;
    }
    sf = (uint8_t)(req[1] & 0x7Fu);
    if (sf > 0x03u) {
        return UDS_NRC_SUBFUNCTION_NOT_SUPPORTED;
    }
    if ((req[2] & 0x03u) == 0u) {
        return UDS_NRC_REQUEST_OUT_OF_RANGE;   /* communicationType */
    }
    /* 00 enableRxAndTx, 01 enableRxAndDisableTx,
     * 02 disableRxAndEnableTx, 03 disableRxAndTx */
    s->comm_tx_enabled = (sf == 0x00u) || (sf == 0x02u);
    put(r, sf);
    return UDS_OK;
}

/* 0x85 ControlDTCSetting */
static uds_nrc_t svc_dtc_setting(uds_server_t *s, const uint8_t *req, size_t len, resp_t *r)
{
    uint8_t sf;
    if (len < 2u) {
        return UDS_NRC_INCORRECT_LENGTH;
    }
    sf = (uint8_t)(req[1] & 0x7Fu);
    if ((sf != 0x01u) && (sf != 0x02u)) {
        return UDS_NRC_SUBFUNCTION_NOT_SUPPORTED;
    }
    if (s->cfg->dtcs == NULL) {
        return UDS_NRC_CONDITIONS_NOT_CORRECT;
    }
    s->cfg->dtcs->setting_enabled = (sf == 0x01u);
    put(r, sf);
    return UDS_OK;
}

/* ------------------------------------------------------ data by id */

static const uds_did_entry_t *find_did(const uds_server_t *s, uint16_t did)
{
    size_t i;
    const uds_did_entry_t *found = NULL;
    for (i = 0u; i < s->cfg->n_dids; i++) {
        if (s->cfg->dids[i].did == did) {
            found = &s->cfg->dids[i];
            break;
        }
    }
    return found;
}

/* 0x22 ReadDataByIdentifier: one or more DIDs per request */
static uds_nrc_t svc_read_did(uds_server_t *s, const uint8_t *req, size_t len, resp_t *r)
{
    size_t i;
    size_t supported = 0u;
    uint8_t tmp[64];

    if ((len < 3u) || (((len - 1u) % 2u) != 0u)) {
        return UDS_NRC_INCORRECT_LENGTH;
    }
    for (i = 1u; i < len; i += 2u) {
        uint16_t did = get16(&req[i]);
        const uds_did_entry_t *e = find_did(s, did);
        if ((e != NULL) && allowed_in(s, e->read_sessions) && (e->read != NULL) &&
            (e->len <= sizeof tmp)) {
            uds_nrc_t nrc = e->read(s->app, did, tmp);
            size_t k;
            if (nrc != UDS_OK) {
                return nrc;
            }
            put16(r, did);
            for (k = 0u; k < e->len; k++) {
                put(r, tmp[k]);
            }
            supported++;
        }
    }
    if (supported == 0u) {
        return UDS_NRC_REQUEST_OUT_OF_RANGE;
    }
    return r->overflow ? UDS_NRC_RESPONSE_TOO_LONG : UDS_OK;
}

/* 0x2E WriteDataByIdentifier */
static uds_nrc_t svc_write_did(uds_server_t *s, const uint8_t *req, size_t len, resp_t *r)
{
    uint16_t did;
    const uds_did_entry_t *e;
    uds_nrc_t nrc;

    if (len < 4u) {
        return UDS_NRC_INCORRECT_LENGTH;
    }
    did = get16(&req[1]);
    e = find_did(s, did);
    if ((e == NULL) || (e->write == NULL) || (!allowed_in(s, e->write_sessions))) {
        return UDS_NRC_REQUEST_OUT_OF_RANGE;
    }
    if (len != (3u + (size_t)e->len)) {
        return UDS_NRC_INCORRECT_LENGTH;
    }
    if (!security_ok(s, e->write_security)) {
        return UDS_NRC_SECURITY_ACCESS_DENIED;
    }
    nrc = e->write(s->app, did, &req[3]);
    if (nrc == UDS_OK) {
        put16(r, did);
    }
    return nrc;
}

/* ------------------------------------------------------------- DTCs */

static bool dtc_matches(const dtc_state_t *st, uint8_t mask)
{
    return (st->status & mask & DTC_STATUS_AVAILABILITY_MASK) != 0u;
}

/* 0x14 ClearDiagnosticInformation */
static uds_nrc_t svc_clear_dtc(uds_server_t *s, const uint8_t *req, size_t len, resp_t *r)
{
    uint32_t group;
    (void)r;
    if (len != 4u) {
        return UDS_NRC_INCORRECT_LENGTH;
    }
    if (s->cfg->dtcs == NULL) {
        return UDS_NRC_CONDITIONS_NOT_CORRECT;
    }
    group = ((uint32_t)req[1] << 16) | ((uint32_t)req[2] << 8) | (uint32_t)req[3];
    /* No qualifier is removed: cfg is const, the DTC store it points to is
     * deliberately mutable (false positive, see docs/misra.md). */
    /* cppcheck-suppress misra-c2012-11.8 */
    if (!dtc_clear(s->cfg->dtcs, group)) {
        return UDS_NRC_REQUEST_OUT_OF_RANGE;
    }
    return UDS_OK;
}

/* 0x19 ReadDTCInformation - sub-functions 0x01, 0x02, 0x04, 0x06, 0x0A */
static uds_nrc_t svc_read_dtc(uds_server_t *s, const uint8_t *req, size_t len, resp_t *r)
{
    dtc_store_t *store = s->cfg->dtcs;
    uint8_t sf;
    size_t i;

    if (len < 2u) {
        return UDS_NRC_INCORRECT_LENGTH;
    }
    if (store == NULL) {
        return UDS_NRC_CONDITIONS_NOT_CORRECT;
    }
    sf = (uint8_t)(req[1] & 0x7Fu);

    if ((sf == 0x01u) || (sf == 0x02u)) {
        /* reportNumberOfDTCByStatusMask / reportDTCByStatusMask */
        uint8_t mask;
        uint16_t count = 0u;
        if (len != 3u) {
            return UDS_NRC_INCORRECT_LENGTH;
        }
        mask = req[2];
        put(r, sf);
        put(r, (uint8_t)DTC_STATUS_AVAILABILITY_MASK);
        if (sf == 0x01u) {
            for (i = 0u; i < store->count; i++) {
                if (dtc_matches(&store->states[i], mask)) {
                    count++;
                }
            }
            put(r, 0x01u);          /* DTCFormatIdentifier: ISO 14229-1 */
            put16(r, count);
        } else {
            for (i = 0u; i < store->count; i++) {
                if (dtc_matches(&store->states[i], mask)) {
                    put24(r, store->defs[i].code);
                    put(r, store->states[i].status);
                }
            }
        }
    } else if (sf == 0x0Au) {
        /* reportSupportedDTC */
        if (len != 2u) {
            return UDS_NRC_INCORRECT_LENGTH;
        }
        put(r, sf);
        put(r, (uint8_t)DTC_STATUS_AVAILABILITY_MASK);
        for (i = 0u; i < store->count; i++) {
            put24(r, store->defs[i].code);
            put(r, store->states[i].status);
        }
    } else if ((sf == 0x04u) || (sf == 0x06u)) {
        /* reportDTCSnapshotRecordByDTCNumber / reportDTCExtDataRecordByDTCNumber */
        uint32_t code;
        uint8_t rec;
        int idx;
        const dtc_state_t *st;
        if (len != 6u) {
            return UDS_NRC_INCORRECT_LENGTH;
        }
        code = ((uint32_t)req[2] << 16) | ((uint32_t)req[3] << 8) | (uint32_t)req[4];
        rec = req[5];
        idx = dtc_find(store, code);
        if (idx < 0) {
            return UDS_NRC_REQUEST_OUT_OF_RANGE;
        }
        st = &store->states[(size_t)idx];
        put(r, sf);
        put24(r, code);
        put(r, st->status);
        if (sf == 0x04u) {
            if ((rec != 0x01u) && (rec != 0xFFu)) {
                return UDS_NRC_REQUEST_OUT_OF_RANGE;
            }
            if (st->snapshot_len != 0u) {
                put(r, 0x01u);       /* DTCSnapshotRecordNumber */
                for (i = 0u; i < st->snapshot_len; i++) {
                    put(r, st->snapshot[i]);
                }
            }
        } else {
            /* 0x01 occurrence counter, 0x02 aging counter, 0x03 FDC */
            if ((rec == 0u) || ((rec > 0x03u) && (rec != 0xFFu))) {
                return UDS_NRC_REQUEST_OUT_OF_RANGE;
            }
            if ((rec == 0x01u) || (rec == 0xFFu)) {
                put(r, 0x01u);
                put(r, st->occurrences);
            }
            if ((rec == 0x02u) || (rec == 0xFFu)) {
                put(r, 0x02u);
                put(r, st->aging_counter);
            }
            if ((rec == 0x03u) || (rec == 0xFFu)) {
                put(r, 0x03u);
                put(r, (uint8_t)(int8_t)((st->fdc > 127) ? 127 : st->fdc));
            }
        }
    } else {
        return UDS_NRC_SUBFUNCTION_NOT_SUPPORTED;
    }
    return r->overflow ? UDS_NRC_RESPONSE_TOO_LONG : UDS_OK;
}

/* --------------------------------------------------------- routines */

static const uds_routine_entry_t *find_routine(const uds_server_t *s, uint16_t rid)
{
    size_t i;
    const uds_routine_entry_t *found = NULL;
    for (i = 0u; i < s->cfg->n_routines; i++) {
        if (s->cfg->routines[i].rid == rid) {
            found = &s->cfg->routines[i];
            break;
        }
    }
    return found;
}

/* 0x31 RoutineControl */
static uds_nrc_t svc_routine(uds_server_t *s, const uint8_t *req, size_t len,
                             uint32_t now_ms, resp_t *r)
{
    uint8_t sf;
    uint16_t rid;
    const uds_routine_entry_t *e;
    uds_routine_fn fn = NULL;
    uint8_t out[32];
    size_t out_len = 0u;
    uds_nrc_t nrc;
    size_t i;

    if (len < 4u) {
        return UDS_NRC_INCORRECT_LENGTH;
    }
    sf = (uint8_t)(req[1] & 0x7Fu);
    if ((sf < UDS_ROUTINE_START) || (sf > UDS_ROUTINE_RESULTS)) {
        return UDS_NRC_SUBFUNCTION_NOT_SUPPORTED;
    }
    rid = get16(&req[2]);
    e = find_routine(s, rid);
    if ((e == NULL) || (!allowed_in(s, e->sessions))) {
        return UDS_NRC_REQUEST_OUT_OF_RANGE;
    }
    if (!security_ok(s, e->security)) {
        return UDS_NRC_SECURITY_ACCESS_DENIED;
    }
    if (sf == UDS_ROUTINE_START) {
        fn = e->start;
    } else if (sf == UDS_ROUTINE_STOP) {
        fn = e->stop;
    } else {
        fn = e->results;
    }
    if (fn == NULL) {
        return UDS_NRC_SUBFUNCTION_NOT_SUPPORTED;
    }
    nrc = fn(s->app, sf, &req[4], len - 4u, out, &out_len);
    if ((nrc == UDS_NRC_RESPONSE_PENDING) && (e->poll != NULL)) {
        s->pending = e;
        s->pending_next_78 = now_ms + UDS_PENDING_REPEAT_MS;
        return UDS_NRC_RESPONSE_PENDING;
    }
    if (nrc != UDS_OK) {
        return nrc;
    }
    put(r, sf);
    put16(r, rid);
    for (i = 0u; (i < out_len) && (i < sizeof out); i++) {
        put(r, out[i]);
    }
    return UDS_OK;
}

/* -------------------------------------------------------- download */

static uint32_t get_be(const uint8_t *p, size_t n)
{
    uint32_t v = 0u;
    size_t i;
    for (i = 0u; i < n; i++) {
        v = (v << 8) | (uint32_t)p[i];
    }
    return v;
}

/* 0x34 RequestDownload */
static uds_nrc_t svc_request_download(uds_server_t *s, const uint8_t *req, size_t len, resp_t *r)
{
    const uds_download_t *dl = s->cfg->download;
    size_t addr_n;
    size_t size_n;
    uint32_t addr;
    uint32_t size;
    uds_nrc_t nrc;

    if (len < 3u) {
        return UDS_NRC_INCORRECT_LENGTH;
    }
    addr_n = (size_t)(req[2] & 0x0Fu);
    size_n = (size_t)(req[2] >> 4);
    if ((addr_n == 0u) || (addr_n > 4u) || (size_n == 0u) || (size_n > 4u)) {
        return UDS_NRC_REQUEST_OUT_OF_RANGE;
    }
    if (len != (3u + addr_n + size_n)) {
        return UDS_NRC_INCORRECT_LENGTH;
    }
    if (dl == NULL) {
        return UDS_NRC_UPLOAD_DOWNLOAD_NOT_ACCEPTED;
    }
    if (!security_ok(s, dl->security)) {
        return UDS_NRC_SECURITY_ACCESS_DENIED;
    }
    if (req[1] != 0x00u) {
        return UDS_NRC_REQUEST_OUT_OF_RANGE;  /* no compression/encryption */
    }
    if (s->dl_active) {
        return UDS_NRC_CONDITIONS_NOT_CORRECT;
    }
    addr = get_be(&req[3], addr_n);
    size = get_be(&req[3u + addr_n], size_n);
    if ((size == 0u) || (addr < dl->start) || ((addr - dl->start) > dl->size) ||
        (size > (dl->size - (addr - dl->start)))) {
        return UDS_NRC_REQUEST_OUT_OF_RANGE;
    }
    if (dl->begin != NULL) {
        nrc = dl->begin(s->app, addr, size);
        if (nrc != UDS_OK) {
            return nrc;
        }
    }
    s->dl_active = true;
    s->dl_addr = addr;
    s->dl_size = size;
    s->dl_received = 0u;
    s->dl_next_bsc = 1u;
    s->dl_any_block = false;
    put(r, 0x20u);                       /* lengthFormatIdentifier: 2 bytes */
    put16(r, dl->max_block_len);
    return UDS_OK;
}

/* 0x36 TransferData */
static uds_nrc_t svc_transfer_data(uds_server_t *s, const uint8_t *req, size_t len, resp_t *r)
{
    const uds_download_t *dl = s->cfg->download;
    uint8_t bsc;
    size_t n;
    uds_nrc_t nrc;

    if (!s->dl_active) {
        return UDS_NRC_REQUEST_SEQUENCE_ERROR;
    }
    if ((len < 2u) || (len > dl->max_block_len)) {
        return UDS_NRC_INCORRECT_LENGTH;
    }
    bsc = req[1];
    n = len - 2u;
    if (bsc == s->dl_next_bsc) {
        if ((size_t)(s->dl_size - s->dl_received) < n) {
            return UDS_NRC_TRANSFER_DATA_SUSPENDED;
        }
        nrc = dl->write(s->app, s->dl_addr + s->dl_received, &req[2], n);
        if (nrc != UDS_OK) {
            return nrc;
        }
        s->dl_received += (uint32_t)n;
        s->dl_next_bsc = (uint8_t)(s->dl_next_bsc + 1u);   /* 0xFF wraps to 0x00 */
        s->dl_any_block = true;
    } else if (s->dl_any_block && (bsc == (uint8_t)(s->dl_next_bsc - 1u))) {
        /* Repeated block (the tester missed our response): acknowledge
         * again without programming it twice. */
    } else {
        return UDS_NRC_WRONG_BLOCK_SEQUENCE_COUNTER;
    }
    put(r, bsc);
    return UDS_OK;
}

/* 0x37 RequestTransferExit */
static uds_nrc_t svc_transfer_exit(uds_server_t *s, size_t len, resp_t *r)
{
    const uds_download_t *dl = s->cfg->download;
    uds_nrc_t nrc = UDS_OK;
    (void)r;
    if (len != 1u) {
        return UDS_NRC_INCORRECT_LENGTH;
    }
    if ((!s->dl_active) || (s->dl_received != s->dl_size)) {
        return UDS_NRC_REQUEST_SEQUENCE_ERROR;
    }
    if (dl->finish != NULL) {
        nrc = dl->finish(s->app);
    }
    s->dl_active = false;
    return nrc;
}

/* -------------------------------------------------------- dispatch */

typedef struct {
    uint8_t sid;
    uint8_t sessions;
    bool    has_subfunction;
} service_info_t;

static const service_info_t *find_service(uint8_t sid)
{
    static const service_info_t services[] = {
        { UDS_SID_DIAGNOSTIC_SESSION_CONTROL, UDS_IN_ALL,         true  },
        { UDS_SID_ECU_RESET,                  UDS_IN_ALL,         true  },
        { UDS_SID_CLEAR_DTC,                  UDS_IN_DEFAULT | UDS_IN_EXTENDED, false },
        { UDS_SID_READ_DTC_INFORMATION,       UDS_IN_DEFAULT | UDS_IN_EXTENDED, false },
        { UDS_SID_READ_DATA_BY_ID,            UDS_IN_ALL,         false },
        { UDS_SID_SECURITY_ACCESS,            UDS_IN_NON_DEFAULT, false },
        { UDS_SID_COMMUNICATION_CONTROL,      UDS_IN_NON_DEFAULT, true  },
        { UDS_SID_WRITE_DATA_BY_ID,           UDS_IN_ALL,         false },
        { UDS_SID_ROUTINE_CONTROL,            UDS_IN_ALL,         true  },
        { UDS_SID_REQUEST_DOWNLOAD,           UDS_IN_PROGRAMMING, false },
        { UDS_SID_TRANSFER_DATA,              UDS_IN_PROGRAMMING, false },
        { UDS_SID_REQUEST_TRANSFER_EXIT,      UDS_IN_PROGRAMMING, false },
        { UDS_SID_TESTER_PRESENT,             UDS_IN_ALL,         true  },
        { UDS_SID_CONTROL_DTC_SETTING,        UDS_IN_NON_DEFAULT, true  },
    };
    size_t i;
    const service_info_t *found = NULL;
    for (i = 0u; i < (sizeof(services) / sizeof(services[0])); i++) {
        if (services[i].sid == sid) {
            found = &services[i];
            break;
        }
    }
    return found;
}

static size_t negative(uint8_t sid, uds_nrc_t nrc, uint8_t *resp, size_t cap)
{
    size_t n = 0u;
    if (cap >= 3u) {
        resp[0] = UDS_NEGATIVE_RESPONSE;
        resp[1] = sid;
        resp[2] = (uint8_t)nrc;
        n = 3u;
    }
    return n;
}

static uds_nrc_t dispatch(uds_server_t *s, const uint8_t *req, size_t len,
                          uint32_t now_ms, resp_t *r)
{
    uds_nrc_t nrc;
    switch (req[0]) {
    case UDS_SID_DIAGNOSTIC_SESSION_CONTROL: nrc = svc_session(s, req, len, r); break;
    case UDS_SID_ECU_RESET:                  nrc = svc_reset(s, req, len, r); break;
    case UDS_SID_CLEAR_DTC:                  nrc = svc_clear_dtc(s, req, len, r); break;
    case UDS_SID_READ_DTC_INFORMATION:       nrc = svc_read_dtc(s, req, len, r); break;
    case UDS_SID_READ_DATA_BY_ID:            nrc = svc_read_did(s, req, len, r); break;
    case UDS_SID_SECURITY_ACCESS:            nrc = svc_security(s, req, len, now_ms, r); break;
    case UDS_SID_COMMUNICATION_CONTROL:      nrc = svc_comm_control(s, req, len, r); break;
    case UDS_SID_WRITE_DATA_BY_ID:           nrc = svc_write_did(s, req, len, r); break;
    case UDS_SID_ROUTINE_CONTROL:            nrc = svc_routine(s, req, len, now_ms, r); break;
    case UDS_SID_REQUEST_DOWNLOAD:           nrc = svc_request_download(s, req, len, r); break;
    case UDS_SID_TRANSFER_DATA:              nrc = svc_transfer_data(s, req, len, r); break;
    case UDS_SID_REQUEST_TRANSFER_EXIT:      nrc = svc_transfer_exit(s, len, r); break;
    case UDS_SID_TESTER_PRESENT:             nrc = svc_tester_present(req, len, r); break;
    case UDS_SID_CONTROL_DTC_SETTING:        nrc = svc_dtc_setting(s, req, len, r); break;
    default:                                 nrc = UDS_NRC_SERVICE_NOT_SUPPORTED; break;
    }
    return nrc;
}

size_t uds_server_process(uds_server_t *s, const uint8_t *req, size_t len,
                          bool functional, uint32_t now_ms,
                          uint8_t *resp, size_t cap)
{
    const service_info_t *svc;
    resp_t r;
    uds_nrc_t nrc;
    size_t out = 0u;

    if ((len == 0u) || (cap < 3u)) {
        return 0u;
    }
    s->s3_deadline = now_ms + UDS_S3_SERVER_MS;

    r.buf = resp;
    r.cap = cap;
    r.len = 1u;                          /* resp[0] = positive SID, below */
    r.overflow = false;
    r.suppress = false;

    svc = find_service(req[0]);
    if (s->pending != NULL) {
        nrc = UDS_NRC_BUSY_REPEAT_REQUEST;
    } else if (svc == NULL) {
        nrc = UDS_NRC_SERVICE_NOT_SUPPORTED;
    } else if (!allowed_in(s, svc->sessions)) {
        nrc = UDS_NRC_SERVICE_NOT_SUPPORTED_IN_SESSION;
    } else {
        if (svc->has_subfunction && (len >= 2u)) {
            r.suppress = ((req[1] & UDS_SUPPRESS_POS_RSP) != 0u);
        }
        nrc = dispatch(s, req, len, now_ms, &r);
    }

    if (nrc == UDS_OK) {
        if (r.overflow) {
            out = negative(req[0], UDS_NRC_RESPONSE_TOO_LONG, resp, cap);
        } else if (!r.suppress) {
            resp[0] = (uint8_t)(req[0] + UDS_POSITIVE_OFFSET);
            out = r.len;
        } else {
            out = 0u;                    /* suppressPosRspMsgIndicationBit */
        }
    } else {
        /* Functionally addressed requests must not flood the bus with
         * "not supported" answers from every ECU (ISO 14229-1 7.5). */
        bool quiet = functional &&
                     ((nrc == UDS_NRC_SERVICE_NOT_SUPPORTED) ||
                      (nrc == UDS_NRC_SUBFUNCTION_NOT_SUPPORTED) ||
                      (nrc == UDS_NRC_REQUEST_OUT_OF_RANGE) ||
                      (nrc == UDS_NRC_SUBFUNCTION_NOT_SUPPORTED_IN_SESSION) ||
                      (nrc == UDS_NRC_SERVICE_NOT_SUPPORTED_IN_SESSION));
        if (!quiet) {
            out = negative(req[0], nrc, resp, cap);
        }
    }
    return out;
}

size_t uds_server_poll(uds_server_t *s, uint32_t now_ms, uint8_t *resp, size_t cap)
{
    size_t out = 0u;

    if (s->pending != NULL) {
        const uds_routine_entry_t *e = s->pending;
        uint8_t data[32];
        size_t data_len = 0u;
        uds_nrc_t nrc = e->poll(s->app, data, &data_len);
        s->s3_deadline = now_ms + UDS_S3_SERVER_MS;   /* busy, not idle */
        if (nrc == UDS_NRC_RESPONSE_PENDING) {
            if (uds_time_reached(now_ms, s->pending_next_78)) {
                s->pending_next_78 = now_ms + UDS_PENDING_REPEAT_MS;
                out = negative(UDS_SID_ROUTINE_CONTROL, UDS_NRC_RESPONSE_PENDING, resp, cap);
            }
        } else {
            s->pending = NULL;
            if (nrc != UDS_OK) {
                out = negative(UDS_SID_ROUTINE_CONTROL, nrc, resp, cap);
            } else if ((4u + data_len) <= cap) {
                size_t i;
                resp[0] = (uint8_t)(UDS_SID_ROUTINE_CONTROL + UDS_POSITIVE_OFFSET);
                resp[1] = UDS_ROUTINE_START;
                resp[2] = (uint8_t)(e->rid >> 8);
                resp[3] = (uint8_t)e->rid;
                for (i = 0u; i < data_len; i++) {
                    resp[4u + i] = data[i];
                }
                out = 4u + data_len;
            } else {
                out = negative(UDS_SID_ROUTINE_CONTROL, UDS_NRC_RESPONSE_TOO_LONG, resp, cap);
            }
        }
    } else if ((s->session != UDS_SESSION_DEFAULT) && uds_time_reached(now_ms, s->s3_deadline)) {
        /* S3 expired: the tester went away, fall back to the safe state. */
        enter_session(s, UDS_SESSION_DEFAULT);
    } else {
        /* idle */
    }
    return out;
}

const char *uds_sid_name(uint8_t sid)
{
    const char *n;
    switch (sid) {
    case UDS_SID_DIAGNOSTIC_SESSION_CONTROL: n = "DiagnosticSessionControl"; break;
    case UDS_SID_ECU_RESET:                  n = "ECUReset"; break;
    case UDS_SID_CLEAR_DTC:                  n = "ClearDiagnosticInformation"; break;
    case UDS_SID_READ_DTC_INFORMATION:       n = "ReadDTCInformation"; break;
    case UDS_SID_READ_DATA_BY_ID:            n = "ReadDataByIdentifier"; break;
    case UDS_SID_SECURITY_ACCESS:            n = "SecurityAccess"; break;
    case UDS_SID_COMMUNICATION_CONTROL:      n = "CommunicationControl"; break;
    case UDS_SID_WRITE_DATA_BY_ID:           n = "WriteDataByIdentifier"; break;
    case UDS_SID_ROUTINE_CONTROL:            n = "RoutineControl"; break;
    case UDS_SID_REQUEST_DOWNLOAD:           n = "RequestDownload"; break;
    case UDS_SID_TRANSFER_DATA:              n = "TransferData"; break;
    case UDS_SID_REQUEST_TRANSFER_EXIT:      n = "RequestTransferExit"; break;
    case UDS_SID_TESTER_PRESENT:             n = "TesterPresent"; break;
    case UDS_SID_CONTROL_DTC_SETTING:        n = "ControlDTCSetting"; break;
    default:                                 n = "Unknown"; break;
    }
    return n;
}

const char *uds_nrc_name(uint8_t nrc)
{
    const char *n;
    switch (nrc) {
    case 0x10: n = "generalReject"; break;
    case 0x11: n = "serviceNotSupported"; break;
    case 0x12: n = "subFunctionNotSupported"; break;
    case 0x13: n = "incorrectMessageLengthOrInvalidFormat"; break;
    case 0x14: n = "responseTooLong"; break;
    case 0x21: n = "busyRepeatRequest"; break;
    case 0x22: n = "conditionsNotCorrect"; break;
    case 0x24: n = "requestSequenceError"; break;
    case 0x31: n = "requestOutOfRange"; break;
    case 0x33: n = "securityAccessDenied"; break;
    case 0x35: n = "invalidKey"; break;
    case 0x36: n = "exceededNumberOfAttempts"; break;
    case 0x37: n = "requiredTimeDelayNotExpired"; break;
    case 0x70: n = "uploadDownloadNotAccepted"; break;
    case 0x71: n = "transferDataSuspended"; break;
    case 0x72: n = "generalProgrammingFailure"; break;
    case 0x73: n = "wrongBlockSequenceCounter"; break;
    case 0x78: n = "requestCorrectlyReceived-ResponsePending"; break;
    case 0x7E: n = "subFunctionNotSupportedInActiveSession"; break;
    case 0x7F: n = "serviceNotSupportedInActiveSession"; break;
    default:   n = "unknown"; break;
    }
    return n;
}
