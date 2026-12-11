"""A virtual CAN bus over UDP, with a candump-style trace.

SocketCAN's ``vcan`` needs root and a Linux kernel module; this hub needs
neither, so the demo runs on any laptop or CI runner. Every node (the C ECU,
the tester, the telematics gateway) sends a one-byte hello and then 16-byte
``struct can_frame`` datagrams; the hub forwards each frame to every other
node, which is the broadcast behaviour of a real CAN bus.

    python -m osprey_tester.vbus --trace          # hub + live decoded trace

Example trace (VIN read)::

      0.000  7E0  [8]  03 22 F1 90 CC CC CC CC   SF len 3   ReadDataByIdentifier
      0.001  7E8  [8]  10 14 62 F1 90 56 46 31   FF len 20  +ReadDataByIdentifier
      0.002  7E0  [8]  30 08 00 CC CC CC CC CC   FC CTS BS=8 STmin=0
      0.002  7E8  [8]  21 54 4E 32 30 32 36 53   CF 1
      0.002  7E8  [8]  22 50 52 30 30 30 34 32   CF 2
"""

from __future__ import annotations

import argparse
import socket
import sys
import threading
import time
from typing import Dict, Optional, Tuple

from .bus import CAN_FRAME_LEN, unpack_frame

DEFAULT_PORT = 29536
PEER_TIMEOUT_S = 10.0

SERVICE_NAMES = {
    0x10: "DiagnosticSessionControl", 0x11: "ECUReset", 0x14: "ClearDiagnosticInformation",
    0x19: "ReadDTCInformation", 0x22: "ReadDataByIdentifier", 0x27: "SecurityAccess",
    0x28: "CommunicationControl", 0x2E: "WriteDataByIdentifier", 0x31: "RoutineControl",
    0x34: "RequestDownload", 0x36: "TransferData", 0x37: "RequestTransferExit",
    0x3E: "TesterPresent", 0x85: "ControlDTCSetting",
}


def describe(can_id: int, data: bytes) -> str:
    """Annotate a diagnostic frame with its ISO-TP role and UDS service."""
    if not data or not (0x7DF <= can_id <= 0x7EF):
        return "EngineStatus" if can_id == 0x0C9 else ""
    pci = data[0] >> 4

    def svc(sid: int) -> str:
        if sid == 0x7F and len(data) > 3:
            return "NegativeResponse"
        if sid >= 0x50 and (sid - 0x40) in SERVICE_NAMES:
            return "+" + SERVICE_NAMES[sid - 0x40]
        return SERVICE_NAMES.get(sid, "")

    if pci == 0:
        n = data[0] & 0x0F
        text = f"SF len {n}"
        if n >= 1:
            text += f"   {svc(data[1])}"
            if data[1] == 0x7F and n >= 3:
                text += f" NRC 0x{data[3]:02X}"
        return text
    if pci == 1:
        n = ((data[0] & 0x0F) << 8) | data[1]
        return f"FF len {n}  {svc(data[2]) if len(data) > 2 else ''}"
    if pci == 2:
        return f"CF {data[0] & 0x0F}"
    if pci == 3:
        fs = ["CTS", "WAIT", "OVFLW"][data[0] & 0x0F] if (data[0] & 0x0F) < 3 else "?"
        return f"FC {fs} BS={data[1]} STmin={data[2]}" if len(data) >= 3 else "FC"
    return ""


class VirtualBus:
    """The hub. Usable from the command line or, in tests, as a thread."""

    def __init__(self, port: int = DEFAULT_PORT, host: str = "127.0.0.1",
                 trace: bool = False, trace_all: bool = False, out=sys.stdout):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind((host, port))
        self.sock.settimeout(0.2)
        self.port = self.sock.getsockname()[1]
        self.peers: Dict[Tuple[str, int], float] = {}
        self.trace = trace
        self.trace_all = trace_all
        self.out = out
        self.frames = 0
        self._t0: Optional[float] = None
        self._stop = threading.Event()
        self._thread: Optional[threading.Thread] = None

    def _trace(self, raw: bytes) -> None:
        can_id, data = unpack_frame(raw)
        if not self.trace_all and can_id == 0x0C9:
            return
        now = time.monotonic()
        if self._t0 is None:
            self._t0 = now
        hexs = " ".join(f"{b:02X}" for b in data).ljust(23)
        self.out.write(f"  {now - self._t0:8.3f}  {can_id:03X}  [{len(data)}]  {hexs}   "
                       f"{describe(can_id, data)}\n")
        self.out.flush()

    def serve_forever(self) -> None:
        while not self._stop.is_set():
            try:
                raw, addr = self.sock.recvfrom(64)
            except socket.timeout:
                continue
            except OSError:
                break
            now = time.monotonic()
            self.peers[addr] = now
            if len(raw) != CAN_FRAME_LEN:
                continue  # hello / keepalive
            self.frames += 1
            if self.trace:
                self._trace(raw)
            for peer, seen in list(self.peers.items()):
                if now - seen > PEER_TIMEOUT_S:
                    del self.peers[peer]
                elif peer != addr:
                    try:
                        self.sock.sendto(raw, peer)
                    except OSError:
                        pass

    def start(self) -> "VirtualBus":
        self._thread = threading.Thread(target=self.serve_forever, daemon=True)
        self._thread.start()
        return self

    def stop(self) -> None:
        self._stop.set()
        if self._thread:
            self._thread.join(timeout=2)
        self.sock.close()


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(prog="osprey_tester.vbus", description="UDP virtual CAN bus hub")
    ap.add_argument("--port", type=int, default=DEFAULT_PORT)
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--trace", action="store_true", help="print diagnostic frames")
    ap.add_argument("--all", action="store_true", help="also print the periodic 0x0C9 frame")
    args = ap.parse_args(argv)
    hub = VirtualBus(args.port, args.host, trace=args.trace or args.all, trace_all=args.all)
    print(f"[vbus] virtual CAN bus on udp:{args.host}:{hub.port}", flush=True)
    try:
        hub.serve_forever()
    except KeyboardInterrupt:
        pass
    print(f"[vbus] {hub.frames} frames forwarded")
    return 0


if __name__ == "__main__":
    sys.exit(main())
