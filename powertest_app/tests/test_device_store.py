from __future__ import annotations

import unittest

from powertest.device_store import DeviceStore
from powertest.models import DeviceStatus, PowerSample, SampleBuffer


class DeviceStoreTests(unittest.TestCase):
    def test_device_lifecycle_and_bounded_state(self) -> None:
        store = DeviceStore()
        state, created = store.apply_status(DeviceStatus("PWR-001", False))
        self.assertTrue(created)
        self.assertFalse(state.online)

        sample = PowerSample("PWR-001", 25.0, None, 1000.0, "normal")
        state, created = store.apply_sample(sample)
        self.assertFalse(created)
        self.assertTrue(state.online)
        self.assertEqual(state.points[-1], (1000.0, 25.0))
        self.assertEqual(state.sample_revision, 1)

        store.set_color("PWR-001", "#123456")
        self.assertEqual(state.custom_color, "#123456")

        store.set_visible("PWR-001", False)
        self.assertFalse(state.visible)
        store.clear()
        self.assertEqual(store.devices, ())

    def test_new_devices_receive_stable_color_indices(self) -> None:
        store = DeviceStore()
        first, _ = store.apply_status(DeviceStatus("PWR-001", True))
        second, _ = store.apply_status(DeviceStatus("PWR-002", True))
        self.assertEqual(first.color_index, 0)
        self.assertEqual(second.color_index, 1)

    def test_remove_device(self) -> None:
        store = DeviceStore()
        store.apply_status(DeviceStatus("PWR-001", True))
        self.assertTrue(store.remove("PWR-001"))
        self.assertIsNone(store.get("PWR-001"))
        self.assertFalse(store.remove("PWR-001"))

    def test_sample_buffer_stays_bounded_and_contiguous(self) -> None:
        buffer = SampleBuffer(capacity=100)
        for i in range(250):
            buffer.append(float(i), float(i) * 2.0)

        self.assertLessEqual(len(buffer), 100)
        x_values, y_values = buffer.arrays()
        self.assertEqual(len(x_values), len(buffer))
        self.assertEqual(len(y_values), len(buffer))
        self.assertEqual(buffer[-1], (249.0, 498.0))
        # 左移后仍连续且严格递增，确认没有空洞或错位。
        self.assertTrue((x_values[1:] > x_values[:-1]).all())

    def test_hidden_device_skips_memory_but_keeps_latest(self) -> None:
        # 隐藏=清内存曲线：新样本不再进缓冲，但仍更新最新值（供表格显示）。
        store = DeviceStore()
        store.apply_sample(PowerSample("PWR-001", 1.0, None, 100.0, "normal"))
        store.apply_sample(PowerSample("PWR-001", 2.0, None, 200.0, "normal"))
        state = store.get("PWR-001")
        self.assertEqual(len(state.points), 2)

        store.set_visible("PWR-001", False)
        self.assertEqual(len(state.points), 0)  # 隐藏即清空内存缓冲

        store.apply_sample(PowerSample("PWR-001", 3.0, None, 300.0, "normal"))
        self.assertEqual(len(state.points), 0)          # 隐藏期间不进内存
        self.assertEqual(state.latest.power_w, 3.0)     # 最新值仍更新

        store.set_visible("PWR-001", True)
        store.apply_sample(PowerSample("PWR-001", 4.0, None, 400.0, "normal"))
        self.assertEqual(len(state.points), 1)          # 重新显示后从最新开始累积

    def test_alias_display_name_and_cache(self) -> None:
        store = DeviceStore()
        store.apply_status(DeviceStatus("PWR-001", True))
        self.assertEqual(store.get("PWR-001").display_name, "PWR-001")

        self.assertTrue(store.set_alias("PWR-001", "一号机"))
        self.assertEqual(store.get("PWR-001").display_name, "PWR-001-一号机")

        # 删除后再出现，别名应从缓存自动恢复。
        store.remove("PWR-001")
        store.apply_status(DeviceStatus("PWR-001", True))
        self.assertEqual(store.get("PWR-001").display_name, "PWR-001-一号机")

    def test_seed_aliases_and_set_all_visible(self) -> None:
        store = DeviceStore()
        store.apply_status(DeviceStatus("A", True))
        store.apply_status(DeviceStatus("B", True))
        store.seed_aliases({"A": "甲", "B": "乙"})
        self.assertEqual(store.get("A").display_name, "A-甲")

        store.set_all_visible(False)
        self.assertFalse(store.get("A").visible)
        self.assertFalse(store.get("B").visible)


if __name__ == "__main__":
    unittest.main()
