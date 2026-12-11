"""ISO-TP tester implementation, checked against itself over a loopback bus."""

import threading
import unittest

from osprey_tester.isotp import IsoTpConnection, IsoTpError, stmin_to_seconds

from .helpers import LoopbackBus


class IsoTpTest(unittest.TestCase):
    def setUp(self):
        self.a_bus, self.b_bus = LoopbackBus.pair()
        self.a = IsoTpConnection(self.a_bus, 0x7E0, 0x7E8, timeout=0.5)
        self.b = IsoTpConnection(self.b_bus, 0x7E8, 0x7E0, block_size=4, timeout=0.5)

    def roundtrip(self, payload: bytes) -> bytes:
        result = {}
        t = threading.Thread(target=lambda: result.setdefault("rx", self.b.recv(1.0)))
        t.start()
        self.a.send(payload)
        t.join()
        return result["rx"]

    def test_single_frame_layout(self):
        self.assertEqual(self.roundtrip(b"\x22\xF1\x90"), b"\x22\xF1\x90")
        self.assertEqual(self.a_bus.sent[0], (0x7E0, bytes.fromhex("0322F190CCCCCCCC")))

    def test_multi_frame_with_block_size(self):
        payload = bytes(range(256)) * 4  # 1024 bytes
        self.assertEqual(self.roundtrip(payload), payload)
        flow_controls = [f for f in self.b_bus.sent if f[1][0] >> 4 == 3]
        # 1024 bytes = FF + 146 CFs; BS 4 means an FC every 4 CFs
        self.assertEqual(len(flow_controls), 1 + (146 - 1) // 4)

    def test_sequence_numbers_wrap(self):
        payload = bytes(200)
        self.roundtrip(payload)
        sns = [f[1][0] for f in self.a_bus.sent if f[1][0] >> 4 == 2]
        self.assertEqual(sns[14:17], [0x2F, 0x20, 0x21])

    def test_timeout_without_flow_control(self):
        lonely = IsoTpConnection(LoopbackBus.pair()[0], timeout=0.05)
        with self.assertRaises(IsoTpError):
            lonely.send(bytes(20))

    def test_foreign_frames_are_dispatched(self):
        seen = []
        self.a.on_foreign_frame = lambda i, d: seen.append(i)
        self.b_bus.send(0x0C9, bytes(8))
        self.b_bus.send(0x7E8, bytes([0x02, 0x7E, 0x00]))
        self.assertEqual(self.a.recv(0.5), b"\x7E\x00")
        self.assertEqual(seen, [0x0C9])

    def test_stmin_decoding(self):
        self.assertEqual(stmin_to_seconds(0x0A), 0.010)
        self.assertAlmostEqual(stmin_to_seconds(0xF5), 0.0005)
        self.assertEqual(stmin_to_seconds(0xFF), 0.127)


if __name__ == "__main__":
    unittest.main()
