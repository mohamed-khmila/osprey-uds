"""Telematics gateway: the vehicle's link to the cloud.

A telematics control unit (TCU) sits on the vehicle CAN bus and on a
cellular network at the same time. This one does three jobs:

1. **Listens** to the ECU's periodic EngineStatus frame (0x0C9) and checks
   its end-to-end protection (alive counter + CRC-8 SAE J1850), the cheap
   way to get live data without loading the ECU.
2. **Polls** the ECU over UDS for what is not broadcast: the VIN once, the
   DTC list every cycle.
3. **Bridges to MQTT**, so a back office can watch the fleet and run
   remote diagnostics::

       osprey/vehicles/<VIN>/status        "online" / "offline" (retained, Last Will)
       osprey/vehicles/<VIN>/telemetry     JSON, every interval
       osprey/vehicles/<VIN>/dtc           JSON, retained, published on change
       osprey/vehicles/<VIN>/cmd           JSON commands from the back office
       osprey/vehicles/<VIN>/cmd/response  JSON results

Remote command examples (publish to .../cmd)::

    {"id": "42", "cmd": "read_dtc"}
    {"id": "43", "cmd": "clear_dtc"}
    {"id": "44", "cmd": "read_did", "did": "F195"}
    {"id": "45", "cmd": "dtc_details", "dtc": "P0217-00"}

Run::

    python -m osprey_tester.telematics --broker 127.0.0.1:1883 --interval 2
"""

from __future__ import annotations

import argparse
import json
import queue
import sys
import time
from typing import Any, Dict, Optional

from . import catalog
from .bus import DEFAULT_BUS, open_bus
from .isotp import IsoTpConnection
from .mqtt import MqttClient
from .uds import UdsClient, UdsError

STATUS_FRAME_ID = 0x0C9


def crc8_j1850(data: bytes) -> int:
    crc = 0xFF
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1D) & 0xFF if crc & 0x80 else (crc << 1) & 0xFF
    return crc ^ 0xFF


def parse_dtc(text: str) -> int:
    """'P0217-00' -> 0x021700 (inverse of catalog.dtc_to_str)."""
    letter, digits = text[0].upper(), text[1:].replace("-", "")
    hi = ("PCBU".index(letter) << 6) | (int(digits[0]) << 4) | int(digits[1], 16)
    mid = int(digits[2:4], 16)
    ftb = int(digits[4:6] or "00", 16)
    return (hi << 16) | (mid << 8) | ftb


def _round(value: Any) -> Any:
    return round(value, 2) if isinstance(value, float) else value


class EngineStatusMonitor:
    """Decodes 0x0C9 and validates it like an AUTOSAR E2E receiver would."""

    def __init__(self) -> None:
        self.last: Optional[Dict[str, Any]] = None
        self.received = 0
        self.crc_errors = 0
        self.counter_jumps = 0
        self._counter: Optional[int] = None

    def on_frame(self, can_id: int, data: bytes) -> None:
        if can_id != STATUS_FRAME_ID or len(data) != 8:
            return
        self.received += 1
        if crc8_j1850(data[:7]) != data[7]:
            self.crc_errors += 1
            return
        counter = data[6] & 0x0F
        if self._counter is not None and counter != (self._counter + 1) & 0x0F:
            self.counter_jumps += 1  # lost or repeated frame
        self._counter = counter
        self.last = {
            "rpm": int.from_bytes(data[0:2], "big"),
            "speed_kmh": data[2],
            "coolant_c": data[3] - 40,
            "battery_v": data[4] / 10,
            "mil": bool(data[5] & 0x01),
            "fan": bool(data[5] & 0x02),
        }


