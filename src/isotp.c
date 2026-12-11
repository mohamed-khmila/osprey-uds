/*
 * isotp.c - ISO 15765-2 segmentation, reassembly and flow control.
 *
 * Reading guide: the receive path starts in isotp_on_can_frame(), which
 * dispatches on the high nibble of the first byte (the PCI type). The send
 * path starts in isotp_send(); multi-frame messages then continue from
 * isotp_on_can_frame() (when a Flow Control arrives) and isotp_poll()
 * (when the STmin gap has elapsed).
 */
#include "osprey/isotp.h"

#include <string.h>

#define PCI_SF 0x0u
#define PCI_FF 0x1u
#define PCI_CF 0x2u
#define PCI_FC 0x3u

#define FS_CTS   0x0u
#define FS_WAIT  0x1u
#define FS_OVFLW 0x2u

#define SF_MAX_DATA 7u
#define FF_DATA     6u
#define CF_DATA     7u

/* True when time a is at or after time b, robust to 32-bit wrap-around. */
static bool isotp_time_reached(uint32_t now, uint32_t deadline)
{
    /* Modular arithmetic: "reached" means less than half the range ahead. */
    return (uint32_t)(now - deadline) < 0x80000000u;
}

uint32_t isotp_stmin_to_ms(uint8_t raw)
{
    uint32_t ms;
    if (raw <= 0x7Fu) {
        ms = raw;
    } else if ((raw >= 0xF1u) && (raw <= 0xF9u)) {
        ms = 1u;               /* 100..900 us: our clock resolution is 1 ms */
    } else {
        ms = 0x7Fu;            /* reserved: ISO says use the largest value  */
    }
    return ms;
}

void isotp_default_config(isotp_config_t *cfg, uint32_t tx_id, uint32_t rx_id)
{
    (void)memset(cfg, 0, sizeof *cfg);
    cfg->tx_id = tx_id;
    cfg->rx_id = rx_id;
    cfg->block_size = 8u;
    cfg->st_min = 0u;
    cfg->wft_max = 8u;
    cfg->use_padding = true;
    cfg->padding_byte = 0xCCu;
    cfg->n_bs_ms = 1000u;
    cfg->n_cr_ms = 1000u;
}

void isotp_init(isotp_link_t *link, const isotp_config_t *cfg,
                osp_can_tx_fn can_tx, void *can_ctx)
{
    (void)memset(link, 0, sizeof *link);
    link->cfg = *cfg;
    link->can_tx = can_tx;
    link->can_ctx = can_ctx;
    link->tx_state = ISOTP_TX_IDLE;
    link->rx_state = ISOTP_RX_IDLE;
}

void isotp_set_callbacks(isotp_link_t *link, isotp_rx_fn on_rx,
                         isotp_txdone_fn on_tx_done, isotp_rxerr_fn on_rx_error,
                         void *user)
{
    link->on_rx = on_rx;
    link->on_tx_done = on_tx_done;
    link->on_rx_error = on_rx_error;
    link->user = user;
}

bool isotp_busy(const isotp_link_t *link)
{
    return (link->tx_state != ISOTP_TX_IDLE) || (link->rx_state != ISOTP_RX_IDLE);
}

/* ------------------------------------------------------------------ tx */

static int emit(isotp_link_t *link, const uint8_t *bytes, uint8_t n)
{
    osp_can_frame_t f;
    (void)memset(&f, 0, sizeof f);
    f.id = link->cfg.tx_id;
    (void)memcpy(f.data, bytes, n);
    if (link->cfg.use_padding) {
        (void)memset(&f.data[n], link->cfg.padding_byte, (size_t)OSP_CAN_MAX_DLC - n);
        f.dlc = (uint8_t)OSP_CAN_MAX_DLC;
    } else {
        f.dlc = n;
    }
    return link->can_tx(link->can_ctx, &f);
}

static void tx_finish(isotp_link_t *link, isotp_result_t r)
{
    link->tx_state = ISOTP_TX_IDLE;
    if (link->on_tx_done != NULL) {
        link->on_tx_done(link->user, r);
    }
}

static void send_flow_control(isotp_link_t *link, uint8_t fs)
{
    uint8_t fc[3];
    fc[0] = (uint8_t)((PCI_FC << 4) | fs);
    fc[1] = link->cfg.block_size;
    fc[2] = link->cfg.st_min;
    (void)emit(link, fc, 3u);
}

