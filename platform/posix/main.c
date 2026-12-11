/*
 * main.c - the simulated ECU as a Linux process.
 *
 *   osprey-ecu [--bus udp:127.0.0.1:29536 | --bus socketcan:vcan0]
 *              [--state osprey_ecu.nvm] [--factory-reset] [-v]
 *
 * This file is the "platform": it owns the clock, the CAN socket, the
 * non-volatile memory file and the main loop. Everything diagnostic lives
 * in the portable core (src/) and the ECU application (ecu/).
 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <time.h>
#include <unistd.h>

#include "can_port.h"
#include "ecu_app.h"
#include "osprey/isotp.h"
#include "osprey/uds.h"

static volatile sig_atomic_t g_stop;
static bool g_verbose;

static ecu_nvm_t g_nvm;
static ecu_nvm_t g_saved;
static ecu_t g_ecu;
static can_port_t g_port;
static isotp_link_t g_link;

static uint8_t g_req[ISOTP_MAX_PAYLOAD];
static size_t g_req_len;
static bool g_req_ready;
static bool g_req_functional;
static uint8_t g_resp[ISOTP_MAX_PAYLOAD];

static uint32_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static void log_msg(const char *dir, const uint8_t *msg, size_t len)
{
    size_t i;
    size_t shown = len > 16 ? 16 : len;
    if (!g_verbose || len == 0) {
        return;
    }
    printf("[ecu] %s", dir);
    for (i = 0; i < shown; i++) {
        printf(" %02X", msg[i]);
    }
    if (shown < len) {
        printf(" ... (%zu bytes)", len);
    }
    if (msg[0] == UDS_NEGATIVE_RESPONSE && len >= 3) {
        printf("   NRC 0x%02X %s", msg[2], uds_nrc_name(msg[2]));
    } else {
        uint8_t sid = (dir[0] == '-') ? (uint8_t)(msg[0] - UDS_POSITIVE_OFFSET) : msg[0];
        printf("   %s", uds_sid_name(sid));
    }
    printf("\n");
    fflush(stdout);
}

/* ------------------------------------------------------------------ NVM */

static void nvm_load(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (f != NULL) {
        size_t n = fread(&g_nvm, 1, sizeof g_nvm, f);
        fclose(f);
        if (n != sizeof g_nvm) {
            memset(&g_nvm, 0, sizeof g_nvm);    /* ecu_init() restores factory data */
        }
    }
}

static void nvm_save(const char *path)
{
    char tmp[512];
    FILE *f;
    if (memcmp(&g_nvm, &g_saved, sizeof g_nvm) == 0) {
        return;
    }
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    f = fopen(tmp, "wb");
    if (f == NULL) {
        perror(tmp);
        return;
    }
    if (fwrite(&g_nvm, 1, sizeof g_nvm, f) == sizeof g_nvm && fclose(f) == 0) {
        rename(tmp, path);                       /* atomic replace */
        memcpy(&g_saved, &g_nvm, sizeof g_nvm);
    } else {
        fclose(f);
    }
}

/* ---------------------------------------------------------- callbacks */

static int can_tx(void *ctx, const osp_can_frame_t *frame)
{
    return can_port_send((can_port_t *)ctx, frame);
}

static void on_isotp_rx(void *user, const uint8_t *data, size_t len)
{
    (void)user;
    memcpy(g_req, data, len);
    g_req_len = len;
    g_req_functional = false;
    g_req_ready = true;
}

static void on_isotp_rx_error(void *user, isotp_result_t r)
{
    (void)user;
    if (g_verbose) {
        printf("[ecu] ISO-TP reception aborted: %s\n", isotp_result_str(r));
    }
}

static void on_isotp_tx_done(void *user, isotp_result_t r)
{
    (void)user;
    if (r != ISOTP_OK && g_verbose) {
        printf("[ecu] ISO-TP transmission failed: %s\n", isotp_result_str(r));
    }
}

static void send_response(size_t len, uint32_t t)
{
    if (len == 0) {
        return;
    }
    log_msg("->", g_resp, len);
    if (isotp_send(&g_link, g_resp, len, t) != ISOTP_OK && g_verbose) {
        printf("[ecu] response dropped (transport busy)\n");
    }
}

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [--bus SPEC] [--state FILE] [--factory-reset] [-v]\n"
            "  --bus SPEC       udp:HOST:PORT (virtual bus, default udp:127.0.0.1:29536)\n"
            "                   socketcan:IFNAME (e.g. socketcan:vcan0)\n"
            "  --state FILE     non-volatile memory file (default osprey_ecu.nvm)\n"
            "  --factory-reset  start from factory data (VIN, v1.0.0 image, no DTCs)\n"
            "  -v               print every UDS request and response\n",
            argv0);
}

