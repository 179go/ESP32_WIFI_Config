from __future__ import annotations

import tempfile
import unittest
from pathlib import Path

from powertest.config_store import ConfigStore, normalize_topics, validate_topic_filter
from powertest.models import BrokerConfig


class ConfigStoreTests(unittest.TestCase):
    def test_topic_validation(self) -> None:
        self.assertEqual(validate_topic_filter("power/v1/+/telemetry"),
                         "power/v1/+/telemetry")
        with self.assertRaises(ValueError):
            validate_topic_filter("power/#/telemetry")
        with self.assertRaises(ValueError):
            validate_topic_filter("power/v+/telemetry")
        self.assertEqual(
            normalize_topics(["a/+", "a/+", "b/#"]), ["a/+", "b/#"]
        )

    def test_round_trip(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            store = ConfigStore(Path(directory) / "config.json")
            broker = BrokerConfig(host="localhost", port=1883, client_id="test-client")
            store.save(broker, ["power/v1/+/telemetry"])
            loaded, topics = store.load()
            self.assertEqual(loaded.host, "localhost")
            self.assertEqual(loaded.client_id, "test-client")
            self.assertEqual(topics, ["power/v1/+/telemetry"])


if __name__ == "__main__":
    unittest.main()
