from __future__ import annotations

import json
import unittest

from tools.mqtt_simulator import (
    SimulatedDevice, parse_command, power_payload, status_payload,
)


class SimulatorTests(unittest.TestCase):
    def test_status_payload_matches_firmware(self) -> None:
        self.assertEqual(
            json.loads(status_payload("PWR-SIM0001", True)),
            {"device_id": "PWR-SIM0001", "online": True},
        )
        self.assertEqual(
            json.loads(status_payload("PWR-SIM0001", False)),
            {"device_id": "PWR-SIM0001", "online": False},
        )

    def test_power_payload_has_exact_fields_and_limit_state(self) -> None:
        value = json.loads(power_payload("PWR-SIM0001", 1100.0, 0.0, 1000.0))
        self.assertEqual(
            set(value), {"device_id", "power_w", "sample_time", "limit_status"}
        )
        self.assertEqual(value["limit_status"], "high")
        self.assertTrue(value["sample_time"].endswith("Z"))

        self.assertEqual(
            json.loads(power_payload("PWR-SIM0001", -1.0, 0.0, 1000.0))["limit_status"],
            "low",
        )
        self.assertEqual(
            json.loads(power_payload("PWR-SIM0001", 500.0, 0.0, 1000.0))["limit_status"],
            "normal",
        )

    def test_thirty_devices_have_unique_ids_clients_and_topics(self) -> None:
        devices = [SimulatedDevice(i, "localhost", 1883, "", "", 30)
                   for i in range(1, 31)]
        self.assertEqual(len({d.device_id for d in devices}), 30)
        self.assertEqual(len({d.client._client_id for d in devices}), 30)
        self.assertEqual(len({d.telemetry_topic for d in devices}), 30)
        self.assertEqual(devices[0].telemetry_topic,
                         "power/v1/PWR-SIM0001/telemetry")

    def test_terminal_commands(self) -> None:
        self.assertEqual(parse_command("kill 1\n", 30), ("kill", 1))
        self.assertEqual(parse_command("keil 30\n", 30), ("kill", 30))
        self.assertEqual(parse_command("KILL 7\n", 30), ("kill", 7))
        self.assertEqual(parse_command("quit\n", 30), ("quit", None))
        self.assertEqual(parse_command("kill 31\n", 30), ("none", None))
        self.assertEqual(parse_command("kill abc\n", 30), ("none", None))


if __name__ == "__main__":
    unittest.main()