isotp_result_t isotp_send(isotp_link_t *link, const uint8_t *data, size_t len,
                          uint32_t now_ms)
{
    uint8_t frame[OSP_CAN_MAX_DLC];
    isotp_result_t r = ISOTP_OK;

    if (link->tx_state != ISOTP_TX_IDLE) {
        r = ISOTP_ERR_BUSY;
    } else if ((len == 0u) || (len > ISOTP_MAX_PAYLOAD)) {
        r = ISOTP_ERR_LENGTH;
    } else if (len <= SF_MAX_DATA) {
        /* Single Frame: 0L dd dd dd ... */
        frame[0] = (uint8_t)((PCI_SF << 4) | (uint8_t)len);
        (void)memcpy(&frame[1], data, len);
        if (emit(link, frame, (uint8_t)(len + 1u)) != 0) {
            r = ISOTP_ERR_TX;
        }
        tx_finish(link, r);
    } else {
        /* First Frame: 1L LL dd dd dd dd dd dd, then wait for FC */
        (void)memcpy(link->tx_buf, data, len);
        link->tx_len = len;
        frame[0] = (uint8_t)((PCI_FF << 4) | (uint8_t)((len >> 8) & 0x0Fu));
        frame[1] = (uint8_t)(len & 0xFFu);
        (void)memcpy(&frame[2], data, FF_DATA);
        link->tx_off = FF_DATA;
        link->tx_sn = 1u;
        link->tx_wft = 0u;
        if (emit(link, frame, (uint8_t)OSP_CAN_MAX_DLC) != 0) {
            r = ISOTP_ERR_TX;
            tx_finish(link, r);
        } else {
            link->tx_state = ISOTP_TX_WAIT_FC;
            link->tx_deadline = now_ms + link->cfg.n_bs_ms;
        }
    }
    return r;
}

static void send_next_cf(isotp_link_t *link, uint32_t now_ms)
{
    uint8_t frame[OSP_CAN_MAX_DLC];
    size_t chunk = link->tx_len - link->tx_off;
    if (chunk > CF_DATA) {
        chunk = CF_DATA;
    }
    frame[0] = (uint8_t)((PCI_CF << 4) | (link->tx_sn & 0x0Fu));
    (void)memcpy(&frame[1], &link->tx_buf[link->tx_off], chunk);
    if (emit(link, frame, (uint8_t)(chunk + 1u)) != 0) {
        tx_finish(link, ISOTP_ERR_TX);
        return;
    }
    link->tx_off += chunk;
    link->tx_sn = (uint8_t)((link->tx_sn + 1u) & 0x0Fu);

    if (link->tx_off >= link->tx_len) {
        tx_finish(link, ISOTP_OK);
    } else if (link->tx_bs != 0u) {
        link->tx_bs_left--;
        if (link->tx_bs_left == 0u) {
            /* Block complete: the receiver must grant the next one. */
            link->tx_state = ISOTP_TX_WAIT_FC;
            link->tx_deadline = now_ms + link->cfg.n_bs_ms;
        } else {
            link->tx_next_cf = now_ms + link->tx_gap_ms;
        }
    } else {
        link->tx_next_cf = now_ms + link->tx_gap_ms;
    }
}

static void on_flow_control(isotp_link_t *link, const osp_can_frame_t *f, uint32_t now_ms)
{
    uint8_t fs;
    if ((link->tx_state != ISOTP_TX_WAIT_FC) || (f->dlc < 3u)) {
        return;                        /* unexpected FC: ignore (ISO 15765-2 9.8.3) */
    }
    fs = (uint8_t)(f->data[0] & 0x0Fu);
    if (fs == FS_CTS) {
        link->tx_bs = f->data[1];
        link->tx_bs_left = f->data[1];
        link->tx_gap_ms = isotp_stmin_to_ms(f->data[2]);
        link->tx_wft = 0u;
        link->tx_state = ISOTP_TX_SEND_CF;
        link->tx_next_cf = now_ms;     /* first CF may go right away */
        send_next_cf(link, now_ms);
    } else if (fs == FS_WAIT) {
        link->tx_wft++;
        if (link->tx_wft > link->cfg.wft_max) {
            tx_finish(link, ISOTP_ERR_WFT_OVRN);
        } else {
            link->tx_deadline = now_ms + link->cfg.n_bs_ms;
        }
    } else if (fs == FS_OVFLW) {
        tx_finish(link, ISOTP_ERR_OVERFLOW);
    } else {
        tx_finish(link, ISOTP_ERR_INVALID_FS);
    }
}

/* ------------------------------------------------------------------ rx */

static void rx_abort(isotp_link_t *link, isotp_result_t r)
{
    link->rx_state = ISOTP_RX_IDLE;
    if (link->on_rx_error != NULL) {
        link->on_rx_error(link->user, r);
    }
}

static void deliver(isotp_link_t *link, const uint8_t *data, size_t len)
{
    link->rx_state = ISOTP_RX_IDLE;
    if (link->on_rx != NULL) {
        link->on_rx(link->user, data, len);
    }
}

static void on_single_frame(isotp_link_t *link, const osp_can_frame_t *f)
{
    size_t len = (size_t)(f->data[0] & 0x0Fu);
    if ((len == 0u) || (len > SF_MAX_DATA) || ((len + 1u) > f->dlc)) {
        return;                        /* malformed SF: ignore */
    }
    if (link->rx_state == ISOTP_RX_RECEIVING) {
        rx_abort(link, ISOTP_ERR_UNEXP_PDU);
    }
    (void)memcpy(link->rx_buf, &f->data[1], len);
    deliver(link, link->rx_buf, len);
}

