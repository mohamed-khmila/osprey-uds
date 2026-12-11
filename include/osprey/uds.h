/*
 * osprey/uds.h - ISO 14229-1 Unified Diagnostic Services, server side.
 *
 * The server is transport-agnostic: it receives a complete request (already
 * reassembled by ISO-TP) and writes a complete response into a buffer. All
 * ECU-specific knowledge (which data identifiers exist, what a routine does,
 * where flash lives) is supplied through configuration tables, much like an
 * AUTOSAR Dcm is configured from an ECU extract rather than edited by hand.
 *
 *   request  ->  uds_server_process()  ->  response (or nothing, if suppressed)
 *   time     ->  uds_server_poll()     ->  late responses (after NRC 0x78), S3 timeout
 */
#ifndef OSPREY_UDS_H
#define OSPREY_UDS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "osprey/dtc.h"

/* ---------------------------------------------------------- service ids */
#define UDS_SID_DIAGNOSTIC_SESSION_CONTROL 0x10u
#define UDS_SID_ECU_RESET                  0x11u
#define UDS_SID_CLEAR_DTC                  0x14u
#define UDS_SID_READ_DTC_INFORMATION       0x19u
#define UDS_SID_READ_DATA_BY_ID            0x22u
#define UDS_SID_SECURITY_ACCESS            0x27u
#define UDS_SID_COMMUNICATION_CONTROL      0x28u
#define UDS_SID_WRITE_DATA_BY_ID           0x2Eu
#define UDS_SID_ROUTINE_CONTROL            0x31u
#define UDS_SID_REQUEST_DOWNLOAD           0x34u
#define UDS_SID_TRANSFER_DATA              0x36u
#define UDS_SID_REQUEST_TRANSFER_EXIT      0x37u
#define UDS_SID_TESTER_PRESENT             0x3Eu
#define UDS_SID_CONTROL_DTC_SETTING        0x85u

#define UDS_NEGATIVE_RESPONSE 0x7Fu
#define UDS_POSITIVE_OFFSET   0x40u
#define UDS_SUPPRESS_POS_RSP  0x80u

/* ------------------------------------------------- negative responses */
typedef enum {
    UDS_OK                                   = 0x00, /* not an NRC: success */
    UDS_NRC_GENERAL_REJECT                   = 0x10,
    UDS_NRC_SERVICE_NOT_SUPPORTED            = 0x11,
    UDS_NRC_SUBFUNCTION_NOT_SUPPORTED        = 0x12,
    UDS_NRC_INCORRECT_LENGTH                 = 0x13,
    UDS_NRC_RESPONSE_TOO_LONG                = 0x14,
    UDS_NRC_BUSY_REPEAT_REQUEST              = 0x21,
    UDS_NRC_CONDITIONS_NOT_CORRECT           = 0x22,
    UDS_NRC_REQUEST_SEQUENCE_ERROR           = 0x24,
    UDS_NRC_REQUEST_OUT_OF_RANGE             = 0x31,
    UDS_NRC_SECURITY_ACCESS_DENIED           = 0x33,
    UDS_NRC_INVALID_KEY                      = 0x35,
    UDS_NRC_EXCEEDED_NUMBER_OF_ATTEMPTS      = 0x36,
    UDS_NRC_REQUIRED_TIME_DELAY_NOT_EXPIRED  = 0x37,
    UDS_NRC_UPLOAD_DOWNLOAD_NOT_ACCEPTED     = 0x70,
    UDS_NRC_TRANSFER_DATA_SUSPENDED          = 0x71,
    UDS_NRC_GENERAL_PROGRAMMING_FAILURE      = 0x72,
    UDS_NRC_WRONG_BLOCK_SEQUENCE_COUNTER     = 0x73,
    UDS_NRC_RESPONSE_PENDING                 = 0x78,
    UDS_NRC_SUBFUNCTION_NOT_SUPPORTED_IN_SESSION = 0x7E,
    UDS_NRC_SERVICE_NOT_SUPPORTED_IN_SESSION = 0x7F
} uds_nrc_t;

/* ----------------------------------------------------------- sessions */
#define UDS_SESSION_DEFAULT     0x01u
#define UDS_SESSION_PROGRAMMING 0x02u
#define UDS_SESSION_EXTENDED    0x03u

/* Session masks used in the configuration tables. */
#define UDS_IN_DEFAULT     0x01u
#define UDS_IN_PROGRAMMING 0x02u
#define UDS_IN_EXTENDED    0x04u
#define UDS_IN_ALL         0x07u
#define UDS_IN_NON_DEFAULT 0x06u

/* Timing advertised in the DiagnosticSessionControl response. */
#define UDS_P2_SERVER_MS       50u
#define UDS_P2_STAR_SERVER_MS  5000u
#define UDS_S3_SERVER_MS       5000u
#define UDS_PENDING_REPEAT_MS  2000u   /* re-send NRC 0x78 well inside P2* */

#define UDS_SEED_LEN 8u
#define UDS_KEY_LEN  8u
#define UDS_MAX_ATTEMPTS 3u
#define UDS_SECURITY_DELAY_MS 10000u

