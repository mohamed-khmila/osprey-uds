# Osprey UDS

[![CI](https://github.com/mohamed-khmila/osprey-uds/actions/workflows/ci.yml/badge.svg)](https://github.com/mohamed-khmila/osprey-uds/actions/workflows/ci.yml)
![C11](https://img.shields.io/badge/C-11-blue)
![ISO 14229](https://img.shields.io/badge/ISO%2014229-UDS-0A6EBD)
![ISO 15765-2](https://img.shields.io/badge/ISO%2015765--2-ISO--TP-0A6EBD)
![MISRA C:2012](https://img.shields.io/badge/MISRA%20C%3A2012-checked-success)
![Footprint](https://img.shields.io/badge/Cortex--M4-7.5%20KB-success)
![License: MIT](https://img.shields.io/badge/license-MIT-lightgrey)

**An automotive diagnostic stack written from scratch: an ISO 14229 (UDS) server over ISO 15765-2 (ISO-TP) on CAN, a simulated engine ECU with a real fault memory and a flash bootloader, a Python workshop tester, and a telematics gateway that brings the whole thing to the cloud over MQTT.**

Every car built in the last fifteen years speaks UDS. It is what the workshop tester uses to read a "check engine" fault, what the end-of-line station uses to write the VIN, and what an over-the-air update ultimately uses to reprogram an ECU. Osprey rebuilds that stack from the standards, in portable MISRA-checked C on the ECU side and readable Python on the tester side, so that every byte on the bus can be explained.

```
$ make demo
== 4. Inject an engine overheat and watch the ECU qualify a DTC
$ osprey dtc --details
  P0217-00  Engine coolant over-temperature        status 0xAF  (failing now, confirmed, lamp ON)
      extended data: {'occurrences': 1, 'aging_counter': 0, 'fault_detection_counter': 127}
      freeze frame: Engine speed 772.0 rpm, Vehicle speed 0 km/h, Coolant temperature 112 degC, Control module voltage 14.08 V

== 7. Reprogram the ECU with software 1.1.0 (erase, download, verify, reset)
$ osprey flash build/firmware_v1.1.0.bin
  3/9 security access, level 0x11
  5/9 erase application region (ECU answers 'response pending' while it works)
  6/9 download 24576 bytes of software 1.1.0
  7/9 check programming dependencies (bootloader verifies the CRCs)
  done in 3.0 s: ECU now runs software 1.1.0
```

And this is what that erase looks like on the wire, captured by the built-in bus trace. The ECU needs about 2.4 s to erase 64 KiB, far longer than the 50 ms it promised to answer within, so it keeps the tester waiting politely with NRC `0x78` (*request correctly received, response pending*):

```
   11.276  7E0  [8]  04 31 01 FF 00 CC CC CC   SF len 4   RoutineControl
   11.276  7E8  [8]  03 7F 31 78 CC CC CC CC   SF len 3   NegativeResponse NRC 0x78
   13.277  7E8  [8]  03 7F 31 78 CC CC CC CC   SF len 3   NegativeResponse NRC 0x78
   13.527  7E8  [8]  05 71 01 FF 00 00 CC CC   SF len 5   +RoutineControl
```

---

## Table of contents

1. [Why rebuild a diagnostic stack?](#why-rebuild-a-diagnostic-stack)
2. [Quick start](#quick-start)
3. [Features at a glance](#features-at-a-glance)
4. [Architecture](#architecture)
5. [ISO-TP: eight bytes at a time](#iso-tp-eight-bytes-at-a-time)
6. [UDS: sessions, services and negative responses](#uds-sessions-services-and-negative-responses)
7. [Security access](#security-access)
8. [The fault memory: DTCs, debouncing and freeze frames](#the-fault-memory-dtcs-debouncing-and-freeze-frames)
9. [Reprogramming an ECU](#reprogramming-an-ecu)
10. [Telematics: from the CAN bus to the cloud](#telematics-from-the-can-bus-to-the-cloud)
11. [Testing strategy](#testing-strategy)
12. [Code quality: MISRA, sanitizers, footprint](#code-quality-misra-sanitizers-footprint)
13. [Design decisions and trade-offs](#design-decisions-and-trade-offs)
14. [Running on real hardware](#running-on-real-hardware)
15. [Repository layout](#repository-layout)
16. [Limitations and future work](#limitations-and-future-work)
17. [References](#references)

---

## Why rebuild a diagnostic stack?

In a production ECU, diagnostics are usually generated: an AUTOSAR configuration tool reads the diagnostic description (an ODX or CDD file) and emits a Dcm and a Dem module that the engineer never reads line by line. That works well until something goes wrong. A tester that times out during flashing, a DTC that refuses to confirm, a security access that locks out after a software update: each of these is much easier to diagnose once you know what the stack is doing underneath.

Osprey is the result of opening that box. It implements the transport layer, the diagnostic services, the fault memory and the flash bootloader logic directly from ISO 14229-1, ISO 15765-2 and SAE J2012, and it pairs the ECU with a tester so that both ends of every conversation can be read, tested and traced. None of the code is derived from an existing stack; the [design decisions](#design-decisions-and-trade-offs) section explains where it follows the usual industrial choices and where it deliberately simplifies.

## Quick start

You need a C compiler, `make` and Python 3.10 or newer. Nothing else: the tester, the virtual CAN bus and the MQTT client use only the Python standard library.

```bash
make            # build the simulated ECU: build/osprey-ecu
make test       # 69 C unit tests (ASan + UBSan) and 28 Python tests
make demo       # the full story: scan, read, fault, clear, secure write, reflash
```

To play with it interactively, start the three pieces in three terminals:

```bash
# 1. the virtual CAN bus, printing every diagnostic frame
cd tester && python3 -m osprey_tester.vbus --trace

# 2. the ECU (prints each UDS request and response with -v)
./build/osprey-ecu -v

# 3. the tester
cd tester
python3 -m osprey_tester info
python3 -m osprey_tester live --watch
python3 -m osprey_tester inject overheat       # then wait ~10 s
python3 -m osprey_tester dtc --details
python3 -m osprey_tester raw 22F190            # any request, as hex
```

On Linux with SocketCAN you can use a real or virtual CAN interface instead of the UDP bus:

```bash
sudo modprobe vcan && sudo ip link add dev vcan0 type vcan && sudo ip link set up vcan0
./build/osprey-ecu --bus socketcan:vcan0
python3 -m osprey_tester --bus socketcan:vcan0 info
candump -a vcan0                               # from can-utils, if installed
```

## Features at a glance

| Area | What is implemented |
|---|---|
| **ISO-TP** (ISO 15765-2) | Single, First, Consecutive and Flow Control frames; block size and STmin in both directions; FC.WAIT and FC.OVFLW; N_Bs and N_Cr timeouts; sequence-number checking with wrap-around; padding; messages up to 4095 bytes; non-blocking, clock-free state machines |
| **UDS services** (ISO 14229-1) | `0x10` sessions, `0x11` reset, `0x14` clear DTCs, `0x19` read DTCs (sub-functions 01, 02, 04, 06, 0A), `0x22` read (several DIDs per request), `0x27` security access, `0x28` communication control, `0x2E` write, `0x31` routine control, `0x34`/`0x36`/`0x37` download, `0x3E` tester present, `0x85` DTC setting |
| **Protocol behaviour** | Default, programming and extended sessions; S3 session timeout; P2/P2* timing; NRC `0x78` response-pending for long jobs; `suppressPosRspMsgIndicationBit`; functional addressing (0x7DF) with the mandated suppression of "not supported" answers; ISO NRC evaluation order |
| **Security** | Seed and key over HMAC-SHA-256 (8-byte seed, 8-byte key), two levels, single-use seeds, three-attempt lockout with a 10 s delay timer, constant-time key comparison |
| **Fault memory** | Counter-based debouncing (AUTOSAR Dem style), all eight ISO status bits, one-trip and two-trip confirmation, operation cycles, aging, occurrence counter, freeze frames (snapshot records), extended data records, warning lamp |
| **Flash bootloader** | NOR-flash semantics (erase to 0xFF, program 1 to 0 only), sector erase as a pending job, block sequence counter with retransmission handling, image header with two CRC-32s, verify-before-boot, fingerprint DID, recovery after an interrupted update |
| **Simulated ECU** | Engine model (rpm, speed, coolant, battery) with fault injection, OBD-style data identifiers, a cooling-fan actuator test, a periodic CAN frame protected by an alive counter and CRC-8 SAE J1850 |
| **Tester** (Python) | ISO-TP and UDS client, a CLI, the OEM-style flash sequence, a functional ECU scan, image tooling, a candump-style trace with ISO-TP and UDS annotations |
| **Telematics** | From-scratch MQTT 3.1.1 client, telemetry from the CAN broadcast with end-to-end checks, DTC reports, remote diagnostic commands, Last Will status |
| **Quality** | MISRA C:2012 addon on the core, cppcheck, `-Wconversion -Werror`, AddressSanitizer and UBSan, GCC and Clang, SocketCAN job in CI, Cortex-M4 footprint report |

## Architecture

```mermaid
flowchart LR
    subgraph PC["Tester PC (Python, standard library only)"]
        CLI["osprey CLI<br/>info · dtc · flash · raw"]
        TCU["Telematics gateway<br/>MQTT bridge"]
        CL["UDS client"] --> TP1["ISO-TP"]
        CLI --> CL
        TCU --> CL
    end
    subgraph BUS["CAN bus"]
        VB["UDP virtual bus<br/>(any OS)"]
        SC["SocketCAN<br/>vcan0 / can0"]
    end
    subgraph ECU["Simulated ECU (C11, no malloc)"]
        PL["platform/posix<br/>clock · socket · NVM file"]
        TP2["ISO-TP<br/>src/isotp.c"]
        UDS["UDS server<br/>src/uds_server.c"]
        DEM["DTC memory<br/>src/dtc.c"]
        APP["ECU application<br/>ecu/ecu_app.c<br/>DIDs · routines · flash · plant model"]
        PL --> TP2 --> UDS
        UDS --> APP
        UDS --> DEM
        APP --> DEM
    end
    TP1 <--> VB <--> PL
    TP1 <-.-> SC <-.-> PL
    TCU -- "JSON over MQTT" --> BRK[("MQTT broker<br/>back office")]
```

The ECU code is split into three layers with a strict dependency direction:

* **The portable core** (`src/`, `include/osprey/`) knows the standards and nothing else. It never reads a clock, opens a socket or allocates memory. Every function that depends on time takes `now_ms` as an argument, which is why the unit tests can make two seconds pass in a microsecond.
* **The ECU application** (`ecu/`) is what a supplier would write for one particular ECU: which data identifiers exist, what the routines do, where flash lives, which DTCs the monitors report. It is configured through constant tables, the way an AUTOSAR Dcm is configured from an ECU extract.
* **The platform** (`platform/posix/`) is the only part that would change on a microcontroller. On Linux it owns the monotonic clock, the CAN socket and the file that plays the role of non-volatile memory.

## ISO-TP: eight bytes at a time

A classic CAN frame carries at most 8 data bytes, yet a single UDS response can be 4095 bytes long. ISO 15765-2 solves this with four frame types, distinguished by the high nibble of the first byte, the *Protocol Control Information* (PCI):

| PCI | Frame | Layout | Meaning |
|---|---|---|---|
| `0` | Single Frame | `0L dd dd dd dd dd dd dd` | whole message of L ≤ 7 bytes |
| `1` | First Frame | `1L LL dd dd dd dd dd dd` | start of a message of length LLL (12 bits) |
| `2` | Consecutive Frame | `2N dd dd dd dd dd dd dd` | next 7 bytes, sequence number N = 1, 2 … F, 0, 1 … |
| `3` | Flow Control | `3S BS ST` | receiver's permission: S = continue / wait / overflow |

### A worked example: reading the VIN

The request `22 F1 90` (ReadDataByIdentifier, DID 0xF190) fits in one frame. The answer, `62 F1 90` plus 17 characters, is 20 bytes and does not:

```
 7E0  03 22 F1 90 CC CC CC CC   SF, 3 bytes: the request (CC = padding)
 7E8  10 14 62 F1 90 56 46 31   FF, total length 0x014 = 20: "62 F1 90" + "VF1"
 7E0  30 08 00 CC CC CC CC CC   FC: continue, block size 8, STmin 0 ms
 7E8  21 54 4E 32 30 32 36 53   CF #1: "TN2026S"
 7E8  22 50 52 30 30 30 34 32   CF #2: "PR00042"
```

Two numbers in the Flow Control frame matter a great deal in practice. The **block size** tells the sender how many consecutive frames it may send before waiting for the next Flow Control, which protects a slow receiver's buffer; the **STmin** is the minimum gap between consecutive frames, which protects a slow receiver's CPU. The `isotp_block_size_requests_new_flow_control` test, for instance, sends 100 bytes to a receiver that asked for blocks of 4 and checks that exactly four Flow Control frames come back.

```mermaid
sequenceDiagram
    participant T as Tester (0x7E0)
    participant E as ECU (0x7E8)
    T->>E: SF 03 22 F1 90
    E->>T: FF 10 14 62 F1 90 'V' 'F' '1'
    Note over E: waits for permission (N_Bs = 1000 ms)
    T->>E: FC 30 08 00 (CTS, BS 8, STmin 0)
    E->>T: CF 21 'TN2026S'
    E->>T: CF 22 'PR00042'
    Note over T: 20 bytes reassembled, delivered to UDS
```

### What can go wrong, and what the stack does about it

| Situation | Rule | Osprey's behaviour | Test |
|---|---|---|---|
| Flow Control never arrives | N_Bs timeout | sender aborts with `ISOTP_ERR_TIMEOUT_BS` | `isotp_missing_flow_control_times_out` |
| A consecutive frame is lost | sequence number | receiver aborts with `ISOTP_ERR_WRONG_SN` | `isotp_wrong_sequence_number_aborts` |
| Sender stops mid-message | N_Cr timeout | receiver aborts and frees its buffer | `isotp_missing_consecutive_frame_times_out` |
| Receiver is busy | FC.WAIT | sender restarts N_Bs, gives up after `wft_max` waits | `isotp_flow_control_wait_and_overflow` |
| Message too large | FC.OVFLW | receiver refuses at the First Frame | `isotp_receiver_rejects_oversized_first_frame` |
| New request interrupts an old one | ISO 15765-2 9.8.3 | old reception dropped, new one processed | `isotp_new_single_frame_interrupts_reception` |

The implementation is two small state machines driven by `isotp_on_can_frame()` and `isotp_poll(now_ms)`. Because it never sleeps or reads a clock, the same file runs on Linux, in a unit test with simulated time, or in a microcontroller's main loop.

## UDS: sessions, services and negative responses

A UDS request is a service identifier (SID) followed by parameters; a positive response echoes the SID plus `0x40`; a negative response is always three bytes, `7F <SID> <NRC>`. For example:

```
-> 22 F1 86            ReadDataByIdentifier: which session are we in?
<- 62 F1 86 01         positive (0x22 + 0x40 = 0x62): default session
-> 27 01               SecurityAccess requestSeed
<- 7F 27 7F            negative: serviceNotSupportedInActiveSession
```

### Sessions

Most write operations are only allowed outside the default session, and programming has its own session. Osprey follows the common OEM rule that the programming session can only be entered from the extended session, and refuses it while the vehicle moves (NRC `0x22 conditionsNotCorrect`). If the tester goes quiet for longer than S3 (5 s), the ECU falls back to the default session and locks itself again, which is why long jobs send TesterPresent (`3E 80`) in the background.

```mermaid
stateDiagram-v2
    [*] --> Default
    Default --> Extended: 10 03
    Extended --> Programming: 10 02 (vehicle stopped)
    Extended --> Default: 10 01 or S3 timeout (5 s)
    Programming --> Default: 10 01, S3 timeout or 11 01 reset
    Programming --> Extended: 10 03
    note right of Default
        every transition except default to default
        re-locks SecurityAccess and cancels downloads
    end note
```

### Services and their rules

| SID | Service | Sessions | Notable rules implemented |
|---|---|---|---|
| `10` | DiagnosticSessionControl | all | returns P2 = 50 ms and P2* = 5000 ms |
| `11` | ECUReset | all | reset happens *after* the response has left the ECU |
| `14` | ClearDiagnosticInformation | default, extended | single DTC or group `FFFFFF` |
| `19` | ReadDTCInformation | default, extended | count, list by mask, snapshot, extended data, supported DTCs |
| `22` | ReadDataByIdentifier | all | several DIDs in one request; unknown DIDs skipped, all unknown gives `0x31` |
| `27` | SecurityAccess | extended, programming | two levels, lockout, delay timer |
| `28` | CommunicationControl | extended, programming | silences the periodic 0x0C9 frame during flashing |
| `2E` | WriteDataByIdentifier | per DID | per-DID session and security level |
| `31` | RoutineControl | per routine | start, stop, results; long routines answer `0x78` |
| `34` `36` `37` | Download | programming | address and range checks, erase-before-write, block counter |
| `3E` | TesterPresent | all | keeps S3 alive, usually with the suppress bit |
| `85` | ControlDTCSetting | extended, programming | freezes the fault memory during flashing |

### The order of negative responses

When a request is wrong in several ways at once, ISO 14229-1 says which error wins. Osprey follows that order, so a locked write of the wrong length in the wrong session gives the *session* error first:

```
service supported?            -> 0x11 serviceNotSupported
service allowed in session?   -> 0x7F serviceNotSupportedInActiveSession
sub-function supported?       -> 0x12 subFunctionNotSupported
sub-function in session?      -> 0x7E subFunctionNotSupportedInActiveSession
length and format             -> 0x13 incorrectMessageLengthOrInvalidFormat
security                      -> 0x33 securityAccessDenied
conditions                    -> 0x22 conditionsNotCorrect
sequence                      -> 0x24 requestSequenceError
range                         -> 0x31 requestOutOfRange
```

Two subtleties are easy to miss and both are tested. First, a *functionally* addressed request (sent to 0x7DF, "every ECU listen") must not produce `0x11`, `0x12`, `0x31`, `0x7E` or `0x7F`, otherwise every ECU in the car that lacks the service would flood the bus with complaints. Second, the suppress bit (`0x80` in the sub-function byte) suppresses only *positive* answers: `3E 80` is silent, but `3E 81` still earns a `7F 3E 12`.

## Security access

Writing a VIN or reprogramming an ECU must not be possible for anyone who can plug into the OBD socket. SecurityAccess is the gate: the ECU sends a random *seed*, the tester proves it knows a secret by returning the right *key*.

```mermaid
sequenceDiagram
    participant T as Tester
    participant E as ECU
    T->>E: 10 03 (extended session)
    E->>T: 50 03 00 32 01 F4
    T->>E: 27 01 (requestSeed, level 1)
    E->>T: 67 01 + 8-byte random seed
    Note over T: key = first 8 bytes of HMAC-SHA-256(secret, seed)
    T->>E: 27 02 + 8-byte key
    Note over E: same computation, constant-time compare
    E->>T: 67 02 (unlocked)
    T->>E: 2E F1 90 + 17-character VIN
    E->>T: 6E F1 90
```

The details are where real implementations go wrong, so each one is explicit and tested:

* **The seed is single-use.** After any `sendKey`, right or wrong, the seed is burned, so a tester cannot brute-force one seed (`uds_security_seed_is_single_use`).
* **Three wrong keys lock the level** with NRC `0x36`, and for the next 10 seconds every requestSeed gets `0x37 requiredTimeDelayNotExpired` (`uds_security_lockout_after_three_bad_keys`).
* **An unlocked level answers with an all-zero seed**, as ISO 14229 requires, which the tester uses to skip the key step.
* **Keys are compared in constant time**, so the response time does not reveal how many leading bytes were right.
* **The key function is HMAC-SHA-256**, implemented from FIPS 180-4 and RFC 2104 and checked against known-answer vectors. The C and Python sides share a test vector, so the two can never silently disagree.

> **Security note.** The secrets in `ecu/ecu_app.c` are demo values in a public repository. In a production ECU they would live in a hardware security module, differ per vehicle line, and the tester would obtain keys from a backend rather than hold the secret. Many real ECUs also still use far weaker proprietary seed-key algorithms; HMAC is used here because it is the honest minimum.

## The fault memory: DTCs, debouncing and freeze frames

A Diagnostic Trouble Code (DTC) is three bytes: two for the SAE J2012 code and one *failure type byte*. The top two bits select the vehicle system, which is how `0x021700` becomes `P0217-00`:

```
0x02 0x17 0x00
 ^^ top bits 00 = P (powertrain), 01 = C (chassis), 10 = B (body), 11 = U (network)
P 0 2 1 7 - 00    ->  P0217-00  "Engine coolant over-temperature"
```

### From a noisy sensor to a confirmed fault

A coolant sensor that reads 111 °C once has not proven the engine is overheating. Monitors therefore report *pre-results* every 100 ms, and a **fault detection counter** (FDC) integrates them, exactly like the counter-based debouncing of the AUTOSAR Diagnostic Event Manager:

```
PREFAILED: FDC += step_up   (jumps to step_up first if it was negative)
PREPASSED: FDC -= step_down (jumps to -step_down first if it was positive)
FDC reaches +127 -> qualified FAILED      FDC reaches -128 -> qualified PASSED
```

For P0217 the step is 16, so the coolant must stay above 110 °C for eight consecutive samples (0.8 s) before anything is recorded. Only then does the status byte change:

| Bit | Name | Set when | Cleared when |
|---|---|---|---|
| 0 | testFailed | qualified failure | qualified pass |
| 1 | testFailedThisOperationCycle | failure in this cycle | new cycle |
| 2 | pendingDTC | failure in this or last cycle | a whole cycle passes cleanly |
| 3 | confirmedDTC | failed in N cycles (1 or 2 here) | aged out or cleared |
| 4 | testNotCompletedSinceLastClear | after clear | monitor ran |
| 5 | testFailedSinceLastClear | any failure | clear |
| 6 | testNotCompletedThisOperationCycle | new cycle | monitor ran |
| 7 | warningIndicatorRequested | confirmed and DTC has a lamp | aged out or cleared |

So the status `0xAF` that the demo shows reads as *failing now (0x01), failed this cycle (0x02), pending (0x04), confirmed (0x08), failed since clear (0x20), lamp on (0x80)*.

```mermaid
stateDiagram-v2
    [*] --> NoFault: status 0x50 (not yet tested)
    NoFault --> Debouncing: PREFAILED
    Debouncing --> NoFault: PREPASSED (FDC jumps down)
    Debouncing --> Pending: FDC = +127
    Pending --> Confirmed: failed in N operation cycles
    Pending --> NoFault: a clean cycle
    Confirmed --> Aging: cycles without failure
    Aging --> Confirmed: fails again
    Aging --> History: aging counter reaches limit
    History --> [*]: 14 FF FF FF (clear)
```

### Freeze frames and extended data

When P0217 first fails, the ECU photographs the situation: engine speed, vehicle speed, coolant temperature and battery voltage, stored as a snapshot record and returned by `19 04`:

```
-> 19 04 02 17 00 01
<- 59 04 02 17 00 AF 01 04  F4 0C 0C 10  F4 0D 00  F4 05 98  F4 42 37 1C
   |     DTC      |st|rec|n | rpm*4=3088 | 0 km/h  | 152-40  | 14.108 V
                                ~772 rpm             = 112 degC
```

`19 06` returns the extended data: how often the fault has occurred, its aging counter and the current FDC. The two-trip logic of P0562 (low voltage) is visible end to end: one ECU reset (an operation cycle) after the first failure, the DTC is still only *pending*; after a second failing cycle it is *confirmed* (`ecu_reset_closes_operation_cycle`).

## Reprogramming an ECU

Flashing is the most demanding thing a diagnostic stack does, because an error leaves a car that does not start. The tester follows the structure of a typical OEM flash specification:

```mermaid
sequenceDiagram
    participant T as Tester
    participant E as ECU
    rect rgb(240, 246, 255)
    Note over T,E: pre-programming
    T->>E: 10 03, 85 82, 28 83 01
    end
    rect rgb(255, 248, 238)
    Note over T,E: programming
    T->>E: 10 02 (programming session)
    T->>E: 27 11 / 27 12 (programming key)
    T->>E: 2E F1 5B (fingerprint: date + tester id)
    T->>E: 31 01 FF 00 (erase)
    E-->>T: 7F 31 78 (pending)
    E-->>T: 7F 31 78 (still pending, sent every 2 s)
    E->>T: 71 01 FF 00 00 (erased)
    T->>E: 34 00 44 addr size
    E->>T: 74 20 04 02 (max 1026 bytes per block)
    loop 24 blocks
        T->>E: 36 BSC + 1024 bytes
        E->>T: 76 BSC
    end
    T->>E: 37
    T->>E: 31 01 FF 01 (check dependencies)
    E->>T: 71 01 FF 01 00 (image valid)
    end
    rect rgb(238, 250, 240)
    Note over T,E: post-programming
    T->>E: 11 01 (hard reset)
    Note over E: bootloader verifies the image, boots 1.1.0
    end
```

Several details deserve a word, because interviewers like to ask about them.

**Flash behaves like flash.** The simulated memory follows NOR semantics: erasing sets a 4 KiB sector to `0xFF`, programming can only turn ones into zeros. RequestDownload refuses a region that has not been erased (`0x22`), and TransferData reports `0x72 generalProgrammingFailure` if a byte would need a 0 to 1 transition (`ecu_flash_refuses_zero_to_one_transition`).

**The block sequence counter is a protocol, not a counter.** It starts at 1 and wraps from `FF` to `00`. If the tester repeats the *previous* block (because it lost the ECU's response), the ECU acknowledges it again without programming it twice; any other value is `0x73 wrongBlockSequenceCounter` (`ecu_transfer_data_sequence_counter_rules`).

**The image proves its own integrity.** Every image starts with a 32-byte header (`ecu/image.h`) holding a magic number, the payload size, a CRC-32 of the payload, the software version and a CRC-32 of the header itself. Routine `FF01` checks both and writes the result to non-volatile memory, and the bootloader checks them *again* on every power-up rather than trusting the flag.

**An interrupted update is recoverable.** If power is lost after the erase, the next boot finds no valid application, stays in the bootloader, reports software version `BOOT` and DTC `P0601-00` (memory checksum error), refuses to return live data, and still accepts a complete reprogramming (`ecu_interrupted_flash_boots_into_bootloader`). This is the single most important property of any bootloader.

For authenticity rather than integrity (signed images, anti-rollback) see the companion project [ironboot](https://github.com/mohamed-khmila/ironboot).

## Telematics: from the CAN bus to the cloud

A telematics control unit (TCU) lives on two networks at once: the vehicle's CAN bus and a cellular link to the operator's back office. `osprey_tester.telematics` plays that role.

```mermaid
flowchart LR
    ECU["ECU"] -- "0x0C9 every 100 ms<br/>rpm · speed · coolant · lamp<br/>alive counter + CRC-8" --> TCU
    TCU["Telematics gateway"] -- "UDS on 0x7E0/0x7E8<br/>VIN, DTCs, freeze frames" --> ECU
    TCU -- "telemetry · dtc · status" --> MQ[("MQTT broker")]
    MQ -- "cmd" --> TCU
    MQ --> BO["Fleet back office"]
```

It gathers data the way production units do. Live values come from the ECU's **periodic broadcast frame**, which costs the ECU nothing; the TCU checks each frame's CRC-8 (SAE J1850) and alive counter, in the spirit of AUTOSAR end-to-end protection, and counts corrupted or lost frames. Information that is not broadcast, such as the VIN and the DTC list, is **polled over UDS**.

```
osprey/vehicles/<VIN>/status        "online" / "offline"   retained; "offline" is the MQTT Last Will
osprey/vehicles/<VIN>/telemetry     {"engine": {"rpm": 786, "coolant_c": 124, "mil": true}, "e2e": {...}}
osprey/vehicles/<VIN>/dtc           [{"dtc": "P0217-00", "summary": "failing now, confirmed, lamp ON"}]
osprey/vehicles/<VIN>/cmd           remote diagnostics in   {"id": "45", "cmd": "dtc_details", "dtc": "P0217-00"}
osprey/vehicles/<VIN>/cmd/response  remote diagnostics out  {"id": "45", "ok": true, "result": {"freeze_frame": ...}}
```

That last pair is **remote diagnostics**: a technician in the back office reads a freeze frame from a car that is hundreds of kilometres away. The MQTT client is itself written from the OASIS 3.1.1 specification (CONNECT with a Last Will, PUBLISH, SUBSCRIBE, keep-alive), about 150 lines with no dependency.

```bash
mosquitto -p 1883 &
cd tester && python3 -m osprey_tester.telematics --broker 127.0.0.1:1883 --interval 2
mosquitto_sub -t 'osprey/vehicles/#' -v                 # watch the fleet
mosquitto_pub -t osprey/vehicles/VF1TN2026SPR00042/cmd -m '{"id":"1","cmd":"read_dtc"}'
```

## Testing strategy

| Layer | Tests | How |
|---|---|---|
| ISO-TP (C) | 15 | frames captured on a fake wire, delivered, dropped or delayed by hand; time is a parameter |
| Crypto (C) | 5 | FIPS 180-4 and HMAC known-answer vectors, CRC-32 check value, shared key vector with Python |
| DTC memory (C) | 10 | every status transition, debounce jumps, two-trip confirmation, aging, freeze-frame capture |
| UDS services (C) | 28 | positive and negative path of each service against the real ECU configuration |
| Programming (C) | 11 | full reflash, interrupted update, corrupted image, counter rules, NOR semantics |
| Python units | 16 | tester ISO-TP over a loopback bus, DTC notation, images, MQTT varints, E2E monitor |
| End to end | 12 | Python tester against the real C binary over the virtual bus: security, DTC lifecycle, reflash, telematics against a real `mosquitto` |

The C suite runs with AddressSanitizer and UndefinedBehaviorSanitizer under both GCC and Clang. A separate CI job loads the Linux `vcan` module and runs the whole demo over SocketCAN, to prove that the UDP bus is a convenience and not a crutch.

A typical unit test reads like the standard it checks:

```c
TEST(uds_security_lockout_after_three_bad_keys)
{
    ...
    REQ(0x27, 0x01);
    REQ(0x27, 0x02, 0, 0, 0, 0, 0, 0, 0, 0);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x27, 0x36);       /* exceededNumberOfAttempts */
    REQ(0x27, 0x01);
    CHECK_BYTES(rsp, rsp_len, 0x7F, 0x27, 0x37);       /* requiredTimeDelayNotExpired */
    g_now += 10000;                                    /* 10 s later */
    REQ(0x27, 0x01);
    CHECK_EQ(rsp[0], 0x67);
}
```

## Code quality: MISRA, sanitizers, footprint

* **MISRA C:2012.** The portable core is checked in CI with the cppcheck MISRA addon. Required rules are clean; the three advisory rules that are deviated (single exit point, unused API macros, external linkage of API functions) are justified in [docs/misra.md](docs/misra.md), together with the one inline suppression. This mirrors how MISRA is applied in practice: as a documented compliance argument, not a count of zero warnings at any price.
* **Compiler warnings.** The core and the ECU application build with `-Wall -Wextra -Wconversion -Wshadow -Wcast-qual -Werror`.
* **No dynamic memory**, no recursion, no floating point in the C code; every buffer is sized at compile time.
* **Footprint.** CI cross-compiles the core for Cortex-M4 with `-Os` and reports the size in the job summary:

  ```
     text    data     bss  filename
     1124       0       0  crypto.o      SHA-256, HMAC, CRC-32
      478       0       0  dtc.o         fault memory
     1423       0       0  isotp.o       transport layer
     4641       0       0  uds_server.o  14 services
     7666       0       0  (TOTALS)
  ```

## Design decisions and trade-offs

**Time as a parameter.** Every timing rule (N_Bs, N_Cr, STmin, P2*, S3, the security delay, the erase duration) is evaluated against a `now_ms` passed in by the caller. The cost is one extra argument; the benefit is that the 10-second lockout test runs in microseconds and is perfectly deterministic.

**Tables, not code, for ECU knowledge.** Data identifiers, routines and security levels are `const` tables with session masks and security levels per entry. Adding a DID is one line, and the rules (which session, which level) are visible in one place, which is also what a diagnostic engineer would review.

**A pending job instead of a blocking erase.** A routine can return `UDS_NRC_RESPONSE_PENDING`; the server then sends `7F 31 78`, repeats it every 2 s (well inside P2* = 5 s), keeps S3 alive, answers other requests with `0x21 busyRepeatRequest`, and delivers the final positive response from `uds_server_poll()`. The ECU's main loop never blocks, which matters on a single-threaded microcontroller.

**HMAC for seed and key.** Real-world seed-key algorithms are often proprietary and weak (XOR tables, shifts). Using HMAC-SHA-256 costs about 1 KB of flash and makes the security discussion about key management rather than obscurity.

**A UDP virtual bus next to SocketCAN.** SocketCAN is the right interface on Linux and is fully supported, but `vcan` needs root and a kernel module. The hub (`vbus.py`) gives the same broadcast semantics with no privileges on any OS, and doubles as a protocol analyser with `--trace`.

**Comparison with production stacks.** An AUTOSAR Dcm/Dem pair does everything Osprey does and much more (multiple protocols, DoIP, ODX-driven generation, NvM integration). Open-source projects such as `iso14229` (C) and `udsoncan` / `can-isotp` (Python) are mature and better choices for a product. Osprey's goal is different: to be small enough to read in an afternoon while still getting the protocol details right.

## Running on real hardware

The core has no platform dependencies, so porting the ECU to a microcontroller (for example an STM32 with bxCAN or FDCAN) means writing a new `platform/` directory:

```c
static int can_tx(void *ctx, const osp_can_frame_t *f)   /* called by ISO-TP */
{
    return HAL_CAN_AddTxMessage(...) == HAL_OK ? 0 : -1;
}

void HAL_CAN_RxFifo0MsgPendingCallback(CAN_HandleTypeDef *h)
{
    /* copy into a ring buffer; the main loop calls isotp_on_can_frame() */
}

int main(void)
{
    ecu_init(&ecu, &nvm_in_flash, trng_fill, NULL, HAL_GetTick());
    for (;;) {
        /* drain the ring buffer, call ecu_on_request() on complete messages,
           ecu_tick(), isotp_poll(), and send ecu_take_status_frame() frames */
    }
}
```

On a PC, any SocketCAN adapter (a USB-CAN dongle with the `gs_usb` or `peak_usb` driver) can replace `vcan0`, and the tester can then talk to a real ECU that uses 0x7E0/0x7E8, at least for the read-only services.

## Repository layout

```
include/osprey/     public headers of the portable core (CAN, ISO-TP, UDS, DTC, crypto)
src/                the portable core: isotp.c, uds_server.c, dtc.c, crypto.c
ecu/                the simulated engine ECU: DIDs, routines, flash, monitors, image format
platform/posix/     Linux main loop, SocketCAN and UDP back ends, NVM file
tests/unit/         C unit tests and the ECU test fixture
tester/             Python package osprey_tester and its tests
  osprey_tester/    bus, isotp, uds, catalog, flash, image, vbus, mqtt, telematics, cli
scripts/demo.sh     the scripted end-to-end story
docs/misra.md       MISRA C:2012 compliance notes and deviations
```

## Limitations and future work

* **Classic CAN only.** CAN FD frames (up to 64 bytes) and the 32-bit First Frame length are not supported; the receiver answers FC.OVFLW to the escape sequence.
* **One tester at a time.** Like a real ECU with a single diagnostic connection, Osprey serves one physical tester; the telematics gateway and the CLI should not run UDS concurrently.
* **No DoIP.** Diagnostics over IP (ISO 13400) would reuse the UDS server unchanged and replace only the transport; it is the natural next step.
* **No compressed or encrypted downloads** (`dataFormatIdentifier` must be `00`) and no ReadMemoryByAddress or upload.
* **Simulated hardware.** The plant model is a first-order approximation chosen to make faults reproducible, not a physical engine model.

## References

* ISO 14229-1:2020, *Road vehicles — Unified diagnostic services (UDS) — Application layer*
* ISO 15765-2:2016, *Road vehicles — Diagnostic communication over CAN — Transport protocol and network layer services*
* SAE J2012, *Diagnostic Trouble Code Definitions*; SAE J1979 for the OBD data encodings mirrored by DIDs 0xF4xx
* AUTOSAR Classic Platform, *Specification of Diagnostic Communication Manager* and *Diagnostic Event Manager* (debouncing and status-bit model)
* AUTOSAR, *Specification of SW-C End-to-End Communication Protection Library* (alive counter and CRC protection)
* NIST FIPS 180-4 (SHA-256) and RFC 2104 (HMAC)
* OASIS, *MQTT Version 3.1.1*
* MISRA C:2012, *Guidelines for the use of the C language in critical systems*

## Related projects

Osprey is part of a small set of from-scratch embedded projects:

* [kestrel-rtos](https://github.com/mohamed-khmila/kestrel-rtos): a preemptive RTOS for Cortex-M3 with priority inheritance
* [ironboot](https://github.com/mohamed-khmila/ironboot): a secure bootloader with signed over-the-air updates
* [vibesentinel](https://github.com/mohamed-khmila/vibesentinel): predictive maintenance on an ESP32 with TinyML and MQTT
* [sentinel-gateway](https://github.com/mohamed-khmila/sentinel-gateway): an edge gateway and dashboard for the sensor fleet

## License

MIT, see [LICENSE](LICENSE).
