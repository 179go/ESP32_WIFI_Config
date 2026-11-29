from __future__ import annotations

import tempfile
import unittest
from pathlib import Path

import numpy as np

from powertest.config_store import ConfigStore
from powertest.controller import AppController
from powertest.history_lod import HistoryLodEngine, HistorySource
from powertest.models import PowerSample

from tests.qt_app import app as _app


class HistoryCoalescingTests(unittest.TestCase):
    def _controller(self) -> AppController:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        controller = AppController(
            config_store=ConfigStore(Path(directory.name) / "config.json"),
            recorder=None,
        )
        self.addCleanup(controller.shutdown)
        # 换成同步引擎，避免测试里真的起线程/查库。
        controller.history_lod = HistoryLodEngine(synchronous=True)
        return controller

    @staticmethod
    def _add_history(controller: AppController, device_id: str = "A") -> str:
        internal_id = f"history::{device_id}"
        x = np.linspace(0.0, 100.0, 4)
        y = np.arange(4, dtype=float)
        last = PowerSample(device_id, float(y[-1]), None, float(x[-1]), "normal")
        controller.device_store.import_history_device(device_id, None, x, y, last)
        controller.history_lod.add_source(internal_id, HistorySource(
            db_path=Path("unused.db"),
            source_device_id=device_id,
            full_start=0.0,
            full_end=100.0,
            total_rows=4,
            overview_x=x,
            overview_y=y,
            last_view=(0.0, 100.0, 4096),
        ))
        # 让首次刷新一定判定为“有变化”。
        controller._history_key[internal_id] = ("stale",)
        return internal_id

    def test_batch_results_emit_one_refresh(self) -> None:
        controller = self._controller()
        emitted: list[list[str]] = []
        controller.history_display_changed.connect(lambda ids: emitted.append(list(ids)))
        internal_ids = [
            self._add_history(controller, f"D{index:02d}") for index in range(30)
        ]

        # 三十台设备的异步结果几乎同时到达，只应触发一次整图刷新（O(N) 而非 O(N²)）。
        for internal_id in internal_ids:
            controller._on_history_updated(internal_id, None, None, None)
        controller._flush_history_updates()

        self.assertEqual(len(emitted), 1)
        self.assertEqual(set(emitted[0]), set(internal_ids))
        for internal_id in internal_ids:
            self.assertGreater(len(controller.device_store.get(internal_id).points), 0)

    def test_restore_disables_late_window_updates(self) -> None:
        controller = self._controller()
        emitted: list[list[str]] = []
        controller.history_display_changed.connect(lambda ids: emitted.append(list(ids)))
        internal_id = self._add_history(controller, "A")

        controller.restore_history_overviews()
        self.assertEqual(controller._history_key[internal_id], ("overview",))
        emitted.clear()

        # 进入运行态后迟到的窗口结果必须被丢弃，不能覆盖概览。
        controller._on_history_updated(internal_id, None, None, None)
        controller._flush_history_updates()
        self.assertEqual(emitted, [])
        self.assertEqual(controller._history_key[internal_id], ("overview",))


if __name__ == "__main__":
    unittest.main()