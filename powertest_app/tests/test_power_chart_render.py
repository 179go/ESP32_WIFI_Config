from __future__ import annotations

import unittest
from datetime import datetime

import numpy as np
from pyqtgraph.graphicsItems.DateAxisItem import DAY_HOUR_ZOOM_LEVEL, DAY_SPACING

from powertest.models import DeviceState, SampleBuffer
from powertest.ui.power_chart import PowerChart, _HistoryDateAxis, format_time_span

from tests.qt_app import app as _app


class PowerChartRenderTests(unittest.TestCase):
    def test_curves_disable_antialiasing(self) -> None:
        # 回归：抗锯齿光栅化成本随线段覆盖像素（约等于 Y 视图内绘制高度）增长，
        # 曲线必须关闭抗锯齿，否则 Y 拉高时整图重绘会慢约 20 倍。
        chart = PowerChart()
        state = DeviceState(device_id="D", color_index=0)
        chart.refresh((state,))
        curve = chart._curves[state.device_id]
        self.assertFalse(curve.opts["antialias"])
        # refresh 内的 setPen 会把样式同步到实际绘制用的 PlotCurveItem。
        self.assertFalse(curve.curve.opts["antialias"])
        chart.shutdown()
        chart.deleteLater()


class DateAxisTests(unittest.TestCase):
    """回归：导入历史数据后，单日视窗必须能看出具体是哪一天。"""

    def test_day_tick_includes_month_and_day(self) -> None:
        # 默认 DateAxisItem 在日内缩放级别的日刻度只输出 '%a %d'（星期+日），
        # 完全没有月份；这里必须变成“月-日”。
        axis = _HistoryDateAxis(orientation="bottom")
        axis.zoomLevel = DAY_HOUR_ZOOM_LEVEL
        midnight = datetime(2026, 3, 5).timestamp()
        labels = axis.tickStrings([midnight], 1.0, DAY_SPACING)
        self.assertEqual(labels, ["03-05"])

    def test_day_tick_includes_year_when_crossing_years(self) -> None:
        axis = _HistoryDateAxis(orientation="bottom")
        axis.zoomLevel = DAY_HOUR_ZOOM_LEVEL
        values = [
            datetime(2025, 12, 31).timestamp(),
            datetime(2026, 1, 1).timestamp(),
        ]
        self.assertEqual(
            axis.tickStrings(values, 1.0, DAY_SPACING),
            ["2025-12-31", "2026-01-01"],
        )

    def test_hour_ticks_stay_compact(self) -> None:
        # 小时刻度仍用 %H:%M，不能叠加日期（否则刻度标签互相重叠）。
        axis = _HistoryDateAxis(orientation="bottom")
        axis.zoomLevel = DAY_HOUR_ZOOM_LEVEL
        timestamp = datetime(2026, 3, 5, 14, 0).timestamp()
        self.assertEqual(axis.tickStrings([timestamp], 1.0, 3600), ["14:00"])

    def test_format_time_span_contains_full_date(self) -> None:
        base = datetime(2026, 3, 5, 8, 0).timestamp()
        self.assertEqual(
            format_time_span(base, base + 6 * 3600), "时间 · 2026-03-05"
        )
        self.assertEqual(
            format_time_span(base, base + 2 * 86400),
            "时间 · 2026-03-05 ~ 03-07",
        )
        self.assertEqual(
            format_time_span(
                datetime(2025, 12, 31).timestamp(),
                datetime(2026, 1, 2).timestamp(),
            ),
            "时间 · 2025-12-31 ~ 2026-01-02",
        )
        self.assertEqual(format_time_span(1.0, 1.0), "时间")

    def test_bottom_label_shows_visible_date(self) -> None:
        chart = PowerChart()
        base = datetime(2026, 3, 5, 8, 0).timestamp()
        state = DeviceState(device_id="D", color_index=0)
        state.points = SampleBuffer.from_arrays(
            np.array([base, base + 6 * 3600]), np.array([1.0, 2.0])
        )
        chart.set_running(True)
        chart.update_devices((state,))
        bottom = chart.chart.getPlotItem().getAxis("bottom")
        self.assertIn("2026-03-05", bottom.labelText)
        # 用户缩放/平移后轴标签同步到新的可见日期（运行中以真实信号路径为准，
        # 这里直接调用槽函数模拟 sigRangeChangedManually）。
        chart.chart.setXRange(base - 86400, base - 86400 + 3600, padding=0)
        chart._on_user_zoom()
        self.assertIn("2026-03-04", bottom.labelText)
        chart.clear()
        self.assertEqual(bottom.labelText, "时间")
        chart.shutdown()
        chart.deleteLater()


if __name__ == "__main__":
    unittest.main()