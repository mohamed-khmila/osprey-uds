"""ISO 15765-2 (ISO-TP) for the tester side, written for readability.

The tester is a PC tool, so unlike the ECU implementation this one is
blocking: :meth:`IsoTpConnection.send` returns once the last consecutive
frame is out, and :meth:`IsoTpConnection.recv` returns a whole message.

Frames that do not belong to this connection (for example the ECU's
periodic EngineStatus broadcast) are handed to an optional callback rather
than silently dropped, so a telematics unit can listen to the bus while it
talks UDS.
"""

from __future__ import annotations

import time
from typing import Callable, Optional

from .bus import Bus

SF, FF, CF, FC = 0x0, 0x1, 0x2, 0x3
FS_CTS, FS_WAIT, FS_OVFLW = 0x0, 0x1, 0x2
MAX_PAYLOAD = 4095


class IsoTpError(Exception):
    """Transport failure: timeout, wrong sequence number, overflow..."""


def stmin_to_seconds(raw: int) -> float:
    if raw <= 0x7F:
        return raw / 1000.0
    if 0xF1 <= raw <= 0xF9:
        return (raw - 0xF0) / 10000.0
    return 0.127


class IsoTpConnection:
    def __init__(
        self,
        bus: Bus,
        tx_id: int = 0x7E0,
        rx_id: int = 0x7E8,
        block_size: int = 8,
        st_min: int = 0,
        padding: Optional[int] = 0xCC,
        timeout: float = 1.0,
        on_foreign_frame: Optional[Callable[[int, bytes], None]] = None,
        trace: Optional[Callable[[str, int, bytes], None]] = None,
    ):
        self.bus = bus
        self.tx_id = tx_id
        self.rx_id = rx_id
        self.block_size = block_size
        self.st_min = st_min
        self.padding = padding
        self.timeout = timeout
        self.on_foreign_frame = on_foreign_frame
        self.trace = trace

    # ------------------------------------------------------------ helpers
    def _emit(self, payload: bytes, can_id: Optional[int] = None) -> None:
        if self.padding is not None:
            payload = payload.ljust(8, bytes([self.padding]))
        can_id = self.tx_id if can_id is None else can_id
        if self.trace:
            self.trace("tx", can_id, payload)
        self.bus.send(can_id, payload)

    def _next_frame(self, deadline: float) -> bytes:
        """Wait for the next frame on rx_id, dispatching the others."""
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise IsoTpError("timeout")
            frame = self.bus.recv(remaining)
            if frame is None:
                continue
            can_id, data = frame
            if can_id == self.rx_id and data:
                if self.trace:
                    self.trace("rx", can_id, data)
                return data
            if self.on_foreign_frame:
                self.on_foreign_frame(can_id, data)

    # --------------------------------------------------------------- send
    def send(self, data: bytes) -> None:
        n = len(data)
        if not 0 < n <= MAX_PAYLOAD:
            raise ValueError("ISO-TP payload must be 1..4095 bytes")
        if n <= 7:
            self._emit(bytes([(SF << 4) | n]) + data)
            return

        self._emit(bytes([(FF << 4) | (n >> 8), n & 0xFF]) + data[:6])
        offset, sn = 6, 1
        while offset < n:
            block_size, gap = self._wait_flow_control()
            sent_in_block = 0
            while offset < n and (block_size == 0 or sent_in_block < block_size):
                chunk = data[offset : offset + 7]
                self._emit(bytes([(CF << 4) | sn]) + chunk)
                offset += len(chunk)
                sn = (sn + 1) & 0x0F
                sent_in_block += 1
                if gap and offset < n:
                    time.sleep(gap)

    def _wait_flow_control(self) -> tuple[int, float]:
        waits = 0
        deadline = time.monotonic() + self.timeout
        while True:
            data = self._next_frame(deadline)
            if data[0] >> 4 != FC:
                continue
            status = data[0] & 0x0F
            if status == FS_CTS:
                return data[1], stmin_to_seconds(data[2])
            if status == FS_WAIT:
                waits += 1
                if waits > 8:
                    raise IsoTpError("too many FC.WAIT")
                deadline = time.monotonic() + self.timeout
                continue
            if status == FS_OVFLW:
                raise IsoTpError("receiver overflow (message too long for the ECU)")
            raise IsoTpError(f"invalid flow status {status}")

    # --------------------------------------------------------------- recv
    def recv(self, timeout: Optional[float] = None) -> bytes:
        deadline = time.monotonic() + (self.timeout if timeout is None else timeout)
        while True:
            data = self._next_frame(deadline)
            pci = data[0] >> 4
            if pci == SF:
                n = data[0] & 0x0F
                if 0 < n <= 7 and len(data) > n:
                    return bytes(data[1 : 1 + n])
            elif pci == FF:
                return self._receive_multi(data)
            # stray CF/FC: ignore and keep waiting

    def _receive_multi(self, ff: bytes) -> bytes:
        n = ((ff[0] & 0x0F) << 8) | ff[1]
        if n == 0 or n > MAX_PAYLOAD:
            self._emit(bytes([(FC << 4) | FS_OVFLW, 0, 0]))
            raise IsoTpError("first frame too long")
        buf = bytearray(ff[2:8])
        sn = 1
        in_block = 0
        self._emit(bytes([(FC << 4) | FS_CTS, self.block_size, self.st_min]))
        while len(buf) < n:
            data = self._next_frame(time.monotonic() + self.timeout)
            if data[0] >> 4 != CF:
                continue
            if data[0] & 0x0F != sn:
                raise IsoTpError(f"wrong sequence number {data[0] & 0x0F}, expected {sn}")
            buf += data[1 : 1 + min(7, n - len(buf))]
            sn = (sn + 1) & 0x0F
            in_block += 1
            if self.block_size and in_block == self.block_size and len(buf) < n:
                in_block = 0
                self._emit(bytes([(FC << 4) | FS_CTS, self.block_size, self.st_min]))
        return bytes(buf)

    def send_functional(self, data: bytes, functional_id: int = 0x7DF) -> None:
        """Broadcast a single-frame request to every ECU."""
        if not 0 < len(data) <= 7:
            raise ValueError("functional requests must fit in a single frame")
        self._emit(bytes([len(data)]) + data, can_id=functional_id)

    def drain(self, duration: float = 0.0) -> None:
        """Process (and dispatch) frames for a while, e.g. while idle."""
        deadline = time.monotonic() + duration
        while True:
            remaining = deadline - time.monotonic()
            frame = self.bus.recv(max(remaining, 0.0))
            if frame is not None and frame[0] != self.rx_id and self.on_foreign_frame:
                self.on_foreign_frame(*frame)
            if frame is None and remaining <= 0:
                return
