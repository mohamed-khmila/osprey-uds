/*
 * can_port.h - CAN access for Linux hosts.
 *
 * Two back ends behind one tiny interface:
 *
 *   socketcan:<ifname>      a real or virtual SocketCAN interface (can0, vcan0)
 *   udp:<host>:<port>       the Osprey virtual bus hub (tester/osprey_tester/vbus.py),
 *                           which needs no root rights and runs anywhere
 *
 * The UDP datagram format is the classic Linux struct can_frame, 16 bytes,
 * little endian:  id(4) dlc(1) pad(3) data(8).
 */
#ifndef CAN_PORT_H
#define CAN_PORT_H

#include <netinet/in.h>

#include "osprey/can.h"

typedef enum { CAN_PORT_SOCKETCAN, CAN_PORT_UDP } can_port_kind_t;

typedef struct {
    int                fd;
    can_port_kind_t    kind;
    struct sockaddr_in hub;
} can_port_t;

/* Returns 0 on success, -1 with a message on stderr otherwise. */
int can_port_open(can_port_t *port, const char *spec);
void can_port_close(can_port_t *port);

int can_port_send(can_port_t *port, const osp_can_frame_t *frame);
/* Non-blocking: 1 = frame received, 0 = nothing pending, -1 = error. */
int can_port_recv(can_port_t *port, osp_can_frame_t *frame);
/* UDP only: (re)announce ourselves to the hub. No-op for SocketCAN. */
void can_port_keepalive(can_port_t *port);

#endif /* CAN_PORT_H */
