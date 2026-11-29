from __future__ import annotations

import tempfile
import time
import unittest
from pathlib import Path

import numpy as np

from powertest.history_lod import (
    OVERVIEW_POINTS, REDETAIL_FRAC, WINDOW_BUDGET_MAX, WINDOW_BUDGET_MIN,
    HistoryLodEngine, HistorySource, budget_for_width, plan_display, query_range,
)
from powertest.models import PowerSample
from powertest.persistence.history_reader import HistoryDatabaseReader
from powertest.persistence.recorder import SqliteSampleRecorder

from tests.qt_app import app as _app


def _make_source(total_rows: int = 100_000,
                 full: tuple[float, float] = (0.0, 100_000.0)) -> HistorySource:
    x = np.linspace(full[0], full[1], OVERVIEW_POINTS)
    y = np.zeros(OVERVIEW_POINTS)
    return HistorySource(
        db_path=Path("unused.db"),
        source_device_id="D",
        full_start=full[0],
        full_end=full[1],
        total_rows=total_rows,
        overview_x=x,
        overview_y=y,
    )


class PureFunctionTests(unittest.TestCase):
    def test_budget_clamps(self) -> None:
        self.assertEqual(budget_for_width(100), WINDOW_BUDGET_MIN)
        self.assertEqual(budget_for_width(100000), WINDOW_BUDGET_MAX)
        self.assertEqual(budget_for_width(1000), 3000)

    def test_query_range_margin_and_clamp(self) -> None:
        q0, q1 = query_range(0.0, 100.0, 20.0, 40.0, 0.25)
        self.assertAlmostEqual(q0, 15.0)
        self.assertAlmostEqual(q1, 45.0)
        q0, q1 = query_range(0.0, 100.0, -50.0, 300.0, 0.25)
        self.assertEqual((q0, q1), (0.0, 100.0))

    def test_overview_when_full_span(self) -> None:
        plan = plan_display(_make_source(), 0.0, 100_000.0, 4096)
        self.assertFalse(plan.needs_query)
        self.assertEqual(plan.key, ("overview",))

    def test_overview_when_rows_below_cap(self) -> None:
        # 真实行数 ≤ 概览上限：概览本身就是全分辨率，永远不需要回查。
        plan = plan_display(_make_source(total_rows=OVERVIEW_POINTS - 1),
                            100.0, 200.0, 4096)
        self.assertFalse(plan.needs_query)
        self.assertEqual(plan.key, ("overview",))

    def test_zoom_into_subrange_requests_query(self) -> None:
        plan = plan_display(_make_source(), 10_000.0, 20_000.0, 4096)
        self.assertTrue(plan.needs_query)
        self.assertEqual(plan.key, ("overview",))
        self.assertAlmostEqual(plan.query_start, 7_500.0)
        self.assertAlmostEqual(plan.query_end, 22_500.0)

    def test_reuse_covering_dense_window(self) -> None:
        source = _make_source()
        source.window_x = np.linspace(9_000.0, 21_000.0, 4096)
        source.window_y = np.zeros(4096)
        source.window_start = 9_000.0
        source.window_end = 21_000.0
        source.window_budget = 4096
        source.window_generation = 7
        plan = plan_display(source, 10_000.0, 20_000.0, 4096)
        self.assertFalse(plan.needs_query)
        self.assertEqual(plan.key, ("window", 7))

    def test_zoom_finer_than_window_requeries(self) -> None:
        source = _make_source()
        source.window_x = np.linspace(9_000.0, 21_000.0, 4096)
        source.window_y = np.zeros(4096)
        source.window_start = 9_000.0
        source.window_end = 21_000.0
        source.window_budget = 4096
        source.window_generation = 7
        # 跨度 2000 < 窗口跨度/3，且窗口已被降采样（点数 == budget）→ 重查。
        self.assertLess(2000.0, REDETAIL_FRAC * 12_000.0)
        plan = plan_display(source, 14_000.0, 16_000.0, 4096)
        self.assertTrue(plan.needs_query)
        self.assertEqual(plan.key, ("window", 7))

    def test_decimated_window_below_budget_still_requeries(self) -> None:
        # 回归：峰值包络输出点数可能略少于预算（1802 < 2048），不能用
        # “点数 < 预算”推断窗口是全分辨率，否则放大到其内部区间会一直复用粗糙包络。
        source = _make_source()
        source.window_x = np.linspace(9_000.0, 21_000.0, 1802)
        source.window_y = np.zeros(1802)
        source.window_start = 9_000.0
        source.window_end = 21_000.0
        source.window_budget = 2048
        source.window_generation = 7
        source.window_full = False
        plan = plan_display(source, 14_000.0, 16_000.0, 2048)
        self.assertTrue(plan.needs_query)
        self.assertEqual(plan.key, ("window", 7))

    def test_full_resolution_window_reused_on_deeper_zoom(self) -> None:
        # 真正的全分辨率窗口（源库行数 ≤ 预算）放大后无需再查：不会拿到更多点。
        source = _make_source(total_rows=3_000)
        source.window_x = np.linspace(9_000.0, 21_000.0, 3_000)
        source.window_y = np.zeros(3_000)
        source.window_start = 9_000.0
        source.window_end = 21_000.0
        source.window_budget = 4096
        source.window_generation = 7
        source.window_full = True
        plan = plan_display(source, 14_000.0, 16_000.0, 4096)
        self.assertFalse(plan.needs_query)


