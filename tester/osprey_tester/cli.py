"""``osprey`` - a command-line diagnostic tester.

    python -m osprey_tester info                   identification data
    python -m osprey_tester live [--watch]         engine speed, coolant, voltage...
    python -m osprey_tester dtc [--details]        stored trouble codes
    python -m osprey_tester clear-dtc              ClearDiagnosticInformation
    python -m osprey_tester inject overheat        fault injection (simulation DID 0xFD00)
    python -m osprey_tester write-vin VIN          secured WriteDataByIdentifier
    python -m osprey_tester fan --duty 80          cooling-fan actuator test (routine 0x0203)
    python -m osprey_tester flash app.bin          full reprogramming sequence
    python -m osprey_tester scan                   functional TesterPresent, list ECUs
    python -m osprey_tester raw 22F190             send any request as hex

Add ``-v`` to print every request and response, ``--bus socketcan:vcan0``
to use a SocketCAN interface instead of the virtual bus.
"""

from __future__ import annotations

import argparse
import sys
import time

from . import catalog
from .bus import DEFAULT_BUS, open_bus
from .flash import FlashError, program
from .isotp import IsoTpConnection, IsoTpError
from .uds import NRC_NAMES, UdsClient, UdsError


def _hex(b: bytes) -> str:
    return " ".join(f"{x:02X}" for x in b)


def _log(direction: str, payload: bytes) -> None:
    shown = _hex(payload[:24]) + (f" ... ({len(payload)} bytes)" if len(payload) > 24 else "")
    print(f"    {direction} {shown}")


def _fmt(did: int, raw: bytes) -> str:
    info = catalog.DIDS.get(did)
    value = catalog.decode_did(did, raw)
    unit = f" {info.unit}" if info and info.unit else ""
    if isinstance(value, float):
        value = f"{value:.1f}" if info and info.unit != "V" else f"{value:.2f}"
    return f"{value}{unit}"


def cmd_info(c: UdsClient, args) -> None:
    data = c.read_data_by_identifier(*catalog.IDENTIFICATION)
    for did in catalog.IDENTIFICATION:
        print(f"  {catalog.DIDS[did].name:<26} (0x{did:04X})  {_fmt(did, data[did])}")


def cmd_live(c: UdsClient, args) -> None:
    while True:
        data = c.read_data_by_identifier(*catalog.LIVE_DATA)
        line = "   ".join(f"{catalog.DIDS[d].name}: {_fmt(d, data[d])}" for d in catalog.LIVE_DATA)
        print("  " + line, flush=True)
        if not args.watch:
            return
        time.sleep(args.interval)


def cmd_dtc(c: UdsClient, args) -> None:
    dtcs = c.read_dtcs(args.mask)
    if not dtcs:
        print(f"  no DTC matches status mask 0x{args.mask:02X}")
        return
    for code, status in dtcs:
        name = catalog.DTC_NAMES.get(code, "")
        print(f"  {catalog.dtc_to_str(code)}  {name:<38} status 0x{status:02X}  "
              f"({catalog.short_status(status)})")
        if args.details:
            print(f"      flags: {', '.join(catalog.status_flags(status))}")
            ext = c.read_extended_data(code)
            print(f"      extended data: {ext}")
            snap = c.read_snapshot(code)
            if snap:
                frame = ", ".join(f"{catalog.DIDS[d].name} {_fmt(d, v)}" for d, v in snap.items())
                print(f"      freeze frame: {frame}")


def cmd_clear(c: UdsClient, args) -> None:
    c.clear_dtc(args.group)
    print("  DTC memory cleared")


def cmd_inject(c: UdsClient, args) -> None:
    mask = 0
    for name in args.faults:
        if name != "none":
            mask |= catalog.FAULTS[name]
    c.diagnostic_session_control(0x03)
    c.write_data_by_identifier(0xFD00, bytes([mask]))
    c.diagnostic_session_control(0x01)
    active = [n for n, bit in catalog.FAULTS.items() if mask & bit] or ["none"]
    print(f"  simulation faults now: {', '.join(active)} (0x{mask:02X})")


def cmd_write_vin(c: UdsClient, args) -> None:
    vin = args.vin.upper()
    if len(vin) != 17:
        raise SystemExit("a VIN has exactly 17 characters")
    c.diagnostic_session_control(0x03)
    c.security_access(0x01)
    c.write_data_by_identifier(0xF190, vin.encode())
    print(f"  VIN written: {c.read_data_by_identifier(0xF190)[0xF190].decode()}")


