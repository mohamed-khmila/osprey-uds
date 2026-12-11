"""ISO 14229-1 UDS client.

Each method builds one request, sends it over ISO-TP and returns the useful
part of the positive response. Negative responses raise
:class:`NegativeResponse`, except NRC 0x78 (responsePending), which is
handled here: the client simply keeps listening, with the longer P2*
timeout, until the real answer arrives.

Example::

    client = UdsClient(IsoTpConnection(open_bus("udp:127.0.0.1:29536")))
    client.diagnostic_session_control(3)
    client.security_access(0x01, secret)
    client.write_data_by_identifier(0xF190, b"WVWZZZ1KZAW000001")
"""

from __future__ import annotations

import hashlib
import hmac
import time
from dataclasses import dataclass
from typing import Dict, List, Optional, Tuple

from .catalog import DIDS
from .isotp import IsoTpConnection, IsoTpError

NRC_NAMES = {
    0x10: "generalReject",
    0x11: "serviceNotSupported",
    0x12: "subFunctionNotSupported",
    0x13: "incorrectMessageLengthOrInvalidFormat",
    0x14: "responseTooLong",
    0x21: "busyRepeatRequest",
    0x22: "conditionsNotCorrect",
    0x24: "requestSequenceError",
    0x31: "requestOutOfRange",
    0x33: "securityAccessDenied",
    0x35: "invalidKey",
    0x36: "exceededNumberOfAttempts",
    0x37: "requiredTimeDelayNotExpired",
    0x70: "uploadDownloadNotAccepted",
    0x71: "transferDataSuspended",
    0x72: "generalProgrammingFailure",
    0x73: "wrongBlockSequenceCounter",
    0x78: "requestCorrectlyReceived-ResponsePending",
    0x7E: "subFunctionNotSupportedInActiveSession",
    0x7F: "serviceNotSupportedInActiveSession",
}

SEED_LEN = 8
KEY_LEN = 8


class UdsError(Exception):
    pass


class NegativeResponse(UdsError):
    def __init__(self, sid: int, nrc: int):
        self.sid = sid
        self.nrc = nrc
        super().__init__(f"service 0x{sid:02X} rejected: NRC 0x{nrc:02X} {NRC_NAMES.get(nrc, '?')}")


class NoResponse(UdsError):
    pass


def compute_key(secret: bytes, seed: bytes) -> bytes:
    """SecurityAccess key: the first 8 bytes of HMAC-SHA-256(secret, seed).

    Must match ``uds_compute_key()`` in ``src/uds_server.c``.
    """
    return hmac.new(secret, seed, hashlib.sha256).digest()[:KEY_LEN]


#: Demo secrets, identical to the ones compiled into the simulated ECU.
DEMO_SECRETS = {
    0x01: b"osprey-demo-extended-L01",
    0x11: b"osprey-demo-programming-L11",
}


@dataclass
class SessionTiming:
    session: int
    p2_ms: int
    p2_star_ms: int


