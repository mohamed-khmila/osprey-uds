/*
 * can_port.c - SocketCAN and UDP virtual-bus back ends.
 */
#define _DEFAULT_SOURCE
#include "can_port.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/can.h>
#include <linux/can/raw.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#define UDP_FRAME_LEN 16

static int set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    return (flags < 0) ? -1 : fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static int open_socketcan(can_port_t *port, const char *ifname)
{
    struct ifreq ifr;
    struct sockaddr_can addr;
    int fd = socket(PF_CAN, SOCK_RAW, CAN_RAW);
    if (fd < 0) {
        perror("socket(PF_CAN)");
        return -1;
    }
    memset(&ifr, 0, sizeof ifr);
    strncpy(ifr.ifr_name, ifname, IFNAMSIZ - 1);
    if (ioctl(fd, SIOCGIFINDEX, &ifr) < 0) {
        fprintf(stderr, "can_port: no such CAN interface '%s'\n", ifname);
        close(fd);
        return -1;
    }
    memset(&addr, 0, sizeof addr);
    addr.can_family = AF_CAN;
    addr.can_ifindex = ifr.ifr_ifindex;
    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
        perror("bind(can)");
        close(fd);
        return -1;
    }
    set_nonblocking(fd);
    port->fd = fd;
    port->kind = CAN_PORT_SOCKETCAN;
    return 0;
}

static int open_udp(can_port_t *port, const char *hostport)
{
    char host[64];
    const char *colon = strrchr(hostport, ':');
    size_t hlen;
    int fd;
    struct sockaddr_in local;

    if (colon == NULL || (hlen = (size_t)(colon - hostport)) >= sizeof host) {
        fprintf(stderr, "can_port: expected udp:<host>:<port>\n");
        return -1;
    }
    memcpy(host, hostport, hlen);
    host[hlen] = '\0';
    memset(&port->hub, 0, sizeof port->hub);
    port->hub.sin_family = AF_INET;
    port->hub.sin_port = htons((uint16_t)atoi(colon + 1));
    if (inet_pton(AF_INET, host, &port->hub.sin_addr) != 1) {
        fprintf(stderr, "can_port: bad IPv4 address '%s'\n", host);
        return -1;
    }
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        perror("socket(udp)");
        return -1;
    }
    memset(&local, 0, sizeof local);
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    local.sin_port = 0;                       /* ephemeral */
    if (bind(fd, (struct sockaddr *)&local, sizeof local) < 0) {
        perror("bind(udp)");
        close(fd);
        return -1;
    }
    set_nonblocking(fd);
    port->fd = fd;
    port->kind = CAN_PORT_UDP;
    can_port_keepalive(port);
    return 0;
}

int can_port_open(can_port_t *port, const char *spec)
{
    memset(port, 0, sizeof *port);
    port->fd = -1;
    if (strncmp(spec, "socketcan:", 10) == 0) {
        return open_socketcan(port, spec + 10);
    }
    if (strncmp(spec, "udp:", 4) == 0) {
        return open_udp(port, spec + 4);
    }
    fprintf(stderr, "can_port: unknown bus '%s' (use socketcan:IF or udp:HOST:PORT)\n", spec);
    return -1;
}

void can_port_close(can_port_t *port)
{
    if (port->fd >= 0) {
        close(port->fd);
        port->fd = -1;
    }
}

void can_port_keepalive(can_port_t *port)
{
    if (port->kind == CAN_PORT_UDP) {
        static const char hello = 'H';
        (void)sendto(port->fd, &hello, 1, 0, (struct sockaddr *)&port->hub, sizeof port->hub);
    }
}

int can_port_send(can_port_t *port, const osp_can_frame_t *frame)
{
    if (port->kind == CAN_PORT_SOCKETCAN) {
        struct can_frame cf;
        memset(&cf, 0, sizeof cf);
        cf.can_id = (frame->id & OSP_CAN_EFF_FLAG) ? ((frame->id & CAN_EFF_MASK) | CAN_EFF_FLAG)
                                                    : (frame->id & CAN_SFF_MASK);
        cf.can_dlc = frame->dlc;
        memcpy(cf.data, frame->data, frame->dlc);
        return (write(port->fd, &cf, sizeof cf) == (ssize_t)sizeof cf) ? 0 : -1;
    } else {
        uint8_t buf[UDP_FRAME_LEN];
        memset(buf, 0, sizeof buf);
        buf[0] = (uint8_t)frame->id;
        buf[1] = (uint8_t)(frame->id >> 8);
        buf[2] = (uint8_t)(frame->id >> 16);
        buf[3] = (uint8_t)(frame->id >> 24);
        buf[4] = frame->dlc;
        memcpy(&buf[8], frame->data, frame->dlc);
        return (sendto(port->fd, buf, sizeof buf, 0, (struct sockaddr *)&port->hub,
                       sizeof port->hub) == (ssize_t)sizeof buf) ? 0 : -1;
    }
}

int can_port_recv(can_port_t *port, osp_can_frame_t *frame)
{
    if (port->kind == CAN_PORT_SOCKETCAN) {
        struct can_frame cf;
        ssize_t n = read(port->fd, &cf, sizeof cf);
        if (n < 0) {
            return (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -1;
        }
        if (n != (ssize_t)sizeof cf || (cf.can_id & (CAN_RTR_FLAG | CAN_ERR_FLAG))) {
            return 0;
        }
        frame->id = (cf.can_id & CAN_EFF_FLAG) ? ((cf.can_id & CAN_EFF_MASK) | OSP_CAN_EFF_FLAG)
                                               : (cf.can_id & CAN_SFF_MASK);
        frame->dlc = cf.can_dlc > 8 ? 8 : cf.can_dlc;
        memcpy(frame->data, cf.data, 8);
        return 1;
    } else {
        uint8_t buf[UDP_FRAME_LEN];
        ssize_t n = recv(port->fd, buf, sizeof buf, 0);
        if (n < 0) {
            return (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -1;
        }
        if (n != UDP_FRAME_LEN) {
            return 0;                        /* hub control traffic */
        }
        frame->id = (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) | ((uint32_t)buf[2] << 16) |
                    ((uint32_t)buf[3] << 24);
        frame->dlc = buf[4] > 8 ? 8 : buf[4];
        memcpy(frame->data, &buf[8], 8);
        return 1;
    }
}
