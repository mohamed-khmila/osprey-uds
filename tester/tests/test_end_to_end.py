"""The Python tester against the real C ECU, over the UDP virtual bus."""

import time

from osprey_tester import catalog, image
from osprey_tester.flash import program
from osprey_tester.uds import NegativeResponse, compute_key

from .helpers import EcuTestCase


class Identification(EcuTestCase):
    def test_factory_identification(self):
        data = self.client.read_data_by_identifier(0xF190, 0xF195, 0xF186)
        self.assertEqual(data[0xF190], b"VF1TN2026SPR00042")
        self.assertEqual(data[0xF195].strip(), b"1.0.0")
        self.assertEqual(data[0xF186], b"\x01")

    def test_functional_discovery(self):
        self.assertEqual(self.client.discover(), [0x7E8])

    def test_session_timing_parameters(self):
        timing = self.client.diagnostic_session_control(0x03)
        self.assertEqual((timing.p2_ms, timing.p2_star_ms), (50, 5000))

    def test_live_data_is_plausible(self):
        data = self.client.read_data_by_identifier(*catalog.LIVE_DATA)
        self.assertTrue(600 <= catalog.decode_did(0xF40C, data[0xF40C]) <= 1000)
        self.assertTrue(13.0 <= catalog.decode_did(0xF442, data[0xF442]) <= 15.0)


class Security(EcuTestCase):
    def test_security_needs_non_default_session(self):
        with self.assertRaises(NegativeResponse) as ctx:
            self.client.security_access(0x01)
        self.assertEqual(ctx.exception.nrc, 0x7F)

    def test_vin_write_protected_then_allowed(self):
        self.client.diagnostic_session_control(0x03)
        with self.assertRaises(NegativeResponse) as ctx:
            self.client.write_data_by_identifier(0xF190, b"WVWZZZ1KZAW000001")
        self.assertEqual(ctx.exception.nrc, 0x33)
        self.assertTrue(self.client.security_access(0x01))
        self.assertFalse(self.client.security_access(0x01))   # zero seed: already open
        self.client.write_data_by_identifier(0xF190, b"WVWZZZ1KZAW000001")
        self.assertEqual(self.client.read_data_by_identifier(0xF190)[0xF190], b"WVWZZZ1KZAW000001")

    def test_wrong_secret_locks_out(self):
        self.client.diagnostic_session_control(0x03)
        nrcs = []
        for _ in range(3):
            try:
                self.client.security_access(0x01, secret=b"guess")
            except NegativeResponse as exc:
                nrcs.append(exc.nrc)
        self.assertEqual(nrcs, [0x35, 0x35, 0x36])
        with self.assertRaises(NegativeResponse) as ctx:
            self.client.request(bytes([0x27, 0x01]))
        self.assertEqual(ctx.exception.nrc, 0x37)

    def test_key_algorithm_is_hmac(self):
        self.client.diagnostic_session_control(0x03)
        seed = self.client.request(bytes([0x27, 0x01]))[2:]
        key = compute_key(b"osprey-demo-extended-L01", seed)
        self.assertEqual(self.client.request(bytes([0x27, 0x02]) + key), b"\x67\x02")


class TroubleCodes(EcuTestCase):
    def test_overheat_dtc_lifecycle(self):
        self.client.diagnostic_session_control(0x03)
        self.client.write_data_by_identifier(0xFD00, bytes([catalog.FAULTS["overheat"]]))
        deadline = time.monotonic() + 20
        dtcs = []
        while time.monotonic() < deadline and not dtcs:
            time.sleep(0.5)
            dtcs = self.client.read_dtcs(0x08)
        self.assertEqual(dtcs, [(0x021700, 0xAF)])

        snap = self.client.read_snapshot(0x021700)
        self.assertGreaterEqual(catalog.decode_did(0xF405, snap[0xF405]), 110)
        self.assertEqual(self.client.read_extended_data(0x021700)["occurrences"], 1)

        self.client.write_data_by_identifier(0xFD00, b"\x00")
        self.client.clear_dtc()
        self.assertEqual(self.client.read_dtcs(0x08), [])


class Programming(EcuTestCase):
    def test_reflash_to_new_version(self):
        img = image.build("1.1.0", bytes(range(256)) * 80)
        steps = []
        version = program(self.client, img, step=steps.append)
        self.assertEqual(version, "1.1.0")
        self.assertEqual(len(steps), 9)
        fp = self.client.read_data_by_identifier(0xF15B)[0xF15B]
        self.assertEqual(fp[3:], b"OSPTST")

    def test_programming_session_refused_while_driving(self):
        self.client.diagnostic_session_control(0x03)
        self.client.write_data_by_identifier(0xFD00, bytes([catalog.FAULTS["driving"]]))
        time.sleep(0.3)
        with self.assertRaises(NegativeResponse) as ctx:
            self.client.diagnostic_session_control(0x02)
        self.assertEqual(ctx.exception.nrc, 0x22)
        self.client.write_data_by_identifier(0xFD00, b"\x00")
