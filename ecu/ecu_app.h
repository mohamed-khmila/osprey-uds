/*
 * ecu_app.h - a simulated engine-management ECU built on the Osprey stack.
 *
 * The application is completely platform-free: it never reads a clock,
 * opens a socket or touches a file. The platform layer (platform/posix, or
 * an MCU main loop) owns time, CAN and persistence, and calls into here.
 *
 *   ecu_init()          power-on: load NVM, run the boot check
 *   ecu_on_request()    a reassembled UDS request arrived
 *   ecu_tick()          call every millisecond or so
 *   ecu_take_status_frame()  periodic "normal communication" CAN frame
 */
#ifndef ECU_APP_H
#define ECU_APP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "osprey/can.h"
#include "osprey/dtc.h"
#include "osprey/uds.h"

/* ------------------------------------------------ memory map */
#define ECU_FLASH_BASE    0x00010000u
#define ECU_FLASH_SIZE    0x00010000u   /* 64 KiB application region */
#define ECU_SECTOR_SIZE   0x00001000u   /* 4 KiB erase granularity   */
#define ECU_ERASE_MS_PER_SECTOR 150u    /* slow on purpose: shows NRC 0x78 */

/* ------------------------------------------------ CAN identifiers */
#define ECU_CAN_PHYS_RX   0x7E0u        /* tester -> ECU, physical     */
#define ECU_CAN_PHYS_TX   0x7E8u        /* ECU -> tester               */
#define ECU_CAN_FUNC_RX   0x7DFu        /* tester -> all ECUs          */
#define ECU_CAN_STATUS    0x0C9u        /* periodic EngineStatus frame */
#define ECU_STATUS_PERIOD_MS 100u

/* ------------------------------------------------ fault injection (DID 0xFD00) */
#define ECU_FAULT_OVERHEAT    0x01u
#define ECU_FAULT_LOW_VOLTAGE 0x02u
#define ECU_FAULT_WHEEL_SENSOR 0x04u
#define ECU_SIM_DRIVING       0x08u

#define ECU_VIN_LEN 17u
#define ECU_FINGERPRINT_LEN 9u
#define ECU_NUM_DTCS 4u

/* DTC indices in the table */
#define DTC_IDX_P0217 0u   /* engine coolant over-temperature    */
#define DTC_IDX_P0562 1u   /* system voltage low                 */
#define DTC_IDX_C0035 2u   /* left front wheel speed sensor      */
#define DTC_IDX_P0601 3u   /* control module memory checksum     */

/* Everything that survives a power cycle. */
typedef struct {
    uint32_t    magic;
    uint32_t    layout_version;
    char        vin[ECU_VIN_LEN];
    uint8_t     fingerprint[ECU_FINGERPRINT_LEN];
    uint8_t     app_valid;
    dtc_state_t dtcs[ECU_NUM_DTCS];
    uint8_t     flash[ECU_FLASH_SIZE];
} ecu_nvm_t;

#define ECU_NVM_MAGIC  0x4E56534Fu   /* "OSVN" */
#define ECU_NVM_LAYOUT 1u

typedef void (*ecu_random_fn)(void *ctx, uint8_t *buf, size_t len);

typedef struct {
    ecu_nvm_t   *nvm;
    dtc_store_t  dtcs;
    uds_server_config_t uds_cfg;   /* const tables + this instance's DTC store */
    uds_server_t uds;
    uint32_t     now;
    ecu_random_fn random;
    void        *random_ctx;

    /* boot state */
    bool     app_running;
    char     sw_version[9];

    /* plant model (updated every 100 ms) */
    uint8_t  faults;
    uint16_t rpm;
    uint8_t  speed_kmh;
    int32_t  coolant_mdeg;   /* milli-degC, for a smooth first-order model */
    uint16_t voltage_mv;
    bool     wheel_signal_ok;
    uint32_t sim_phase;
    uint32_t lcg;
    uint32_t next_sim;

    /* cooling-fan actuator test (routine 0x0203) */
    bool     fan_on;
    uint8_t  fan_duty;
    uint32_t fan_started;
    uint32_t fan_runtime_ms;

    /* erase job (routine 0xFF00, answered with NRC 0x78) */
    bool     erase_active;
    uint32_t erase_addr;
    uint32_t erase_end;
    uint32_t erase_next;

    /* periodic frame */
    uint32_t next_status;
    uint8_t  alive_counter;
} ecu_t;

/* Reset the NVM to factory state, including a valid v1.0.0 image. */
void ecu_nvm_factory(ecu_nvm_t *nvm);

void ecu_init(ecu_t *ecu, ecu_nvm_t *nvm, ecu_random_fn random, void *random_ctx,
              uint32_t now_ms);

/* Handle one UDS request; returns the response length (0 = none). */
size_t ecu_on_request(ecu_t *ecu, const uint8_t *req, size_t len, bool functional,
                      uint32_t now_ms, uint8_t *resp, size_t cap);

/* Advance the plant model, monitors and UDS timers. May produce a late UDS
 * response (after NRC 0x78), returned through resp. */
size_t ecu_tick(ecu_t *ecu, uint32_t now_ms, uint8_t *resp, size_t cap);

/* After the response to ECUReset has been sent: perform the reset. */
bool ecu_handle_reset(ecu_t *ecu, uint32_t now_ms);

/* True when the periodic EngineStatus frame is due (and allowed by
 * CommunicationControl); fills frame. */
bool ecu_take_status_frame(ecu_t *ecu, uint32_t now_ms, osp_can_frame_t *frame);

/* Security-access secrets (demo values; see README, "Security notes"). */
extern const uint8_t ecu_secret_level01[];
extern const size_t  ecu_secret_level01_len;
extern const uint8_t ecu_secret_level11[];
extern const size_t  ecu_secret_level11_len;

uint8_t ecu_crc8_j1850(const uint8_t *data, size_t len);

#endif /* ECU_APP_H */
