"""CAN bus access for the tester: SocketCAN or the Osprey UDP virtual bus.

Both back ends expose the same two calls::

    bus.send(can_id, data)            # data: up to 8 bytes
    frame = bus.recv(timeout=0.1)     # -> (can_id, data) or None

Bus specifications use the same syntax as the C ECU::

    udp:127.0.0.1:29536     the virtual bus hub (python -m osprey_tester.vbus)
    socketcan:vcan0         a SocketCAN interface (Linux only)
"""

from __future__ import annotations

import select
import socket
import struct
import time
from typing import Optional, Tuple

Frame = Tuple[int, bytes]

#: Linux ``struct can_frame``: id (u32), dlc (u8), 3 pad bytes, 8 data bytes.
CAN_FRAME_FMT = "<IB3x8s"
CAN_FRAME_LEN = struct.calcsize(CAN_FRAME_FMT)  # 16
CAN_EFF_FLAG = 0x80000000
DEFAULT_BUS = "udp:127.0.0.1:29536"


def pack_frame(can_id: int, data: bytes) -> bytes:
    if len(data) > 8:
        raise ValueError("classic CAN carries at most 8 data bytes")
    return struct.pack(CAN_FRAME_FMT, can_id, len(data), data.ljust(8, b"\x00"))


def unpack_frame(raw: bytes) -> Frame:
    can_id, dlc, data = struct.unpack(CAN_FRAME_FMT, raw)
    return can_id, data[: min(dlc, 8)]


class Bus:
    """Common interface; see :func:`open_bus`."""

    def send(self, can_id: int, data: bytes) -> None:  # pragma: no cover - interface
        raise NotImplementedError

    def recv(self, timeout: float) -> Optional[Frame]:  # pragma: no cover - interface
        raise NotImplementedError

    def close(self) -> None:  # pragma: no cover - interface
        raise NotImplementedError

    def __enter__(self) -> "Bus":
        return self

    def __exit__(self, *exc) -> None:
        self.close()


class UdpBus(Bus):
    """A node on the virtual bus. The hub forwards every frame to every
    other registered node, which is exactly what a CAN bus does."""

    KEEPALIVE_S = 1.0

    def __init__(self, host: str, port: int):
        self.hub = (host, port)
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("0.0.0.0", 0))
        self._last_hello = 0.0
        self._hello()

    def _hello(self) -> None:
        self.sock.sendto(b"H", self.hub)
        self._last_hello = time.monotonic()

    def send(self, can_id: int, data: bytes) -> None:
        self.sock.sendto(pack_frame(can_id, data), self.hub)

    def recv(self, timeout: float) -> Optional[Frame]:
        deadline = time.monotonic() + max(timeout, 0.0)
        while True:
            now = time.monotonic()
            if now - self._last_hello > self.KEEPALIVE_S:
                self._hello()
            remaining = deadline - now
            ready, _, _ = select.select([self.sock], [], [], max(remaining, 0.0))
            if not ready:
                return None
            raw = self.sock.recv(64)
            if len(raw) == CAN_FRAME_LEN:
                return unpack_frame(raw)
            if time.monotonic() >= deadline:
                return None

    def close(self) -> None:
        self.sock.close()


class SocketCanBus(Bus):
    """A raw SocketCAN socket (uses only the standard library)."""

    def __init__(self, ifname: str):
        if not hasattr(socket, "AF_CAN"):
            raise OSError("SocketCAN is only available on Linux")
        self.sock = socket.socket(socket.AF_CAN, socket.SOCK_RAW, socket.CAN_RAW)
        self.sock.bind((ifname,))

    def send(self, can_id: int, data: bytes) -> None:
        self.sock.send(pack_frame(can_id, data))

    def recv(self, timeout: float) -> Optional[Frame]:
        ready, _, _ = select.select([self.sock], [], [], max(timeout, 0.0))
        if not ready:
            return None
        return unpack_frame(self.sock.recv(CAN_FRAME_LEN))

    def close(self) -> None:
        self.sock.close()


def open_bus(spec: str = DEFAULT_BUS) -> Bus:
    """Open ``udp:HOST:PORT`` or ``socketcan:IFNAME``."""
    kind, _, rest = spec.partition(":")
    if kind == "udp":
        host, _, port = rest.rpartition(":")
        return UdpBus(host or "127.0.0.1", int(port))
    if kind == "socketcan":
        return SocketCanBus(rest)
    raise ValueError(f"unknown bus '{spec}' (use udp:HOST:PORT or socketcan:IFNAME)")