class EngineTests(unittest.TestCase):
    def test_sync_query_replaces_overview_with_window(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "h.db"
            recorder = SqliteSampleRecorder(path)
            recorder.start()
            for i in range(6000):
                recorder.enqueue(
                    PowerSample("D", float(i % 100), None, float(i), "normal"),
                    recv_time=float(i),
                )
            recorder.flush()
            recorder.close()

            overview = HistoryDatabaseReader(path).read_samples(
                ["D"], 0.0, 5999.0, max_points=OVERVIEW_POINTS
            )["D"]
            self.assertGreater(overview.total_rows, OVERVIEW_POINTS)

            internal_id = "history::D"
            engine = HistoryLodEngine(synchronous=True)
            engine.add_source(internal_id, HistorySource(
                db_path=path,
                source_device_id="D",
                full_start=overview.first_time,
                full_end=overview.last_time,
                total_rows=overview.total_rows,
                overview_x=overview.x,
                overview_y=overview.y,
            ))
            try:
                plan = engine.resolve(internal_id, 1000.0, 1500.0, 4096)
                self.assertIsNotNone(plan)
                self.assertFalse(plan.needs_query)
                self.assertEqual(plan.key[0], "window")
                self.assertGreater(len(plan.x), 0)
                # 概览数组保持不变，不会被窗口覆盖。
                ox, _ = engine.overview(internal_id)
                self.assertIs(ox, overview.x)
            finally:
                engine.shutdown()

    def test_async_worker_returns_window(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "p.db"
            recorder = SqliteSampleRecorder(path)
            recorder.start()
            for device_id in ("A", "B"):
                for i in range(3000):
                    recorder.enqueue(
                        PowerSample(device_id, float(i % 50), None, float(i), "normal"),
                        recv_time=float(i),
                    )
            recorder.flush()
            recorder.close()

            overviews = HistoryDatabaseReader(path).read_samples(
                ["A", "B"], 0.0, 2999.0, max_points=OVERVIEW_POINTS
            )
            engine = HistoryLodEngine()  # 非同步：走真实 QThread 异步回查
            for device_id in ("A", "B"):
                overview = overviews[device_id]
                engine.add_source(f"history::{device_id}", HistorySource(
                    db_path=path,
                    source_device_id=device_id,
                    full_start=overview.first_time,
                    full_end=overview.last_time,
                    total_rows=overview.total_rows,
                    overview_x=overview.x,
                    overview_y=overview.y,
                ))
            events: dict[str, tuple] = {}
            engine.updated.connect(
                lambda internal_id, x, y, key: events.__setitem__(internal_id, key)
            )
            for device_id in ("A", "B"):
                engine.resolve(f"history::{device_id}", 1000.0, 1100.0, 4096)

            deadline = time.time() + 5.0
            while time.time() < deadline and len(events) < 2:
                _app.processEvents()
                time.sleep(0.005)
            engine.shutdown()

            self.assertEqual(set(events), {"history::A", "history::B"})
            for key in events.values():
                self.assertEqual(key[0], "window")

    def test_sync_engine_refines_decimated_window(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "r.db"
            recorder = SqliteSampleRecorder(path)
            recorder.start()
            for i in range(6000):
                recorder.enqueue(
                    PowerSample("D", float(i % 100), None, float(i), "normal"),
                    recv_time=float(i),
                )
            recorder.flush()
            recorder.close()

            overview = HistoryDatabaseReader(path).read_samples(
                ["D"], 0.0, 5999.0, max_points=OVERVIEW_POINTS
            )["D"]
            internal_id = "history::D"
            engine = HistoryLodEngine(synchronous=True)
            engine.add_source(internal_id, HistorySource(
                db_path=path,
                source_device_id="D",
                full_start=overview.first_time,
                full_end=overview.last_time,
                total_rows=overview.total_rows,
                overview_x=overview.x,
                overview_y=overview.y,
            ))
            try:
                first = engine.resolve(internal_id, 1000.0, 4500.0, 2048)
                self.assertIsNotNone(first)
                source = engine._sources[internal_id]
                # 窗口覆盖 5251 行 > 预算 2048 → 已降采样（输出点数 1752 < 预算）。
                self.assertFalse(source.window_full)
                generation = source.window_generation

                second = engine.resolve(internal_id, 1100.0, 1200.0, 2048)
                self.assertIsNotNone(second)
                # 放大到窗口内部细区间必须重查，不能复用粗糙包络。
                self.assertGreater(source.window_generation, generation)
                self.assertTrue(source.window_full)
            finally:
                engine.shutdown()

    def test_remove_and_clear_drop_sources(self) -> None:
        engine = HistoryLodEngine(synchronous=True)
        engine.add_source("history::A", _make_source())
        engine.add_source("history::B", _make_source())
        # 全区间视图只走概览，不会触碰（这里并不存在的）数据库文件。
        self.assertIsNotNone(engine.resolve("history::A", 0.0, 100_000.0, 4096))
        engine.remove("history::A")
        self.assertIsNone(engine.resolve("history::A", 0.0, 100_000.0, 4096))
        self.assertIsNone(engine.overview("history::A"))
        engine.clear()
        self.assertIsNone(engine.resolve("history::B", 0.0, 100_000.0, 4096))


if __name__ == "__main__":
    unittest.main()