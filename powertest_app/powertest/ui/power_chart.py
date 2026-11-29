"""功率曲线显示、实时追加与独立视口控制。

- 运行时始终跟随最新数据，保持的是用户缩放后的 xSpan，而不是旧 xMin/xMax。
- 用户缩放与数据追加分开处理，不重建 ViewBox；Y 用户缩放范围不被重置。
- 暂停后可自由查看历史；运行时新数据会将右端移动到最新采样。
- X/Y 使用真实数据坐标，刻度由 pyqtgraph 按当前视窗动态生成。
- 底部时间轴在日粒度刻度显示月-日（跨年补年份），轴标签始终显示可见日期范围，
  避免导入历史数据后无法判断曲线属于哪一天。
"""

from __future__ import annotations

import math
from datetime import datetime

import numpy as np
import pyqtgraph as pg
from PySide6.QtCore import Qt, QTimer, Signal
from PySide6.QtGui import QCursor
from PySide6.QtWidgets import QGroupBox, QToolTip, QVBoxLayout

from ..history_lod import budget_for_width
from ..models import DeviceState
from ..theme import BORDER, SURFACE, TEXT_MUTED, TEXT_PRIMARY, device_color


class _HistoryDateAxis(pg.DateAxisItem):
    """日期轴：日粒度刻度显示月-日，跨年时显示完整年月日。

    pyqtgraph 默认的日刻度格式是 '%d'（月-日缩放级别）和 '%a %d'（日内级别），
    而小时/分钟/秒级别只输出 %H:%M[:%S]。因此单日视窗里完全没有月/日/年，
    导入历史数据后分辨不出是哪一天。这里只改写日粒度刻度；更细刻度的日期由
    底部轴标签（format_time_span 输出的可见日期范围）兜底。
    """

    _DAY_FORMATS = ("%d", "%a %d")

    def tickStrings(self, values, scale, spacing):
        strings = super().tickStrings(values, scale, spacing)
        tick_spec = next(
            (spec for spec in self.zoomLevel.tickSpecs if spec.spacing == spacing),
            None,
        )
        if tick_spec is None or tick_spec.format not in self._DAY_FORMATS:
            return strings
        try:
            dates = [datetime.fromtimestamp(value) for value in values]
        except (OverflowError, OSError, ValueError):
            return strings
        cross_year = len({date.year for date in dates}) > 1
        fmt = "%Y-%m-%d" if cross_year else "%m-%d"
        return [date.strftime(fmt) for date in dates]


def format_time_span(x0: float, x1: float) -> str:
    """把可见时间范围格式化为底部轴标签文字，始终包含年月日。"""
    if not (math.isfinite(x0) and math.isfinite(x1)) or x1 <= x0:
        return "时间"
    start = datetime.fromtimestamp(x0)
    end = datetime.fromtimestamp(x1)
    if start.date() == end.date():
        return f"时间 · {start:%Y-%m-%d}"
    if start.year == end.year:
        return f"时间 · {start:%Y-%m-%d} ~ {end:%m-%d}"
    return f"时间 · {start:%Y-%m-%d} ~ {end:%Y-%m-%d}"


