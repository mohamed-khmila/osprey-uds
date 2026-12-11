/*
 * ecu_fixture.h - drive a simulated ECU from unit tests, no CAN involved.
 *
 *   ecu_fixture_reset();
 *   REQ(0x22, 0xF1, 0x90);          // send a request at the current time
 *   CHECK_BYTES(rsp, rsp_len, ...); // inspect the answer
 *   advance(500);                   // let 500 ms pass (ticks every 1 ms)
 */
#ifndef ECU_FIXTURE_H
#define ECU_FIXTURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ecu_app.h"

extern ecu_t g_ecu;
extern ecu_nvm_t g_nvm;
extern uint8_t rsp[4096];
extern size_t rsp_len;
extern uint8_t late[4096];      /* last response produced by ecu_tick() */
extern size_t late_len;
extern int late_count;
extern uint32_t g_now;

void ecu_fixture_reset(void);
size_t request(const uint8_t *req, size_t len, bool functional);
void advance(uint32_t ms);
/* Run the full extended -> unlock (level 0x01) sequence. */
void unlock_extended(void);
/* extended -> programming -> unlock (level 0x11). */
void unlock_programming(void);

#define REQ(...) do { static const uint8_t r_[] = { __VA_ARGS__ }; \
                      (void)request(r_, sizeof r_, false); } while (0)
#define FREQ(...) do { static const uint8_t r_[] = { __VA_ARGS__ }; \
                       (void)request(r_, sizeof r_, true); } while (0)

#endif /* ECU_FIXTURE_H */
