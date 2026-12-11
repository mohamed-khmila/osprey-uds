"""Application images in the format the ECU bootloader verifies.

Layout (see ``ecu/image.h``)::

    0   "OSPY"            magic
    4   u16 = 1           header format version
    6   u16 = 0           flags
    8   u32               payload size
    12  u32               CRC-32 of the payload
    16  char[8]           software version, NUL padded
    24  u32               build timestamp (Unix seconds)
    28  u32               CRC-32 of bytes 0..27
    32  payload

Command line::

    python -m osprey_tester.image build --version 1.1.0 --size 24576 -o app.bin
    python -m osprey_tester.image info app.bin
"""

from __future__ import annotations

import argparse
import random
import struct
import sys
import time
import zlib
from dataclasses import dataclass

HEADER = struct.Struct("<4sHHII8sI")  # 28 bytes, then the header CRC
HEADER_SIZE = 32


@dataclass
class ImageInfo:
    version: str
    payload_size: int
    payload_crc: int
    timestamp: int


def build(version: str, payload: bytes, timestamp: int | None = None) -> bytes:
    if len(version.encode()) > 8:
        raise ValueError("version string is limited to 8 characters")
    ts = int(time.time()) if timestamp is None else timestamp
    head = HEADER.pack(b"OSPY", 1, 0, len(payload), zlib.crc32(payload),
                       version.encode().ljust(8, b"\x00"), ts)
    return head + struct.pack("<I", zlib.crc32(head)) + payload


def parse(image: bytes) -> ImageInfo:
    if len(image) < HEADER_SIZE or image[:4] != b"OSPY":
        raise ValueError("not an Osprey image (bad magic)")
    if zlib.crc32(image[:28]) != struct.unpack_from("<I", image, 28)[0]:
        raise ValueError("header CRC mismatch")
    _, _, _, size, crc, ver, ts = HEADER.unpack_from(image)
    payload = image[HEADER_SIZE : HEADER_SIZE + size]
    if len(payload) != size or zlib.crc32(payload) != crc:
        raise ValueError("payload CRC mismatch")
    return ImageInfo(ver.rstrip(b"\x00").decode(), size, crc, ts)


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(prog="osprey_tester.image", description=__doc__.split("\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    b = sub.add_parser("build", help="create an image with a pseudo-random payload")
    b.add_argument("--version", required=True)
    b.add_argument("--size", type=int, default=24576, help="total image size in bytes")
    b.add_argument("--payload", help="use this file as the payload instead")
    b.add_argument("-o", "--output", required=True)
    i = sub.add_parser("info", help="verify an image and print its header")
    i.add_argument("file")
    args = ap.parse_args(argv)

    if args.cmd == "build":
        if args.payload:
            payload = open(args.payload, "rb").read()
        else:
            rng = random.Random(args.version)  # reproducible per version
            payload = bytes(rng.getrandbits(8) for _ in range(args.size - HEADER_SIZE))
        img = build(args.version, payload)
        with open(args.output, "wb") as f:
            f.write(img)
        print(f"wrote {args.output}: version {args.version}, {len(img)} bytes, "
              f"payload CRC-32 0x{zlib.crc32(payload):08X}")
    else:
        info = parse(open(args.file, "rb").read())
        print(f"version {info.version}, payload {info.payload_size} bytes, "
              f"CRC-32 0x{info.payload_crc:08X}, built {time.ctime(info.timestamp)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
