"""Pure functions shared with the C side: keys, DTC names, images, CRCs, MQTT."""

import unittest

from osprey_tester import catalog, image
from osprey_tester.mqtt import encode_remaining_length
from osprey_tester.telematics import EngineStatusMonitor, crc8_j1850, parse_dtc
from osprey_tester.uds import compute_key
from osprey_tester.vbus import describe


class SharedVectors(unittest.TestCase):
    def test_security_key_matches_c(self):
        # identical vector in tests/unit/test_crypto.c
        key = compute_key(b"osprey-demo-extended-L01", bytes(range(8)))
        self.assertEqual(key.hex(), "4d85c814aa27f2dc")

    def test_crc8_j1850_check_value(self):
        self.assertEqual(crc8_j1850(b"123456789"), 0x4B)


class DtcNotation(unittest.TestCase):
    def test_sae_letters(self):
        self.assertEqual(catalog.dtc_to_str(0x021700), "P0217-00")
        self.assertEqual(catalog.dtc_to_str(0x403500), "C0035-00")
        self.assertEqual(catalog.dtc_to_str(0x900000), "B1000-00")
        self.assertEqual(catalog.dtc_to_str(0xC10000), "U0100-00")

    def test_round_trip(self):
        for code in (0x021700, 0x056200, 0x403500, 0xC10087):
            self.assertEqual(parse_dtc(catalog.dtc_to_str(code)), code)

    def test_status_summary(self):
        self.assertEqual(catalog.short_status(0xAF), "failing now, confirmed, lamp ON")
        self.assertEqual(catalog.short_status(0x27), "failing now, pending")
        self.assertEqual(catalog.short_status(0x50), "no fault")


class Images(unittest.TestCase):
    def test_build_and_parse(self):
        img = image.build("1.2.3", b"\x01\x02\x03" * 100, timestamp=1767225600)
        info = image.parse(img)
        self.assertEqual((info.version, info.payload_size), ("1.2.3", 300))

    def test_corruption_is_detected(self):
        img = bytearray(image.build("1.2.3", bytes(64)))
        img[40] ^= 0xFF
        with self.assertRaisesRegex(ValueError, "payload CRC"):
            image.parse(bytes(img))
        img = bytearray(image.build("1.2.3", bytes(64)))
        img[20] ^= 0xFF
        with self.assertRaisesRegex(ValueError, "header CRC"):
            image.parse(bytes(img))


class Mqtt(unittest.TestCase):
    def test_remaining_length_varint(self):
        # examples from the MQTT 3.1.1 specification, table 2.4
        self.assertEqual(encode_remaining_length(0), b"\x00")
        self.assertEqual(encode_remaining_length(127), b"\x7f")
        self.assertEqual(encode_remaining_length(128), b"\x80\x01")
        self.assertEqual(encode_remaining_length(16383), b"\xff\x7f")
        self.assertEqual(encode_remaining_length(2097152), b"\x80\x80\x80\x01")


class EndToEndProtection(unittest.TestCase):
    def frame(self, counter, corrupt=False):
        body = bytes([0x03, 0x10, 0x00, 130, 141, 0x01, counter])
        crc = crc8_j1850(body) ^ (0xFF if corrupt else 0)
        return body + bytes([crc])

    def test_monitor_checks_crc_and_counter(self):
        m = EngineStatusMonitor()
        m.on_frame(0x0C9, self.frame(0))
        m.on_frame(0x0C9, self.frame(1))
        m.on_frame(0x0C9, self.frame(3))          # frame 2 lost
        m.on_frame(0x0C9, self.frame(4, True))    # corrupted
        self.assertEqual((m.received, m.crc_errors, m.counter_jumps), (4, 1, 1))
        self.assertEqual(m.last["rpm"], 784)
        self.assertEqual(m.last["coolant_c"], 90)
        self.assertTrue(m.last["mil"])


class Trace(unittest.TestCase):
    def test_describe(self):
        self.assertIn("ReadDataByIdentifier", describe(0x7E0, bytes.fromhex("0322F190CCCCCCCC")))
        self.assertIn("NRC 0x33", describe(0x7E8, bytes.fromhex("037F2E33CCCCCCCC")))
        self.assertEqual(describe(0x7E8, bytes.fromhex("3008000000000000")), "FC CTS BS=8 STmin=0")


if __name__ == "__main__":
    unittest.main()