def cmd_fan(c: UdsClient, args) -> None:
    c.diagnostic_session_control(0x03)
    c.routine_control(0x01, 0x0203, bytes([args.duty]))
    print(f"  fan running at {args.duty} %", flush=True)
    end = time.monotonic() + args.seconds
    while time.monotonic() < end:
        time.sleep(min(1.0, max(0.0, end - time.monotonic())))
        c.tester_present()
    c.routine_control(0x02, 0x0203)
    res = c.routine_control(0x03, 0x0203)
    print(f"  stopped; ECU measured {int.from_bytes(res[2:6], 'big')} ms at {res[1]} %")
    c.diagnostic_session_control(0x01)


def cmd_flash(c: UdsClient, args) -> None:
    image = open(args.file, "rb").read()

    interactive = sys.stdout.isatty()
    shown = set()

    def bar(done: int, total: int) -> None:
        width = 30
        filled = width * done // total
        line = f"      [{'#' * filled}{'.' * (width - filled)}] {done}/{total} bytes"
        if interactive:
            sys.stdout.write("\r" + line + ("\n" if done == total else ""))
        elif (quarter := 4 * done // total) not in shown:   # logs: 0/25/50/75/100 %
            shown.add(quarter)
            sys.stdout.write(line + "\n")
        sys.stdout.flush()

    t0 = time.monotonic()
    version = program(c, image, step=lambda s: print(f"  {s}", flush=True), progress=bar)
    print(f"  done in {time.monotonic() - t0:.1f} s: ECU now runs software {version}")


def cmd_scan(c: UdsClient, args) -> None:
    ids = c.discover()
    if not ids:
        print("  no ECU answered the functional TesterPresent")
    for i in ids:
        print(f"  ECU answering on 0x{i:03X} (physical request id 0x{i - 8:03X})")


def cmd_raw(c: UdsClient, args) -> None:
    req = bytes.fromhex(args.hex)
    c.conn.send(req)
    while True:
        rsp = c.conn.recv(timeout=c.p2_star)
        print(f"  {_hex(rsp)}")
        if rsp[0] == 0x7F and len(rsp) >= 3:
            print(f"  negative response: {NRC_NAMES.get(rsp[2], '?')}")
            if rsp[2] == 0x78:
                continue
        return


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(prog="osprey", description="UDS diagnostic tester for the Osprey ECU")
    ap.add_argument("--bus", default=DEFAULT_BUS, help=f"bus spec (default {DEFAULT_BUS})")
    ap.add_argument("--tx", type=lambda s: int(s, 0), default=0x7E0, help="request CAN id")
    ap.add_argument("--rx", type=lambda s: int(s, 0), default=0x7E8, help="response CAN id")
    ap.add_argument("-v", "--verbose", action="store_true", help="print UDS traffic")
    sub = ap.add_subparsers(dest="cmd", required=True)

    sub.add_parser("info").set_defaults(fn=cmd_info)
    p = sub.add_parser("live")
    p.add_argument("--watch", action="store_true")
    p.add_argument("--interval", type=float, default=0.5)
    p.set_defaults(fn=cmd_live)
    p = sub.add_parser("dtc")
    p.add_argument("--mask", type=lambda s: int(s, 0), default=0x2D,
                   help="status mask (default 0x2D: failed, pending, confirmed, since clear)")
    p.add_argument("--details", action="store_true", help="freeze frame and counters")
    p.set_defaults(fn=cmd_dtc)
    p = sub.add_parser("clear-dtc")
    p.add_argument("--group", type=lambda s: int(s, 0), default=0xFFFFFF)
    p.set_defaults(fn=cmd_clear)
    p = sub.add_parser("inject")
    p.add_argument("faults", nargs="+", choices=list(catalog.FAULTS) + ["none"])
    p.set_defaults(fn=cmd_inject)
    p = sub.add_parser("write-vin")
    p.add_argument("vin")
    p.set_defaults(fn=cmd_write_vin)
    p = sub.add_parser("fan")
    p.add_argument("--duty", type=int, default=80)
    p.add_argument("--seconds", type=float, default=2.0)
    p.set_defaults(fn=cmd_fan)
    p = sub.add_parser("flash")
    p.add_argument("file")
    p.set_defaults(fn=cmd_flash)
    sub.add_parser("scan").set_defaults(fn=cmd_scan)
    p = sub.add_parser("raw")
    p.add_argument("hex", help="request bytes, e.g. 22F190 or '19 02 FF'")
    p.set_defaults(fn=cmd_raw)
    return ap


def main(argv=None) -> int:
    args = build_parser().parse_args(argv)
    if args.cmd == "raw":
        args.hex = args.hex.replace(" ", "")
    with open_bus(args.bus) as bus:
        client = UdsClient(IsoTpConnection(bus, args.tx, args.rx),
                           log=_log if args.verbose else None)
        try:
            args.fn(client, args)
        except (UdsError, IsoTpError, FlashError) as exc:
            print(f"  error: {exc}", file=sys.stderr)
            return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
