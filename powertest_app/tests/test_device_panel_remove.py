from __future__ import annotations

import unittest

from PySide6.QtCore import Qt

from powertest.models import DeviceState
from powertest.ui.device_panel import DevicePanel

from tests.qt_app import app as _app


class DevicePanelRemoveTests(unittest.TestCase):
    def _build(self, ids: list[str]) -> tuple[DevicePanel, tuple[DeviceState, ...]]:
        panel = DevicePanel()
        states = tuple(
            DeviceState(device_id=device_id, color_index=index)
            for index, device_id in enumerate(ids)
        )
        panel.refresh(states)
        return panel, states

    @staticmethod
    def _ids(panel: DevicePanel) -> list[str]:
        return [
            panel.table.item(row, 0).data(Qt.ItemDataRole.UserRole)
            for row in range(panel.table.rowCount())
        ]

    def test_remove_multiple_non_contiguous_rows(self) -> None:
        # 回归：连续 removeRow 会让后续行号前移，旧行号会误删其他设备，
        # 被删设备仍有行残留。删除 B/D/E/G 后应只剩 A/C/F/H。
        panel, states = self._build(["A", "B", "C", "D", "E", "F", "G", "H"])
        remaining = tuple(
            state for state in states
            if state.device_id not in {"B", "D", "E", "G"}
        )
        panel.refresh(remaining)
        self.assertEqual(self._ids(panel), ["A", "C", "F", "H"])
        panel.deleteLater()

    def test_remove_all_rows(self) -> None:
        panel, _states = self._build(["A", "B", "C"])
        panel.refresh(())
        self.assertEqual(panel.table.rowCount(), 0)
        panel.deleteLater()


if __name__ == "__main__":
    unittest.main()