/* ------------------------------------------------------ configuration */
typedef uds_nrc_t (*uds_did_read_fn)(void *app, uint16_t did, uint8_t *out);
typedef uds_nrc_t (*uds_did_write_fn)(void *app, uint16_t did, const uint8_t *in);

typedef struct {
    uint16_t did;
    uint16_t len;              /* fixed record length in bytes          */
    uint8_t  read_sessions;    /* UDS_IN_* mask; 0 = not readable       */
    uint8_t  write_sessions;   /* UDS_IN_* mask; 0 = not writable       */
    uint8_t  write_security;   /* SecurityAccess level needed; 0 = none */
    uds_did_read_fn  read;
    uds_did_write_fn write;
} uds_did_entry_t;

#define UDS_ROUTINE_START   0x01u
#define UDS_ROUTINE_STOP    0x02u
#define UDS_ROUTINE_RESULTS 0x03u

/* A routine handler returns UDS_OK (write the status record into out),
 * an NRC, or UDS_NRC_RESPONSE_PENDING to have the server send 0x78 and
 * call poll() until the job ends. */
typedef uds_nrc_t (*uds_routine_fn)(void *app, uint8_t control, const uint8_t *opt,
                                    size_t opt_len, uint8_t *out, size_t *out_len);
typedef uds_nrc_t (*uds_routine_poll_fn)(void *app, uint8_t *out, size_t *out_len);

typedef struct {
    uint16_t rid;
    uint8_t  sessions;
    uint8_t  security;         /* level needed; 0 = none */
    uds_routine_fn      start;
    uds_routine_fn      stop;
    uds_routine_fn      results;
    uds_routine_poll_fn poll;  /* used after start() returned 0x78 */
} uds_routine_entry_t;

typedef struct {
    uint8_t        level;      /* odd requestSeed sub-function, e.g. 0x01, 0x11 */
    uint8_t        sessions;
    const uint8_t *secret;
    size_t         secret_len;
} uds_security_level_t;

/* Download (flash programming) hooks. */
typedef struct {
    uint32_t start;            /* first address that may be programmed */
    uint32_t size;             /* size of the programmable region      */
    uint8_t  security;         /* level needed for RequestDownload     */
    uint16_t max_block_len;    /* maxNumberOfBlockLength (incl. SID+BSC) */
    uds_nrc_t (*begin)(void *app, uint32_t addr, uint32_t size);
    uds_nrc_t (*write)(void *app, uint32_t addr, const uint8_t *data, size_t len);
    uds_nrc_t (*finish)(void *app);
} uds_download_t;

typedef struct {
    const uds_did_entry_t      *dids;
    size_t                      n_dids;
    const uds_routine_entry_t  *routines;
    size_t                      n_routines;
    const uds_security_level_t *levels;
    size_t                      n_levels;
    const uds_download_t       *download;      /* NULL = no flashing */
    dtc_store_t                *dtcs;          /* NULL = no DTC services */
    void (*random)(void *app, uint8_t *buf, size_t len);
    /* Optional: lets the application refuse a session change (e.g. no
     * programming session while the vehicle is moving). */
    uds_nrc_t (*session_check)(void *app, uint8_t session);
} uds_server_config_t;

/* ------------------------------------------------------------- state */
typedef struct {
    const uds_server_config_t *cfg;
    void    *app;

    uint8_t  session;
    uint32_t s3_deadline;

    uint8_t  unlocked_level;   /* 0 = locked */
    uint8_t  seed_level;       /* level of the outstanding seed, 0 = none */
    uint8_t  seed[UDS_SEED_LEN];
    uint8_t  failed_attempts;
    bool     delay_active;
    uint32_t delay_until;

    bool     comm_tx_enabled;  /* CommunicationControl state for normal msgs */

    bool     dl_active;
    uint32_t dl_addr;
    uint32_t dl_size;
    uint32_t dl_received;
    uint8_t  dl_next_bsc;
    bool     dl_any_block;

    const uds_routine_entry_t *pending;
    uint32_t pending_next_78;

    bool     reset_requested;
    uint8_t  reset_type;
} uds_server_t;

void uds_server_init(uds_server_t *s, const uds_server_config_t *cfg, void *app,
                     uint32_t now_ms);

/* Handle one request. Returns the response length (0 = no response). */
size_t uds_server_process(uds_server_t *s, const uint8_t *req, size_t len,
                          bool functional, uint32_t now_ms,
                          uint8_t *resp, size_t cap);

/* Drive timers. May produce a response (repeated 0x78 or the final answer
 * of a pending job). Returns its length or 0. */
size_t uds_server_poll(uds_server_t *s, uint32_t now_ms, uint8_t *resp, size_t cap);

/* True once after an accepted ECUReset; the platform performs the reset
 * after the positive response has left the ECU. */
bool uds_server_take_reset(uds_server_t *s, uint8_t *type);

/* Key the tester must send for a seed (exposed for the unit tests and
 * documentation; the Python tester implements the same function). */
void uds_compute_key(const uint8_t *secret, size_t secret_len,
                     const uint8_t seed[UDS_SEED_LEN], uint8_t key[UDS_KEY_LEN]);

const char *uds_sid_name(uint8_t sid);
const char *uds_nrc_name(uint8_t nrc);

#endif /* OSPREY_UDS_H */
