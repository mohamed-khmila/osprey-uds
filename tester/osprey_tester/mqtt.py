"""A minimal MQTT 3.1.1 client (OASIS standard), QoS 0, standard library only.

Enough of the protocol for a telematics unit: CONNECT with a Last Will,
PUBLISH (retained or not), SUBSCRIBE, PINGREQ keep-alive, DISCONNECT.
Incoming PUBLISH packets are delivered to a callback from a reader thread.

Packet anatomy, using PUBLISH as the example::

    byte 0      0x30 | retain           packet type 3, flags
    bytes 1..   remaining length        7-bit varint, continuation bit 0x80
    then        u16 topic length, topic UTF-8, payload
"""

from __future__ import annotations

import socket
import struct
import threading
import time
from typing import Callable, Optional

CONNECT, CONNACK, PUBLISH, SUBSCRIBE, SUBACK = 1, 2, 3, 8, 9
PINGREQ, PINGRESP, DISCONNECT = 12, 13, 14


class MqttError(Exception):
    pass


def encode_remaining_length(n: int) -> bytes:
    out = bytearray()
    while True:
        byte, n = n % 128, n // 128
        out.append(byte | (0x80 if n else 0))
        if not n:
            return bytes(out)


def _str(s: str) -> bytes:
    b = s.encode()
    return struct.pack("!H", len(b)) + b


def packet(ptype: int, flags: int, body: bytes) -> bytes:
    return bytes([(ptype << 4) | flags]) + encode_remaining_length(len(body)) + body


class MqttClient:
    def __init__(self, host: str = "127.0.0.1", port: int = 1883, client_id: str = "osprey",
                 keepalive: int = 30,
                 on_message: Optional[Callable[[str, bytes], None]] = None):
        self.host, self.port = host, port
        self.client_id = client_id
        self.keepalive = keepalive
        self.on_message = on_message
        self.sock: Optional[socket.socket] = None
        self._lock = threading.Lock()
        self._packet_id = 0
        self._reader: Optional[threading.Thread] = None
        self._running = False
        self._last_tx = 0.0
        self.connected = threading.Event()

    # ----------------------------------------------------------- framing
    def _send(self, data: bytes) -> None:
        with self._lock:
            assert self.sock is not None
            self.sock.sendall(data)
            self._last_tx = time.monotonic()

    def _recv_exact(self, n: int) -> bytes:
        buf = b""
        while len(buf) < n:
            chunk = self.sock.recv(n - len(buf))
            if not chunk:
                raise MqttError("connection closed by broker")
            buf += chunk
        return buf

    def _read_packet(self) -> tuple[int, int, bytes]:
        head = self._recv_exact(1)[0]
        mult, length = 1, 0
        while True:
            b = self._recv_exact(1)[0]
            length += (b & 0x7F) * mult
            if not b & 0x80:
                break
            mult *= 128
        return head >> 4, head & 0x0F, self._recv_exact(length)

    # -------------------------------------------------------------- API
    def connect(self, will_topic: Optional[str] = None, will_payload: bytes = b"",
                will_retain: bool = True, timeout: float = 5.0) -> None:
        self.sock = socket.create_connection((self.host, self.port), timeout=timeout)
        flags = 0x02  # clean session
        payload = _str(self.client_id)
        if will_topic:
            flags |= 0x04 | (0x20 if will_retain else 0)
            payload += _str(will_topic) + struct.pack("!H", len(will_payload)) + will_payload
        body = _str("MQTT") + bytes([4, flags]) + struct.pack("!H", self.keepalive) + payload
        self._send(packet(CONNECT, 0, body))
        ptype, _, body = self._read_packet()
        if ptype != CONNACK or len(body) < 2 or body[1] != 0:
            raise MqttError(f"connection refused (CONNACK return code {body[1] if body else '?'})")
        self.sock.settimeout(None)
        self._running = True
        self._reader = threading.Thread(target=self._read_loop, daemon=True)
        self._reader.start()
        self.connected.set()

    def publish(self, topic: str, payload: bytes | str, retain: bool = False) -> None:
        if isinstance(payload, str):
            payload = payload.encode()
        self._send(packet(PUBLISH, 0x01 if retain else 0x00, _str(topic) + payload))

    def subscribe(self, topic: str) -> None:
        self._packet_id = (self._packet_id % 0xFFFF) + 1
        body = struct.pack("!H", self._packet_id) + _str(topic) + b"\x00"  # QoS 0
        self._send(packet(SUBSCRIBE, 0x02, body))

    def ping_if_due(self) -> None:
        if time.monotonic() - self._last_tx > self.keepalive / 2:
            self._send(packet(PINGREQ, 0, b""))

    def disconnect(self) -> None:
        self._running = False
        try:
            self._send(packet(DISCONNECT, 0, b""))
        except OSError:
            pass
        if self.sock:
            self.sock.close()

    # ----------------------------------------------------------- reader
    def _read_loop(self) -> None:
        while self._running:
            try:
                ptype, flags, body = self._read_packet()
            except (OSError, MqttError):
                self.connected.clear()
                return
            if ptype == PUBLISH and self.on_message:
                tlen = struct.unpack_from("!H", body)[0]
                topic = body[2 : 2 + tlen].decode()
                offset = 2 + tlen + (2 if (flags >> 1) & 0x03 else 0)  # skip packet id if QoS>0
                self.on_message(topic, body[offset:])