class UdsClient:
    def __init__(self, conn: IsoTpConnection, p2: float = 1.0, p2_star: float = 5.5,
                 log=None):
        # P2 on the tester side is the ECU's P2 (50 ms) plus bus and OS
        # latency; a generous 1 s keeps the demo robust on slow CI runners.
        self.conn = conn
        self.p2 = p2
        self.p2_star = p2_star
        self.log = log

    # ------------------------------------------------------------ core
    def request(self, payload: bytes, suppress: bool = False) -> Optional[bytes]:
        sid = payload[0]
        if self.log:
            self.log("->", payload)
        self.conn.send(payload)
        timeout = self.p2
        while True:
            try:
                rsp = self.conn.recv(timeout=0.25 if suppress else timeout)
            except IsoTpError as exc:
                if suppress and "timeout" in str(exc):
                    return None  # silence is the expected answer
                raise NoResponse(f"no response to service 0x{sid:02X} ({exc})") from exc
            if self.log:
                self.log("<-", rsp)
            if rsp[0] == 0x7F and len(rsp) >= 3 and rsp[1] == sid:
                if rsp[2] == 0x78:
                    timeout = self.p2_star  # ECU is busy but alive
                    continue
                raise NegativeResponse(sid, rsp[2])
            if rsp[0] == sid + 0x40:
                return rsp
            # A late answer to something else: ignore it and keep waiting.

    @staticmethod
    def _sf(sub: int, suppress: bool) -> int:
        return sub | (0x80 if suppress else 0)

    # --------------------------------------------------------- services
    def diagnostic_session_control(self, session: int) -> SessionTiming:
        rsp = self.request(bytes([0x10, session]))
        return SessionTiming(rsp[1], int.from_bytes(rsp[2:4], "big"),
                             int.from_bytes(rsp[4:6], "big") * 10)

    def ecu_reset(self, reset_type: int = 0x01) -> None:
        self.request(bytes([0x11, reset_type]))

    def tester_present(self, suppress: bool = True) -> None:
        self.request(bytes([0x3E, self._sf(0x00, suppress)]), suppress=suppress)

    def security_access(self, level: int, secret: Optional[bytes] = None) -> bool:
        """Unlock ``level`` (odd number). Returns False if it was already unlocked."""
        secret = DEMO_SECRETS[level] if secret is None else secret
        seed = self.request(bytes([0x27, level]))[2:]
        if not any(seed):
            return False
        key = compute_key(secret, seed)
        self.request(bytes([0x27, level + 1]) + key)
        return True

    def communication_control(self, control: int, comm_type: int = 0x01,
                              suppress: bool = False) -> None:
        self.request(bytes([0x28, self._sf(control, suppress), comm_type]), suppress=suppress)

    def control_dtc_setting(self, on: bool, suppress: bool = False) -> None:
        self.request(bytes([0x85, self._sf(0x01 if on else 0x02, suppress)]), suppress=suppress)

    def read_data_by_identifier(self, *dids: int) -> Dict[int, bytes]:
        req = bytes([0x22]) + b"".join(d.to_bytes(2, "big") for d in dids)
        rsp = self.request(req)
        out: Dict[int, bytes] = {}
        i = 1
        while i < len(rsp):
            did = int.from_bytes(rsp[i : i + 2], "big")
            if did not in DIDS:
                raise UdsError(f"cannot parse unknown DID 0x{did:04X}")
            n = DIDS[did].length
            out[did] = rsp[i + 2 : i + 2 + n]
            i += 2 + n
        return out

    def write_data_by_identifier(self, did: int, data: bytes) -> None:
        self.request(bytes([0x2E]) + did.to_bytes(2, "big") + data)

    def clear_dtc(self, group: int = 0xFFFFFF) -> None:
        self.request(bytes([0x14]) + group.to_bytes(3, "big"))

    def dtc_count(self, mask: int = 0xFF) -> int:
        rsp = self.request(bytes([0x19, 0x01, mask]))
        return int.from_bytes(rsp[4:6], "big")

    def read_dtcs(self, mask: int = 0xFF) -> List[Tuple[int, int]]:
        rsp = self.request(bytes([0x19, 0x02, mask]))
        return [
            (int.from_bytes(rsp[i : i + 3], "big"), rsp[i + 3])
            for i in range(3, len(rsp) - 3, 4)
        ]

    def read_supported_dtcs(self) -> List[Tuple[int, int]]:
        rsp = self.request(bytes([0x19, 0x0A]))
        return [
            (int.from_bytes(rsp[i : i + 3], "big"), rsp[i + 3])
            for i in range(3, len(rsp) - 3, 4)
        ]

    def read_snapshot(self, dtc: int, record: int = 0x01) -> Dict[int, bytes]:
        """Freeze frame captured when the DTC first failed (DID -> raw bytes)."""
        rsp = self.request(bytes([0x19, 0x04]) + dtc.to_bytes(3, "big") + bytes([record]))
        out: Dict[int, bytes] = {}
        if len(rsp) <= 6:
            return out
        count, i = rsp[7], 8
        for _ in range(count):
            did = int.from_bytes(rsp[i : i + 2], "big")
            n = DIDS[did].length
            out[did] = rsp[i + 2 : i + 2 + n]
            i += 2 + n
        return out

    def read_extended_data(self, dtc: int) -> Dict[str, int]:
        rsp = self.request(bytes([0x19, 0x06]) + dtc.to_bytes(3, "big") + b"\xFF")
        names = {1: "occurrences", 2: "aging_counter", 3: "fault_detection_counter"}
        out, i = {}, 6
        while i + 1 < len(rsp):
            value = rsp[i + 1]
            if rsp[i] == 3 and value > 127:
                value -= 256
            out[names.get(rsp[i], f"record_{rsp[i]:02X}")] = value
            i += 2
        return out

    def routine_control(self, control: int, rid: int, data: bytes = b"") -> bytes:
        rsp = self.request(bytes([0x31, control]) + rid.to_bytes(2, "big") + data)
        return rsp[4:]

    def request_download(self, address: int, size: int) -> int:
        """Returns maxNumberOfBlockLength (bytes per TransferData request)."""
        rsp = self.request(bytes([0x34, 0x00, 0x44]) + address.to_bytes(4, "big")
                           + size.to_bytes(4, "big"))
        n = rsp[1] >> 4
        return int.from_bytes(rsp[2 : 2 + n], "big")

    def transfer_data(self, counter: int, data: bytes) -> None:
        self.request(bytes([0x36, counter & 0xFF]) + data)

    def request_transfer_exit(self) -> None:
        self.request(bytes([0x37]))

    # ------------------------------------------------------- functional
    def discover(self, listen: float = 0.3) -> List[int]:
        """Functional TesterPresent on 0x7DF; returns the CAN ids that answered."""
        self.conn.send_functional(bytes([0x3E, 0x00]))
        found = []
        deadline = time.monotonic() + listen
        while (remaining := deadline - time.monotonic()) > 0:
            frame = self.conn.bus.recv(remaining)
            if frame and len(frame[1]) >= 3 and frame[1][0] == 0x02 and frame[1][1] == 0x7E:
                found.append(frame[0])
        return sorted(set(found))