static void random_bytes(void *ctx, uint8_t *buf, size_t len)
{
    (void)ctx;
    if (getrandom(buf, len, 0) != (ssize_t)len) {
        size_t i;                                /* never expected on Linux */
        for (i = 0; i < len; i++) {
            buf[i] = (uint8_t)rand();
        }
    }
}

int main(int argc, char **argv)
{
    const char *bus = "udp:127.0.0.1:29536";
    const char *state = "osprey_ecu.nvm";
    bool factory = false;
    isotp_config_t cfg;
    uint32_t next_save;
    uint32_t next_keepalive;
    int i;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--bus") == 0 && i + 1 < argc) {
            bus = argv[++i];
        } else if (strcmp(argv[i], "--state") == 0 && i + 1 < argc) {
            state = argv[++i];
        } else if (strcmp(argv[i], "--factory-reset") == 0) {
            factory = true;
        } else if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--verbose") == 0) {
            g_verbose = true;
        } else {
            usage(argv[0]);
            return 2;
        }
    }

    if (can_port_open(&g_port, bus) != 0) {
        return 1;
    }
    if (!factory) {
        nvm_load(state);
    }
    ecu_init(&g_ecu, &g_nvm, random_bytes, NULL, now_ms());
    memcpy(&g_saved, &g_nvm, sizeof g_nvm);
    if (factory) {
        memset(&g_saved, 0, sizeof g_saved);     /* force the first save */
    }

    isotp_default_config(&cfg, ECU_CAN_PHYS_TX, ECU_CAN_PHYS_RX);
    isotp_init(&g_link, &cfg, can_tx, &g_port);
    isotp_set_callbacks(&g_link, on_isotp_rx, on_isotp_tx_done, on_isotp_rx_error, NULL);

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    printf("[ecu] Osprey ECU up on %s: VIN %.17s, software %s%s\n", bus, g_nvm.vin,
           g_ecu.sw_version, g_ecu.app_running ? "" : " (bootloader: no valid application)");
    printf("[ecu] physical 0x%03X/0x%03X, functional 0x%03X\n", ECU_CAN_PHYS_RX,
           ECU_CAN_PHYS_TX, ECU_CAN_FUNC_RX);
    fflush(stdout);

    next_save = now_ms() + 250;
    next_keepalive = now_ms() + 1000;

    while (!g_stop) {
        struct pollfd pfd = { g_port.fd, POLLIN, 0 };
        osp_can_frame_t frame;
        uint32_t t;
        size_t n;

        (void)poll(&pfd, 1, 1);
        t = now_ms();

        while (can_port_recv(&g_port, &frame) == 1) {
            if (frame.id == ECU_CAN_FUNC_RX) {
                /* Functional requests are single frames by definition. */
                uint8_t len = frame.data[0] & 0x0F;
                if ((frame.data[0] >> 4) == 0 && len >= 1 && len <= 7 && !g_req_ready) {
                    memcpy(g_req, &frame.data[1], len);
                    g_req_len = len;
                    g_req_functional = true;
                    g_req_ready = true;
                }
            } else {
                isotp_on_can_frame(&g_link, &frame, t);
            }
        }

        if (g_req_ready) {
            g_req_ready = false;
            log_msg(g_req_functional ? "<= (functional)" : "<-", g_req, g_req_len);
            n = ecu_on_request(&g_ecu, g_req, g_req_len, g_req_functional, t,
                               g_resp, sizeof g_resp);
            send_response(n, t);
        }

        n = ecu_tick(&g_ecu, t, g_resp, sizeof g_resp);
        send_response(n, t);
        isotp_poll(&g_link, t);

        if (!isotp_busy(&g_link) && ecu_handle_reset(&g_ecu, t)) {
            nvm_save(state);
            printf("[ecu] reset: software %s%s\n", g_ecu.sw_version,
                   g_ecu.app_running ? "" : " (bootloader: no valid application)");
            fflush(stdout);
        }

        if (ecu_take_status_frame(&g_ecu, t, &frame)) {
            (void)can_port_send(&g_port, &frame);
        }

        if ((int32_t)(t - next_save) >= 0) {
            next_save = t + 250;
            nvm_save(state);
        }
        if ((int32_t)(t - next_keepalive) >= 0) {
            next_keepalive = t + 1000;
            can_port_keepalive(&g_port);
        }
    }

    nvm_save(state);
    can_port_close(&g_port);
    printf("[ecu] stopped, state saved to %s\n", state);
    return 0;
}
