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


if __name__ == "__main__":
    unittest.main()
