from __future__ import annotations

import json
import unittest
from datetime import datetime, timezone

from powertest.protocol import PayloadError, parse_status, parse_telemetry, route_message


class ProtocolTests(unittest.TestCase):
    def test_telemetry(self) -> None:
        payload = json.dumps({
            "device_id": "PWR-001",
            "power_w": 523.42,
            "sample_time": "2026-11-25T08:30:12.123Z",
            "limit_status": "high",
        })
        sample = parse_telemetry("power/v1/PWR-001/telemetry", payload)
        self.assertEqual(sample.device_id, "PWR-001")
        self.assertAlmostEqual(sample.power_w, 523.42)
        self.assertEqual(sample.limit_status, "high")
        expected = datetime(2026, 11, 25, 8, 30, 12, 123000, tzinfo=timezone.utc)
        self.assertEqual(sample.timestamp, expected.timestamp())

    def test_telemetry_without_time_uses_receipt_time(self) -> None:
        sample = parse_telemetry(
            "power/v1/PWR-001/telemetry",
            '{"device_id":"PWR-001","power_w":1.2,"sample_time":null}',
        )
        self.assertIsNone(sample.sample_time)
        self.assertGreater(sample.timestamp, 1_000_000_000)

    def test_mismatched_id_is_rejected(self) -> None:
        with self.assertRaises(PayloadError):
            parse_telemetry(
                "power/v1/PWR-001/telemetry",
                '{"device_id":"PWR-002","power_w":1.2}',
            )

    def test_status(self) -> None:
        status = parse_status(
            "power/v1/PWR-001/status",
            '{"device_id":"PWR-001","online":false}',
        )
        self.assertEqual(status.device_id, "PWR-001")
        self.assertFalse(status.online)

    def test_custom_topic_routes_by_payload(self) -> None:
        sample = route_message(
            "custom/power", '{"device_id":"PWR-003","power_w":42}'
        )
        self.assertEqual(sample.device_id, "PWR-003")


if __name__ == "__main__":
    unittest.main()