class PowerChart(QGroupBox):
    """实时多设备曲线、独立 X/Y 操作、最新点跟随和数据点吸附。"""

    # 暂停态下用户缩放/平移后（防抖结束）请求历史窗口回查：
    # [(internal_id, x0, x1, budget_points)]
    history_view_changed = Signal(object)

    def __init__(self) -> None:
        super().__init__("功率曲线 (W)")
        self._curves: dict[str, pg.PlotDataItem] = {}
        self._devices: tuple[DeviceState, ...] = ()
        self._selected: str | None = None
        self._time_window = 0.0     # 0=显示全部数据；用户缩放 X 后保存缩放跨度
        self._running = False
        self._broker_connected = False
        self._y_user_zoomed = False
        self._last_range: tuple[tuple[float, float], tuple[float, float]] | None = None
        self._rendered_revisions: dict[str, int] = {}
        self._time_label_text = "时间"

        # ---------------- 绘图区 ----------------
        axis = _HistoryDateAxis(orientation="bottom")
        self.chart = pg.PlotWidget(axisItems={"bottom": axis}, background=SURFACE)
        self.chart.setMinimumSize(520, 360)
        self.chart.showGrid(x=False, y=True, alpha=0.28)
        self.chart.setLabel("left", "功率", units="W", color=TEXT_PRIMARY)
        self.chart.setLabel("bottom", "时间", color=TEXT_PRIMARY)

        view = self.chart.getPlotItem().getViewBox()
        # PanMode 左键拖拽平移，滚轮缩放；setMouseEnabled 决定各轴是否参与。
        view.setMouseMode(pg.ViewBox.PanMode)
        view.setMouseEnabled(x=True, y=True)
        view.enableAutoRange(axis="x", enable=False)
        view.enableAutoRange(axis="y", enable=False)
        view.sigRangeChangedManually.connect(self._on_user_zoom)
        for name in ("left", "bottom"):
            axis_item = self.chart.getPlotItem().getAxis(name)
            axis_item.setPen(pg.mkPen(BORDER))
            axis_item.setTextPen(pg.mkPen(TEXT_MUTED))
            # 禁止自动 k/M 等倍率前缀，Y 标签始终直接对应实际瓦特值。
            if name == "left":
                axis_item.enableAutoSIPrefix(False)

        self._crosshair = pg.InfiniteLine(
            angle=90, movable=False, pen=pg.mkPen(BORDER, width=1)
        )
        self.chart.addItem(self._crosshair, ignoreBounds=True)
        self._crosshair.hide()
        self._hover_marker = pg.ScatterPlotItem(size=12, pxMode=True)
        self.chart.addItem(self._hover_marker, ignoreBounds=True)
        self._hover_marker.hide()
        self._mouse_proxy = pg.SignalProxy(
            self.chart.scene().sigMouseMoved, rateLimit=40, slot=self._mouse_moved
        )

        # 历史 LOD 回查防抖：缩放结束后才发一次请求，避免拖拽过程中反复查库。
        self._view_debounce = QTimer(self)
        self._view_debounce.setSingleShot(True)
        self._view_debounce.setInterval(180)
        self._view_debounce.timeout.connect(self._emit_history_view)

        layout = QVBoxLayout(self)
        layout.addWidget(self.chart, 1)
        self._remember_range()

    @property
    def running(self) -> bool:
        return self._running

    def set_running(self, running: bool) -> None:
        """运行时实时追加；暂停只冻结显示，后台仍累计采样版本。"""
        if self._running == running:
            return
        self._running = running
        if running:
            self.update_devices(self._devices)

    def set_broker_connected(self, connected: bool) -> None:
        """仅保存状态，连接变化本身不重建用户视窗。"""
        self._broker_connected = connected

    def set_selected(self, device_id: str | None) -> None:
        self._selected = device_id
        self.refresh(self._devices, fit_y=False)

    def reset_device(self, device_id: str) -> None:
        """把某设备曲线立即清空（隐藏=清内存时调用），不等待下一批数据。

        清空内存缓冲后其 sample_revision 已被 device_store 递增，这里显式喂空数组，
        避免旧曲线残留在图上直到该设备下次上报。
        """
        curve = self._curves.get(device_id)
        if curve is None:
            return
        curve.setData(x=np.empty(0), y=np.empty(0))
        self._rendered_revisions[device_id] = -1

    def show_all_data(self) -> None:
        """历史导入后显式展开到全部数据，即使当前处于暂停状态也能立即显示。"""
        self._time_window = 0.0
        self._y_user_zoomed = False
        self.refresh(self._devices, fit_y=False, render_samples=True)
        self._follow_latest_position(force=True)
        self._fit_y_to_visible_data()

    def clear(self) -> None:
        for curve in self._curves.values():
            self.chart.removeItem(curve)
        self._curves.clear()
        self._rendered_revisions.clear()
        self._devices = ()
        self._selected = None
        self._time_window = 0.0
        self._y_user_zoomed = False
        self._update_time_label("时间")

    def shutdown(self) -> None:
        self._view_debounce.stop()
        self._hide_hover()

    def apply_history_data(self, devices: tuple[DeviceState, ...], ids) -> None:
        """只重绘指定历史设备，刷新其他曲线元信息，绝不移动视口。

        不走 update_devices：那会让暂停中的实时曲线重新渲染/跟随。此处按 id
        定向 setData，随后仅在用户未手动缩放 Y 时重新适配可见 Y 范围。
        """
        self.refresh(devices, fit_y=False, render_samples=False)
        wanted = set(ids)
        for state in devices:
            if state.device_id not in wanted:
                continue
            curve = self._curves.get(state.device_id)
            if curve is None:
                continue
            x_values, y_values = state.points.arrays()
            curve.setData(x=x_values, y=y_values)
            self._rendered_revisions[state.device_id] = state.sample_revision
        if not self._y_user_zoomed:
            self._fit_y_to_visible_data()

    def _emit_history_view(self) -> None:
        """防抖到期：把当前 X 视窗与像素预算发给控制器做历史回查。"""
        if self._running:
            return
        x_range = self.chart.getPlotItem().getViewBox().viewRange()[0]
        x0, x1 = float(x_range[0]), float(x_range[1])
        if not (math.isfinite(x0) and math.isfinite(x1)) or x1 <= x0:
            return
        budget = budget_for_width(self.chart.getPlotItem().getViewBox().width())
        requests = [
            (state.device_id, x0, x1, budget)
            for state in self._devices
            if state.is_history and state.visible
        ]
        if requests:
            self.history_view_changed.emit(requests)

    def update_devices(self, devices: tuple[DeviceState, ...]) -> None:
        """MQTT 数据入口：运行中立即追加新增样本，不等待周期定时器。"""
        self._devices = devices
        self._remove_stale_devices()
        if self._running:
            self.refresh(devices, fit_y=True, render_samples=True)

    def _remove_stale_devices(self) -> None:
        current_ids = {state.device_id for state in self._devices}
        for device_id in set(self._curves) - current_ids:
            self.chart.removeItem(self._curves.pop(device_id))
            self._rendered_revisions.pop(device_id, None)
        for device_id in set(self._rendered_revisions) - current_ids:
            self._rendered_revisions.pop(device_id, None)
        if self._selected not in current_ids:
            self._selected = None

    def refresh(
        self,
        devices: tuple[DeviceState, ...],
        fit_y: bool = True,
        render_samples: bool = False,
    ) -> None:
        """更新显示状态，render_samples=True 时仅追加版本变化的设备。

        本方法不调用 autoRange、不重建 ViewBox，也不主动修改用户 Y 范围。
        """
        self._devices = devices
        self._remove_stale_devices()

        for state in devices:
            if state.device_id not in self._curves:
                curve = pg.PlotDataItem(connect="finite", name=state.device_id)
                self._curves[state.device_id] = curve
                self.chart.addItem(curve)
                # 必须在 addItem 之后再开启降采样/裁剪：PlotItem.addItem 会用 plot 的
                # 菜单默认值调用 setDownsampling()/setClipToView()，把此前设好的项重置
                # 为关闭，导致缩放时降采样与视窗裁剪全部失效、整段数据全量绘制而卡顿。
                curve.setClipToView(True)   # 只绘制落在视窗内的点（放大/平移时大幅省点）
                curve.setDownsampling(auto=True, method="peak")  # 按像素宽度自动 peak 降采样
                # pyqtgraph 默认 autoDownsampleFactor=5，意为“每像素画约 5 个采样点”，
                # 只有当每像素点数超过约 10 才真正降采样；而满缓冲(7200点)/屏宽≈8.4 点/像素
                # 恰好低于该阈值，宽视野仍全量绘制。设为 1 表示“每像素 1 个采样点（peak 再取
                # 峰/谷两值）”，既保留 min/max 包络不失真，又在缩小时间轴时把到几十万点降到
                # 十几万点，滚动/缩放明显更顺。
                curve.opts["autoDownsampleFactor"] = 1.0
                # 关闭曲线抗锯齿：QPainter 抗锯齿光栅化的成本与线段覆盖的像素数
                # 成正比，Y 轴拉高时同样的点数会覆盖几十倍像素而明显卡顿（实测
                # 同数据同 X 视图仅拉高 Y：~300ms/帧 → 关闭后 ~6ms/帧）。峰值包络
                # 本身密集，关闭抗锯齿观感几乎无差别；坐标轴/文字不受影响。
                curve.opts["antialias"] = False
            curve = self._curves[state.device_id]

            selected = state.device_id == self._selected
            curve.setPen(pg.mkPen(
                device_color(state.color_index, state.custom_color),
                width=2.0 if selected else 1.25,
                style=Qt.PenStyle.SolidLine,
            ))
            curve.setZValue(10 if selected else 0)
            curve.setVisible(state.visible)

            revision_changed = (
                state.sample_revision != self._rendered_revisions.get(state.device_id, -1)
            )
            if render_samples and revision_changed:
                x_values, y_values = state.points.arrays()
                curve.setData(x=x_values, y=y_values)
                self._rendered_revisions[state.device_id] = state.sample_revision

        if render_samples:
            # 唯一的自动 X 滚动入口：始终复用用户最新缩放后的 xSpan。
            self._follow_latest_position()
        if fit_y:
            self._fit_y_to_visible_data()

    @staticmethod
    def _original_curve_data(curve: pg.PlotDataItem):
        """读取未经视窗裁剪和降采样的原始数据。

        新提交开启 clipToView/peak 后，getData() 返回的是当前显示数据；用户拖离
        最新区域时再用它计算 latest 会得到旧点。因此视窗跟随、Y 适配和鼠标吸附
        必须统一读取 getOriginalDataset()。
        """
        return curve.getOriginalDataset()

    def _latest_curve_timestamp(self) -> float | None:
        latest = None
        for state in self._devices:
            if not state.visible:
                continue
            curve = self._curves.get(state.device_id)
            if curve is None:
                continue
            x_data, _ = self._original_curve_data(curve)
            if x_data is not None and len(x_data) > 0:
                value = float(x_data[-1])
                latest = value if latest is None else max(latest, value)
        return latest

    def _earliest_curve_timestamp(self) -> float | None:
        """查找当前可见曲线的最早采样时间，用于默认“全部数据”视图。"""
        earliest = None
        for state in self._devices:
            if not state.visible:
                continue
            curve = self._curves.get(state.device_id)
            if curve is None:
                continue
            x_data, _ = self._original_curve_data(curve)
            if x_data is not None and len(x_data) > 0:
                value = float(x_data[0])
                earliest = value if earliest is None else min(earliest, value)
        return earliest

    def _follow_latest_position(self, force: bool = False) -> None:
        """保持当前 xSpan 平移 X 视窗右端，绝不修改 Y 范围。"""
        if not force and not self._running:
            return
        latest = self._latest_curve_timestamp()
        if latest is None:
            return

        if self._time_window <= 0:
            # 默认全部数据：X 左端使用最早真实样本，右端使用最新真实样本。
            earliest = self._earliest_curve_timestamp()
            if earliest is None:
                return
            left = earliest if earliest < latest else latest - 1.0
            self.chart.setXRange(left, latest, padding=0.02)
        else:
            # 用户缩放 X 后只保持缩放跨度，不固定原来的 xMin/xMax。
            span = self._time_window
            if not math.isfinite(span) or span <= 0:
                return
            self.chart.setXRange(latest - span, latest, padding=0)
        self._remember_range()
        self._update_time_label()

    def _fit_y_to_visible_data(self) -> None:
        """仅在用户未手动缩放 Y 时适配可见数据；用户缩放后绝不自动重置。"""
        if self._y_user_zoomed:
            return
        x_range = self.chart.getPlotItem().getViewBox().viewRange()[0]
        minimum = math.inf
        maximum = -math.inf
        for curve in self._curves.values():
            if not curve.isVisible():
                continue
            x_data, y_data = self._original_curve_data(curve)
            if x_data is None or y_data is None or len(x_data) == 0:
                continue
            # 用 searchsorted 定位可见子区间，避免对整段原始数据做布尔 mask
            # （历史导入后点数可达数万，全量 mask 是 O(N) 且拖拽时反复触发）。
            lo = int(np.searchsorted(x_data, x_range[0], side="left"))
            hi = int(np.searchsorted(x_data, x_range[1], side="right"))
            if hi <= lo:
                continue
            visible_y = y_data[lo:hi]
            minimum = min(minimum, float(np.min(visible_y)))
            maximum = max(maximum, float(np.max(visible_y)))

        if not math.isfinite(minimum) or not math.isfinite(maximum):
            return
        padding = (max(abs(minimum) * 0.05, 1.0) if minimum == maximum
                   else (maximum - minimum) * 0.10)
        self.chart.setYRange(minimum - padding, maximum + padding, padding=0)
        self._remember_range()

    def _remember_range(self) -> None:
        x_range, y_range = self.chart.getPlotItem().getViewBox().viewRange()
        self._last_range = (tuple(x_range), tuple(y_range))

    def _update_time_label(self, text: str | None = None) -> None:
        """底部轴标签始终显示可见日期范围；text 显式传入用于清空时复位。"""
        if text is None:
            x_range = self.chart.getPlotItem().getViewBox().viewRange()[0]
            text = format_time_span(float(x_range[0]), float(x_range[1]))
        if text != self._time_label_text:
            self._time_label_text = text
            self.chart.setLabel("bottom", text, color=TEXT_PRIMARY)

    def _on_user_zoom(self, *_args) -> None:
        """缩放事件只记录新 xSpan 和 Y 自定义状态，不固定旧的 X 视窗位置。"""
        x_range, y_range = self.chart.getPlotItem().getViewBox().viewRange()
        x_changed = True
        if self._last_range is not None:
            old_x, old_y = self._last_range
            x_changed = any(
                not math.isclose(a, b, rel_tol=1e-9, abs_tol=1e-9)
                for a, b in zip(x_range, old_x)
            )
            y_changed = any(
                not math.isclose(a, b, rel_tol=1e-9, abs_tol=1e-9)
                for a, b in zip(y_range, old_y)
            )
            if x_changed:
                span = x_range[1] - x_range[0]
                if math.isfinite(span) and span > 0:
                    self._time_window = span
            if y_changed:
                self._y_user_zoomed = True
        self._remember_range()
        self._update_time_label()
        # 仅 X 视窗变化才需要重新选层；运行态保持概览，避免与实时跟随冲突。
        if x_changed and not self._running:
            self._view_debounce.start()

    def _mouse_moved(self, event) -> None:
        """只吸附屏幕坐标附近的真实数据点，空白区域不显示信息。"""
        position = event[0]
        view = self.chart.getPlotItem().getViewBox()
        if not view.sceneBoundingRect().contains(position):
            self._hide_hover()
            return

        mouse = view.mapSceneToView(position)
        pixel_width, pixel_height = (abs(value) for value in view.viewPixelSize())
        if pixel_width == 0 or pixel_height == 0:
            self._hide_hover()
            return

        best_distance = math.inf
        best_point = None
        best_color = None
        for state in self._devices:
            if not state.visible:
                continue
            curve = self._curves.get(state.device_id)
            if curve is None:
                continue
            x_data, y_data = self._original_curve_data(curve)
            if x_data is None or len(x_data) == 0:
                continue
            index = int(np.searchsorted(x_data, mouse.x()))
            for candidate in {index, index - 1}:
                if candidate < 0 or candidate >= len(x_data):
                    continue
                dx = (float(x_data[candidate]) - mouse.x()) / pixel_width
                dy = (float(y_data[candidate]) - mouse.y()) / pixel_height
                distance = math.hypot(dx, dy)
                if distance < best_distance:
                    best_distance = distance
                    best_point = (state.display_name, float(x_data[candidate]),
                                  float(y_data[candidate]))
                    best_color = device_color(state.color_index, state.custom_color)

        if best_point is None or best_distance > 12:
            self._hide_hover()
            return

        device_id, timestamp, power = best_point
        self._crosshair.setPos(timestamp)
        self._crosshair.show()
        self._hover_marker.setData(x=[timestamp], y=[power])
        self._hover_marker.setBrush(pg.mkBrush(best_color))
        self._hover_marker.setPen(pg.mkPen(SURFACE, width=2))
        self._hover_marker.show()
        time_text = datetime.fromtimestamp(timestamp).strftime("%Y-%m-%d %H:%M:%S.%f")[:-3]
        QToolTip.showText(
            QCursor.pos(), f"{device_id}\n时间: {time_text}\n功率: {power:.2f} W",
            self.chart,
        )

    def _hide_hover(self) -> None:
        self._crosshair.hide()
        self._hover_marker.hide()
        QToolTip.hideText()

    def leaveEvent(self, event) -> None:  # noqa: N802 - Qt virtual method
        self._hide_hover()
        super().leaveEvent(event)
