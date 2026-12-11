"""Reprogramming an ECU over UDS, the way an OEM flash specification
describes it (compare the HIS/Vector "Flash Bootloader" sequence).

    pre-programming     10 03            extended session
                        85 82            stop recording DTCs (suppress reply)
                        28 83 01         stop normal CAN traffic (suppress reply)
    programming         10 02            programming session
                        27 11 / 27 12    unlock with the programming key
                        2E F1 5B         write the fingerprint (who, when)
                        31 01 FF 00      erase   -> 7F 31 78 ... 71 01 FF 00 00
                        34 / 36 ... / 37 download the image block by block
                        31 01 FF 01      check programming dependencies (CRC)
    post-programming    11 01            hard reset: boot the new software
"""

from __future__ import annotations

import datetime
import time
from typing import Callable, Optional

from .image import parse
from .uds import UdsClient

FLASH_BASE = 0x00010000
FLASH_SIZE = 0x00010000


def _bcd(n: int) -> int:
    return ((n // 10) << 4) | (n % 10)


def fingerprint(tester_id: str = "OSPTST", today: Optional[datetime.date] = None) -> bytes:
    d = today or datetime.date.today()
    return bytes([_bcd(d.year % 100), _bcd(d.month), _bcd(d.day)]) + \
        tester_id.encode()[:6].ljust(6, b" ")


class FlashError(Exception):
    pass


def program(client: UdsClient, image: bytes,
            step: Callable[[str], None] = print,
            progress: Optional[Callable[[int, int], None]] = None,
            tester_id: str = "OSPTST") -> str:
    """Flash ``image`` and return the software version reported after reset."""
    info = parse(image)  # refuse to send a corrupt file in the first place
    if len(image) > FLASH_SIZE:
        raise FlashError("image larger than the application region")

    step("1/9 extended session, DTC setting off, normal communication off")
    client.diagnostic_session_control(0x03)
    client.control_dtc_setting(False, suppress=True)
    client.communication_control(0x03, 0x01, suppress=True)

    step("2/9 programming session")
    client.diagnostic_session_control(0x02)

    step("3/9 security access, level 0x11")
    client.security_access(0x11)

    step("4/9 write fingerprint (DID 0xF15B)")
    client.write_data_by_identifier(0xF15B, fingerprint(tester_id))

    step("5/9 erase application region (ECU answers 'response pending' while it works)")
    status = client.routine_control(0x01, 0xFF00)
    if status[:1] != b"\x00":
        raise FlashError(f"erase failed, status {status.hex()}")

    step(f"6/9 download {len(image)} bytes of software {info.version}")
    block = client.request_download(FLASH_BASE, len(image)) - 2  # minus SID and counter
    counter, offset = 1, 0
    while offset < len(image):
        chunk = image[offset : offset + block]
        client.transfer_data(counter, chunk)
        offset += len(chunk)
        counter = (counter + 1) & 0xFF
        if progress:
            progress(offset, len(image))
    client.request_transfer_exit()

    step("7/9 check programming dependencies (bootloader verifies the CRCs)")
    status = client.routine_control(0x01, 0xFF01)
    if status[:1] != b"\x00":
        raise FlashError(f"ECU rejected the image, status {status.hex()}")

    step("8/9 hard reset")
    client.ecu_reset(0x01)

    step("9/9 read back software version")
    time.sleep(0.05)
    version = client.read_data_by_identifier(0xF195)[0xF195].decode().strip()
    if version != info.version:
        raise FlashError(f"ECU reports {version}, expected {info.version}")
    return version
