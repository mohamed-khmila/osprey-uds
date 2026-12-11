"""Shared fixtures: an in-memory CAN bus and a real ECU process."""

from __future__ import annotations

import os
import queue
import subprocess
import tempfile
import time
import unittest
from typing import Optional

from osprey_tester.bus import Bus, Frame
from osprey_tester.isotp import IsoTpConnection
from osprey_tester.uds import UdsClient
from osprey_tester.vbus import VirtualBus

ECU_BINARY = os.environ.get(
    "OSPREY_ECU", os.path.join(os.path.dirname(__file__), "..", "..", "build", "osprey-ecu"))


class LoopbackBus(Bus):
    """Two of these, linked, behave like a two-node CAN bus."""

    def __init__(self) -> None:
        self.inbox: "queue.Queue[Frame]" = queue.Queue()
        self.peer: Optional["LoopbackBus"] = None
        self.sent: list[Frame] = []

    @staticmethod
    def pair() -> tuple["LoopbackBus", "LoopbackBus"]:
        a, b = LoopbackBus(), LoopbackBus()
        a.peer, b.peer = b, a
        return a, b

    def send(self, can_id: int, data: bytes) -> None:
        self.sent.append((can_id, bytes(data)))
        self.peer.inbox.put((can_id, bytes(data)))

    def recv(self, timeout: float) -> Optional[Frame]:
        try:
            return self.inbox.get(timeout=max(timeout, 0.0001))
        except queue.Empty:
            return None

    def close(self) -> None:
        pass


class EcuTestCase(unittest.TestCase):
    """Starts a virtual bus hub and a fresh ECU process for each test class."""

    @classmethod
    def setUpClass(cls) -> None:
        if not os.path.exists(ECU_BINARY):
            raise unittest.SkipTest(f"ECU binary not built ({ECU_BINARY}); run make first")
        cls.hub = VirtualBus(port=0).start()
        cls.bus_spec = f"udp:127.0.0.1:{cls.hub.port}"
        cls.tmp = tempfile.TemporaryDirectory()
        cls.state = os.path.join(cls.tmp.name, "ecu.nvm")
        cls.ecu = subprocess.Popen(
            [ECU_BINARY, "--bus", cls.bus_spec, "--state", cls.state, "--factory-reset"],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        time.sleep(0.3)

    @classmethod
    def tearDownClass(cls) -> None:
        cls.ecu.terminate()
        try:
            cls.ecu.wait(timeout=3)
        except subprocess.TimeoutExpired:
            cls.ecu.kill()
        cls.hub.stop()
        cls.tmp.cleanup()

    def setUp(self) -> None:
        from osprey_tester.bus import open_bus

        self.bus = open_bus(self.bus_spec)
        self.client = UdsClient(IsoTpConnection(self.bus))
        # every test starts from the default session
        self.client.diagnostic_session_control(0x01)

    def tearDown(self) -> None:
        self.bus.close()
