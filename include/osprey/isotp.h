/*
 * osprey/isotp.h - ISO 15765-2 (ISO-TP) transport protocol, classic CAN,
 * normal 11/29-bit addressing.
 *
 * A UDS message can be up to 4095 bytes long, but a classic CAN frame
 * carries 8. ISO-TP closes that gap by splitting a message into
 *
 *   Single Frame (SF)       0x0L  + up to 7 bytes          (L = length)
 *   First Frame  (FF)       0x1LLL + first 6 bytes         (LLL = 12-bit length)
 *   Consecutive Frame (CF)  0x2N  + next 7 bytes           (N = sequence 0..F)
 *   Flow Control (FC)       0x3S BS STmin                  (sent by receiver)
 *
 * The implementation is a pair of non-blocking state machines (one for
 * sending, one for receiving). Nothing here sleeps or reads a clock: the
 * caller feeds received frames with isotp_on_can_frame() and calls
 * isotp_poll() regularly, always passing the current time in milliseconds.
 * That makes every timing rule (N_Bs, N_Cr, STmin) testable without real
 * time passing.
 */
#ifndef OSPREY_ISOTP_H
#define OSPREY_ISOTP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "osprey/can.h"

#ifndef ISOTP_MAX_PAYLOAD
#define ISOTP_MAX_PAYLOAD 4095u   /* largest length a 12-bit FF can carry */
#endif

typedef enum {
    ISOTP_OK = 0,
    ISOTP_ERR_BUSY,          /* a transmission is already in progress        */
    ISOTP_ERR_LENGTH,        /* payload empty or larger than the buffer       */
    ISOTP_ERR_TX,            /* the platform refused the frame                */
    ISOTP_ERR_TIMEOUT_BS,    /* N_Bs: no Flow Control after FF / block        */
    ISOTP_ERR_TIMEOUT_CR,    /* N_Cr: no Consecutive Frame in time            */
    ISOTP_ERR_WRONG_SN,      /* CF sequence number out of order               */
    ISOTP_ERR_OVERFLOW,      /* receiver answered FC.OVFLW                    */
    ISOTP_ERR_INVALID_FS,    /* FC with a reserved flow status                */
    ISOTP_ERR_WFT_OVRN,      /* too many FC.WAIT in a row                     */
    ISOTP_ERR_UNEXP_PDU      /* new SF/FF interrupted a reception             */
} isotp_result_t;

typedef struct {
    uint32_t tx_id;          /* CAN id we transmit on (e.g. 0x7E8)            */
    uint32_t rx_id;          /* CAN id we listen to   (e.g. 0x7E0)            */
    uint8_t  block_size;     /* BS we advertise as receiver (0 = unlimited)   */
    uint8_t  st_min;         /* STmin we advertise as receiver (raw encoding) */
    uint8_t  wft_max;        /* FC.WAIT frames we tolerate as sender          */
    bool     use_padding;    /* pad every frame to 8 bytes                    */
    uint8_t  padding_byte;   /* typically 0xCC or 0xAA                        */
    uint16_t n_bs_ms;        /* time to wait for FC as sender                 */
    uint16_t n_cr_ms;        /* time to wait for CF as receiver               */
} isotp_config_t;

/* Called when a complete message has arrived. */
typedef void (*isotp_rx_fn)(void *user, const uint8_t *data, size_t len);
/* Called when a transmission ends, successfully or not. */
typedef void (*isotp_txdone_fn)(void *user, isotp_result_t result);
/* Called when a reception is aborted (timeout, bad sequence...). */
typedef void (*isotp_rxerr_fn)(void *user, isotp_result_t result);

typedef enum { ISOTP_TX_IDLE, ISOTP_TX_WAIT_FC, ISOTP_TX_SEND_CF } isotp_tx_state_t;
typedef enum { ISOTP_RX_IDLE, ISOTP_RX_RECEIVING } isotp_rx_state_t;

typedef struct {
    isotp_config_t cfg;
    osp_can_tx_fn  can_tx;
    void          *can_ctx;
    isotp_rx_fn     on_rx;
    isotp_txdone_fn on_tx_done;
    isotp_rxerr_fn  on_rx_error;
    void           *user;

    /* sender side */
    isotp_tx_state_t tx_state;
    uint8_t  tx_buf[ISOTP_MAX_PAYLOAD];
    size_t   tx_len;
    size_t   tx_off;
    uint8_t  tx_sn;
    uint8_t  tx_bs;          /* BS granted by the remote receiver   */
    uint8_t  tx_bs_left;     /* CFs left before we need another FC  */
    uint32_t tx_gap_ms;      /* STmin granted by the remote, in ms  */
    uint32_t tx_deadline;    /* N_Bs expiry while waiting for FC    */
    uint32_t tx_next_cf;     /* earliest time for the next CF       */
    uint8_t  tx_wft;

    /* receiver side */
    isotp_rx_state_t rx_state;
    uint8_t  rx_buf[ISOTP_MAX_PAYLOAD];
    size_t   rx_len;
    size_t   rx_off;
    uint8_t  rx_sn;
    uint8_t  rx_bs_count;
    uint32_t rx_deadline;
} isotp_link_t;

/* Reasonable defaults for a diagnostic link (BS 8, STmin 0, pad 0xCC). */
void isotp_default_config(isotp_config_t *cfg, uint32_t tx_id, uint32_t rx_id);

void isotp_init(isotp_link_t *link, const isotp_config_t *cfg,
                osp_can_tx_fn can_tx, void *can_ctx);
void isotp_set_callbacks(isotp_link_t *link, isotp_rx_fn on_rx,
                         isotp_txdone_fn on_tx_done, isotp_rxerr_fn on_rx_error,
                         void *user);

/* Start sending a message. Single frames complete immediately. */
isotp_result_t isotp_send(isotp_link_t *link, const uint8_t *data, size_t len,
                          uint32_t now_ms);

/* Feed every received CAN frame; frames for other ids are ignored. */
void isotp_on_can_frame(isotp_link_t *link, const osp_can_frame_t *frame,
                        uint32_t now_ms);

/* Drive timers and pending consecutive frames. Call at least every 1 ms
 * while isotp_busy() is true. */
void isotp_poll(isotp_link_t *link, uint32_t now_ms);

bool isotp_busy(const isotp_link_t *link);

/* Decode a raw STmin byte into whole milliseconds, rounding the
 * 100..900 us range up to 1 ms and treating reserved values as 127 ms. */
uint32_t isotp_stmin_to_ms(uint8_t raw);

const char *isotp_result_str(isotp_result_t r);

#endif /* OSPREY_ISOTP_H */
