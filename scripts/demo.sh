#!/usr/bin/env bash
# Osprey end-to-end demo: virtual CAN bus + simulated ECU + diagnostic tester.
#
#   ./scripts/demo.sh            run the story below
#   BUS=socketcan:vcan0 ./scripts/demo.sh   use SocketCAN instead (needs vcan0 up)
#
# The CAN trace of the whole session is written to build/demo_trace.log.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="$ROOT/build"
PORT="${PORT:-29536}"
BUS="${BUS:-udp:127.0.0.1:$PORT}"
STATE="$BUILD/demo_ecu.nvm"
PY="${PYTHON:-python3}"
cd "$ROOT/tester"

pids=()
cleanup() { for p in "${pids[@]}"; do kill "$p" 2>/dev/null || true; done; wait 2>/dev/null || true; }
trap cleanup EXIT

step() { printf '\n\033[1m== %s\033[0m\n' "$*"; }
run()  { printf '$ osprey %s\n' "$*"; "$PY" -m osprey_tester --bus "$BUS" "$@"; }

if [[ "$BUS" == udp:* ]]; then
  "$PY" -m osprey_tester.vbus --port "$PORT" --trace > "$BUILD/demo_trace.log" 2>&1 &
  pids+=($!)
  sleep 0.3
fi
"$BUILD/osprey-ecu" --bus "$BUS" --state "$STATE" --factory-reset > "$BUILD/demo_ecu.log" 2>&1 &
pids+=($!)
sleep 0.3

step "1. Who is on the bus? (functional TesterPresent to 0x7DF)"
run scan
step "2. Identification data (ReadDataByIdentifier, one multi-frame response)"
run info
step "3. Live data, encoded like OBD-II PIDs"
run live

step "4. Inject an engine overheat and watch the ECU qualify a DTC"
run inject overheat
printf '   waiting for the coolant to pass 110 degC and the debouncer to saturate'
for _ in $(seq 1 10); do sleep 1; printf '.'; done; echo
run dtc --details

step "5. Repair, then clear the fault memory"
run inject none
run clear-dtc
run dtc

step "6. Secured write: change the VIN (needs SecurityAccess level 0x01)"
run write-vin WVWZZZ1KZAW000001

step "7. Reprogram the ECU with software 1.1.0 (erase, download, verify, reset)"
"$PY" -m osprey_tester.image build --version 1.1.0 --size 24576 -o "$BUILD/firmware_v1.1.0.bin"
run flash "$BUILD/firmware_v1.1.0.bin"
run info

step "Done. CAN trace: build/demo_trace.log   ECU log: build/demo_ecu.log"
if [[ -s "$BUILD/demo_trace.log" ]]; then
  echo "First frames of the trace:"
  head -n 12 "$BUILD/demo_trace.log"
fi
