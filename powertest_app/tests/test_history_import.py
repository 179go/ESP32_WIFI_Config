from __future__ import annotations

import tempfile
import unittest
from pathlib import Path

from powertest.device_store import DeviceStore
from powertest.models import DeviceStatus, PowerSample
from powertest.persistence.history_reader import HistoryDatabaseReader
from powertest.persistence.recorder import SqliteSampleRecorder


class HistoryImportTests(unittest.TestCase):
    def test_read_devices_alias_time_filter_and_separate_live_history(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "history.db"
            recorder = SqliteSampleRecorder(path)
            recorder.start()
            recorder.set_alias("PWR-001", "一号机")
            for timestamp, power in ((100.0, 10.0), (200.0, 20.0), (300.0, 30.0)):
                recorder.enqueue(
                    PowerSample("PWR-001", power, None, timestamp, "normal"),
                    recv_time=timestamp,
                )
            recorder.flush()
            recorder.close()

            reader = HistoryDatabaseReader(path)
            devices = reader.read_devices()
            self.assertEqual(len(devices), 1)
            self.assertEqual(devices[0].alias, "一号机")
            self.assertEqual(devices[0].sample_count, 3)

            samples = reader.read_samples(["PWR-001"], 150.0, 300.0)["PWR-001"]
            self.assertEqual([sample.power_w for sample in samples], [20.0, 30.0])
            self.assertEqual(samples[0].timestamp, 200.0)

            store = DeviceStore()
            store.apply_status(DeviceStatus("PWR-001", True))
            store.add_devices(["PWR-001"])
            store.apply_sample(PowerSample("PWR-001", 40.0, None, 400.0, "normal"))
            history = store.import_history_device("PWR-001", "一号机", samples)
            self.assertEqual(len(store.devices), 2)
            self.assertTrue(history.is_history)
            self.assertEqual(history.display_name, "历史｜PWR-001-一号机")
            self.assertIsNone(history.online)
            self.assertEqual(len(history.points), 2)
            self.assertEqual(len(store.get("PWR-001").points), 1)
            self.assertNotEqual(history.device_id, "PWR-001")


if __name__ == "__main__":
    unittest.main()
