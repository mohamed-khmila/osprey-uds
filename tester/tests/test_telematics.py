"""Telematics gateway against a real MQTT broker (skipped if mosquitto is absent)."""

import json
import shutil
import socket
import subprocess
import time
import unittest

from osprey_tester.mqtt import MqttClient
from osprey_tester.telematics import EngineStatusMonitor, TelematicsGateway

from .helpers import EcuTestCase


def free_port() -> int:
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


@unittest.skipUnless(shutil.which("mosquitto"), "mosquitto broker not installed")
class Telematics(EcuTestCase):
    @classmethod
    def setUpClass(cls):
        super().setUpClass()
        cls.mqtt_port = free_port()
        # Only -p: a config file outside /etc is blocked by AppArmor on Ubuntu runners.
        cls.broker = subprocess.Popen(["mosquitto", "-p", str(cls.mqtt_port)],
                                      stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for _ in range(50):
            try:
                socket.create_connection(("127.0.0.1", cls.mqtt_port), timeout=0.1).close()
                break
            except OSError:
                time.sleep(0.1)

    @classmethod
    def tearDownClass(cls):
        cls.broker.terminate()
        cls.broker.wait(timeout=3)
        super().tearDownClass()

    def test_telemetry_and_remote_commands(self):
        received = []
        backoffice = MqttClient("127.0.0.1", self.mqtt_port, "backoffice",
                                on_message=lambda t, p: received.append((t, json.loads(p)
                                                                         if p.startswith(b"{") or p.startswith(b"[")
                                                                         else p.decode())))
        backoffice.connect()
        backoffice.subscribe("osprey/vehicles/#")

        monitor = EngineStatusMonitor()
        self.client.conn.on_foreign_frame = monitor.on_frame
        tcu = TelematicsGateway(self.client, MqttClient("127.0.0.1", self.mqtt_port, "tcu"), monitor)
        tcu.start()
        prefix = "osprey/vehicles/VF1TN2026SPR00042"
        time.sleep(0.3)
        backoffice.publish(prefix + "/cmd", json.dumps({"id": "7", "cmd": "read_did", "did": "F195"}))
        backoffice.publish(prefix + "/cmd", json.dumps({"id": "8", "cmd": "reboot"}))
        tcu.run(interval=0.5, cycles=2)
        time.sleep(0.3)

        topics = {t for t, _ in received}
        self.assertIn(prefix + "/status", topics)
        telemetry = [p for t, p in received if t == prefix + "/telemetry"]
        self.assertTrue(telemetry)
        self.assertEqual(telemetry[-1]["software"], "1.0.0")
        self.assertIsNotNone(telemetry[-1]["engine"])
        self.assertEqual(telemetry[-1]["e2e"]["crc_errors"], 0)
        responses = {p["id"]: p for t, p in received if t == prefix + "/cmd/response"}
        self.assertEqual(responses["7"]["result"], "1.0.0")
        self.assertFalse(responses["8"]["ok"])
        tcu.mqtt.disconnect()
        backoffice.disconnect()