static void on_first_frame(isotp_link_t *link, const osp_can_frame_t *f, uint32_t now_ms)
{
    size_t len;
    if (f->dlc < OSP_CAN_MAX_DLC) {
        return;                        /* an FF is always a full frame */
    }
    len = ((size_t)(f->data[0] & 0x0Fu) << 8) | (size_t)f->data[1];
    if (len == 0u) {
        /* Escape sequence for >4095 bytes (CAN FD era); too big for us. */
        send_flow_control(link, FS_OVFLW);
        return;
    }
    if (len <= SF_MAX_DATA) {
        return;                        /* would fit in an SF: invalid FF */
    }
    if (link->rx_state == ISOTP_RX_RECEIVING) {
        rx_abort(link, ISOTP_ERR_UNEXP_PDU);
    }
    if (len > sizeof link->rx_buf) {
        send_flow_control(link, FS_OVFLW);
        return;
    }
    link->rx_len = len;
    (void)memcpy(link->rx_buf, &f->data[2], FF_DATA);
    link->rx_off = FF_DATA;
    link->rx_sn = 1u;
    link->rx_bs_count = 0u;
    link->rx_state = ISOTP_RX_RECEIVING;
    link->rx_deadline = now_ms + link->cfg.n_cr_ms;
    send_flow_control(link, FS_CTS);
}

static void on_consecutive_frame(isotp_link_t *link, const osp_can_frame_t *f, uint32_t now_ms)
{
    size_t chunk;
    uint8_t sn;
    if (link->rx_state != ISOTP_RX_RECEIVING) {
        return;                        /* stray CF: ignore */
    }
    sn = (uint8_t)(f->data[0] & 0x0Fu);
    if (sn != link->rx_sn) {
        rx_abort(link, ISOTP_ERR_WRONG_SN);
        return;
    }
    chunk = link->rx_len - link->rx_off;
    if (chunk > CF_DATA) {
        chunk = CF_DATA;
    }
    if ((size_t)f->dlc < (chunk + 1u)) {
        return;                        /* short frame: drop it, timer still runs */
    }
    (void)memcpy(&link->rx_buf[link->rx_off], &f->data[1], chunk);
    link->rx_off += chunk;
    link->rx_sn = (uint8_t)((link->rx_sn + 1u) & 0x0Fu);
    link->rx_deadline = now_ms + link->cfg.n_cr_ms;

    if (link->rx_off >= link->rx_len) {
        deliver(link, link->rx_buf, link->rx_len);
    } else if (link->cfg.block_size != 0u) {
        link->rx_bs_count++;
        if (link->rx_bs_count >= link->cfg.block_size) {
            link->rx_bs_count = 0u;
            send_flow_control(link, FS_CTS);
        }
    } else {
        /* unlimited block size: keep receiving */
    }
}

void isotp_on_can_frame(isotp_link_t *link, const osp_can_frame_t *frame, uint32_t now_ms)
{
    if ((frame->id != link->cfg.rx_id) || (frame->dlc == 0u)) {
        return;
    }
    switch ((uint8_t)(frame->data[0] >> 4)) {
    case PCI_SF:
        on_single_frame(link, frame);
        break;
    case PCI_FF:
        on_first_frame(link, frame, now_ms);
        break;
    case PCI_CF:
        on_consecutive_frame(link, frame, now_ms);
        break;
    case PCI_FC:
        on_flow_control(link, frame, now_ms);
        break;
    default:
        break;                         /* reserved PCI types are ignored */
    }
}

void isotp_poll(isotp_link_t *link, uint32_t now_ms)
{
    if ((link->tx_state == ISOTP_TX_WAIT_FC) && isotp_time_reached(now_ms, link->tx_deadline)) {
        tx_finish(link, ISOTP_ERR_TIMEOUT_BS);
    }
    while ((link->tx_state == ISOTP_TX_SEND_CF) && isotp_time_reached(now_ms, link->tx_next_cf)) {
        send_next_cf(link, now_ms);
        if (link->tx_gap_ms != 0u) {
            break;                     /* at most one CF per gap */
        }
    }
    if ((link->rx_state == ISOTP_RX_RECEIVING) && isotp_time_reached(now_ms, link->rx_deadline)) {
        rx_abort(link, ISOTP_ERR_TIMEOUT_CR);
    }
}

const char *isotp_result_str(isotp_result_t r)
{
    static const char *const names[] = {
        "ok", "busy", "bad length", "tx failed", "N_Bs timeout", "N_Cr timeout",
        "wrong sequence number", "receiver overflow", "invalid flow status",
        "too many FC.WAIT", "unexpected PDU"
    };
    const char *s = "unknown";
    if ((size_t)r < (sizeof(names) / sizeof(names[0]))) {
        s = names[r];
    }
    return s;
}
