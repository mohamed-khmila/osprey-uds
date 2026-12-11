/*
 * osprey/can.h - the one CAN frame type shared by every layer.
 *
 * The diagnostic core never touches a CAN controller directly. It produces
 * and consumes osp_can_frame_t values, and the platform layer (SocketCAN,
 * the UDP virtual bus, or an MCU driver) moves them on and off the wire.
 */
#ifndef OSPREY_CAN_H
#define OSPREY_CAN_H

#include <stdint.h>

#define OSP_CAN_MAX_DLC   8u
#define OSP_CAN_EFF_FLAG  0x80000000u  /* 29-bit identifier marker */

typedef struct {
    uint32_t id;                    /* 11- or 29-bit id (+ OSP_CAN_EFF_FLAG) */
    uint8_t  dlc;                   /* 0..8 data bytes                       */
    uint8_t  data[OSP_CAN_MAX_DLC];
} osp_can_frame_t;

/* Transmit hook supplied by the platform. Returns 0 on success. */
typedef int (*osp_can_tx_fn)(void *ctx, const osp_can_frame_t *frame);

#endif /* OSPREY_CAN_H */
