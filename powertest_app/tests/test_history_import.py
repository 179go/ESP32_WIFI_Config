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
            self.assertEqual(list(samples.y), [20.0, 30.0])
            self.assertEqual(list(samples.x), [200.0, 300.0])
            self.assertFalse(samples.decimated)
            self.assertEqual(samples.total_rows, 2)
            self.assertEqual(samples.last.power_w, 30.0)
            self.assertEqual(samples.first_time, 200.0)
            self.assertEqual(samples.last_time, 300.0)

            store = DeviceStore()
            store.apply_status(DeviceStatus("PWR-001", True))
            store.add_devices(["PWR-001"])
            store.apply_sample(PowerSample("PWR-001", 40.0, None, 400.0, "normal"))
            history = store.import_history_device(
                "PWR-001", "一号机", samples.x, samples.y, samples.last
            )
            self.assertEqual(len(store.devices), 2)
            self.assertTrue(history.is_history)
            self.assertEqual(history.display_name, "历史｜PWR-001-一号机")
            self.assertIsNone(history.online)
            self.assertEqual(len(history.points), 2)
            self.assertEqual(len(store.get("PWR-001").points), 1)
            self.assertNotEqual(history.device_id, "PWR-001")

    def test_decimation_caps_points_and_keeps_peaks(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "big.db"
            recorder = SqliteSampleRecorder(path)
            recorder.start()
            powers = [float(i) for i in range(100)]
            powers[37] = 1000.0   # 全局最大值，必须被包络保留
            powers[62] = -1000.0  # 全局最小值，必须被包络保留
            for i, power in enumerate(powers):
                recorder.enqueue(
                    PowerSample("D", power, None, 1000.0 + i, "normal"),
                    recv_time=1000.0 + i,
                )
            recorder.flush()
            recorder.close()

            samples = HistoryDatabaseReader(path).read_samples(
                ["D"], 0.0, 9999.0, max_points=10
            )["D"]
            self.assertTrue(samples.decimated)
            self.assertEqual(samples.total_rows, 100)
            self.assertEqual(samples.first_time, 1000.0)
            self.assertEqual(samples.last_time, 1099.0)
            # 输出点数被压到上限附近，而不是 100。
            self.assertLessEqual(len(samples.x), 10)
            self.assertEqual(len(samples.x), len(samples.y))
            # 峰谷不因降采样丢失。
            self.assertIn(1000.0, list(samples.y))
            self.assertIn(-1000.0, list(samples.y))
            # 时间戳非降，满足曲线与 searchsorted 的前提。
            self.assertTrue(all(a <= b for a, b in zip(samples.x, samples.x[1:])))


if __name__ == "__main__":
    unittest.main()