class TelematicsGateway:
    def __init__(self, client: UdsClient, mqtt: MqttClient, monitor: EngineStatusMonitor,
                 prefix: str = "osprey/vehicles"):
        self.uds = client
        self.mqtt = mqtt
        self.monitor = monitor
        self.prefix = prefix
        self.vin = "UNKNOWN"
        self.commands: "queue.Queue[tuple[str, bytes]]" = queue.Queue()
        self._last_dtc_json: Optional[str] = None

    def topic(self, leaf: str) -> str:
        return f"{self.prefix}/{self.vin}/{leaf}"

    # --------------------------------------------------------- start-up
    def start(self) -> None:
        self.vin = self.uds.read_data_by_identifier(0xF190)[0xF190].decode()
        self.mqtt.on_message = lambda t, p: self.commands.put((t, p))
        self.mqtt.connect(will_topic=self.topic("status"), will_payload=b"offline")
        self.mqtt.publish(self.topic("status"), "online", retain=True)
        self.mqtt.subscribe(self.topic("cmd"))
        self.uds.conn.drain(0.3)        # catch a few 0x0C9 frames before the first report

    # ------------------------------------------------------------ cycle
    def dtc_snapshot(self) -> list[dict]:
        return [
            {"dtc": catalog.dtc_to_str(code), "name": catalog.DTC_NAMES.get(code, ""),
             "status": f"0x{status:02X}", "summary": catalog.short_status(status)}
            for code, status in self.uds.read_dtcs(0x2D)
        ]

    def publish_cycle(self) -> Dict[str, Any]:
        sw = self.uds.read_data_by_identifier(0xF195)[0xF195].decode().strip()
        telemetry = {
            "ts": round(time.time(), 3),
            "vin": self.vin,
            "software": sw,
            "engine": self.monitor.last,
            "e2e": {"frames": self.monitor.received, "crc_errors": self.monitor.crc_errors,
                    "counter_jumps": self.monitor.counter_jumps},
        }
        self.mqtt.publish(self.topic("telemetry"), json.dumps(telemetry))
        dtcs = json.dumps(self.dtc_snapshot())
        if dtcs != self._last_dtc_json:
            self.mqtt.publish(self.topic("dtc"), dtcs, retain=True)
            self._last_dtc_json = dtcs
        return telemetry

    # --------------------------------------------------------- commands
    def handle_command(self, payload: bytes) -> Dict[str, Any]:
        try:
            cmd = json.loads(payload)
        except ValueError:
            return {"ok": False, "error": "payload is not JSON"}
        reply: Dict[str, Any] = {"id": cmd.get("id"), "cmd": cmd.get("cmd")}
        try:
            name = cmd.get("cmd")
            if name == "read_dtc":
                reply["result"] = self.dtc_snapshot()
            elif name == "clear_dtc":
                self.uds.clear_dtc()
                self._last_dtc_json = None
                reply["result"] = "cleared"
            elif name == "read_did":
                did = int(str(cmd["did"]), 16)
                raw = self.uds.read_data_by_identifier(did)[did]
                value = catalog.decode_did(did, raw)
                reply["result"] = value if isinstance(value, (int, float, str)) else raw.hex()
            elif name == "dtc_details":
                code = parse_dtc(cmd["dtc"])
                snap = self.uds.read_snapshot(code)
                reply["result"] = {
                    "extended": self.uds.read_extended_data(code),
                    "freeze_frame": {catalog.DIDS[d].name: _round(catalog.decode_did(d, v))
                                     for d, v in snap.items()},
                }
            else:
                return {**reply, "ok": False, "error": f"unknown command {name!r}"}
            reply["ok"] = True
        except (UdsError, KeyError, ValueError) as exc:
            reply.update(ok=False, error=str(exc))
        return reply

    def process_commands(self) -> int:
        handled = 0
        while not self.commands.empty():
            _, payload = self.commands.get()
            self.mqtt.publish(self.topic("cmd/response"), json.dumps(self.handle_command(payload)))
            handled += 1
        return handled

    def run(self, interval: float, cycles: int = 0) -> None:
        done = 0
        while cycles == 0 or done < cycles:
            t = self.publish_cycle()
            eng = t["engine"] or {}
            print(f"[tcu] {self.vin} sw {t['software']}  rpm {eng.get('rpm')}  "
                  f"coolant {eng.get('coolant_c')} C  MIL {'ON' if eng.get('mil') else 'off'}",
                  flush=True)
            deadline = time.monotonic() + interval
            while time.monotonic() < deadline:
                self.uds.conn.drain(0.05)       # keeps the 0x0C9 monitor fed
                self.process_commands()
                self.mqtt.ping_if_due()
            done += 1


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(prog="osprey_tester.telematics", description=__doc__.split("\n")[0])
    ap.add_argument("--bus", default=DEFAULT_BUS)
    ap.add_argument("--broker", default="127.0.0.1:1883", help="MQTT broker host:port")
    ap.add_argument("--interval", type=float, default=2.0, help="seconds between reports")
    ap.add_argument("--cycles", type=int, default=0, help="stop after N reports (0 = forever)")
    args = ap.parse_args(argv)

    host, _, port = args.broker.rpartition(":")
    monitor = EngineStatusMonitor()
    with open_bus(args.bus) as bus:
        conn = IsoTpConnection(bus, on_foreign_frame=monitor.on_frame)
        gateway = TelematicsGateway(UdsClient(conn), MqttClient(host, int(port), "osprey-tcu"),
                                    monitor)
        gateway.start()
        print(f"[tcu] connected to mqtt://{args.broker}, publishing under {gateway.topic('')}",
              flush=True)
        try:
            gateway.run(args.interval, args.cycles)
        except KeyboardInterrupt:
            pass
        finally:
            gateway.mqtt.publish(gateway.topic("status"), "offline", retain=True)
            gateway.mqtt.disconnect()
    return 0


if __name__ == "__main__":
    sys.exit(main())
