"""The ECU's diagnostic description, tester side.

In industry this information lives in an ODX or CDD file produced by the
diagnostic engineer and loaded by tools such as CANoe or a workshop tester.
Here it is a plain Python table that mirrors ``ecu/ecu_app.c``.
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Callable, Dict

SESSIONS = {1: "default", 2: "programming", 3: "extended"}


def _ascii(raw: bytes) -> str:
    return raw.decode("ascii", "replace").rstrip(" \x00")


def _u16(raw: bytes) -> int:
    return int.from_bytes(raw, "big")


@dataclass(frozen=True)
class Did:
    did: int
    name: str
    length: int
    decode: Callable[[bytes], object]
    unit: str = ""


DIDS: Dict[int, Did] = {
    d.did: d
    for d in [
        Did(0xF186, "Active diagnostic session", 1, lambda r: SESSIONS.get(r[0], hex(r[0]))),
        Did(0xF187, "Spare part number", 12, _ascii),
        Did(0xF18A, "System supplier", 6, _ascii),
        Did(0xF18C, "ECU serial number", 10, _ascii),
        Did(0xF190, "VIN", 17, _ascii),
        Did(0xF195, "Software version", 8, _ascii),
        Did(0xF15B, "Programming fingerprint", 9,
            lambda r: f"20{r[0]:02x}-{r[1]:02x}-{r[2]:02x} by {_ascii(r[3:]) or '-'}"
            if r[0] or r[3] else "never reprogrammed"),
        Did(0xF40C, "Engine speed", 2, lambda r: _u16(r) / 4.0, "rpm"),
        Did(0xF40D, "Vehicle speed", 1, lambda r: r[0], "km/h"),
        Did(0xF405, "Coolant temperature", 1, lambda r: r[0] - 40, "degC"),
        Did(0xF442, "Control module voltage", 2, lambda r: _u16(r) / 1000.0, "V"),
        Did(0xFD00, "Simulation fault mask", 1, lambda r: r[0]),
    ]
}

IDENTIFICATION = [0xF190, 0xF187, 0xF18C, 0xF18A, 0xF195, 0xF15B, 0xF186]
LIVE_DATA = [0xF40C, 0xF40D, 0xF405, 0xF442]

DTC_NAMES = {
    0x021700: "Engine coolant over-temperature",
    0x056200: "System voltage low",
    0x403500: "Left front wheel speed sensor",
    0x060100: "Control module memory checksum error",
}

STATUS_BITS = [
    (0x01, "testFailed"),
    (0x02, "testFailedThisOperationCycle"),
    (0x04, "pendingDTC"),
    (0x08, "confirmedDTC"),
    (0x10, "testNotCompletedSinceLastClear"),
    (0x20, "testFailedSinceLastClear"),
    (0x40, "testNotCompletedThisOperationCycle"),
    (0x80, "warningIndicatorRequested"),
]

FAULTS = {"overheat": 0x01, "lowvolt": 0x02, "wheel": 0x04, "driving": 0x08}

ROUTINES = {0xFF00: "eraseMemory", 0xFF01: "checkProgrammingDependencies", 0x0203: "coolingFanTest"}


def dtc_to_str(code: int) -> str:
    """Render a 3-byte ISO 14229 DTC in SAE J2012 notation, e.g. 0x021700 -> 'P0217-00'.

    The two most significant bits of the first byte select the system:
    00 powertrain (P), 01 chassis (C), 10 body (B), 11 network (U).
    """
    hi = (code >> 16) & 0xFF
    mid = (code >> 8) & 0xFF
    ftb = code & 0xFF
    letter = "PCBU"[hi >> 6]
    return f"{letter}{(hi >> 4) & 0x3}{hi & 0xF:X}{mid >> 4:X}{mid & 0xF:X}-{ftb:02X}"


def status_flags(status: int) -> list[str]:
    return [name for bit, name in STATUS_BITS if status & bit]


def short_status(status: int) -> str:
    """Compact human view: 'confirmed, failing now, lamp ON'."""
    parts = []
    if status & 0x01:
        parts.append("failing now")
    if status & 0x08:
        parts.append("confirmed")
    elif status & 0x04:
        parts.append("pending")
    elif status & 0x20:
        parts.append("history")
    if status & 0x80:
        parts.append("lamp ON")
    return ", ".join(parts) or "no fault"


def decode_did(did: int, raw: bytes) -> object:
    info = DIDS.get(did)
    return info.decode(raw) if info else raw.hex(" ")
