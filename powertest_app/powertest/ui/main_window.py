"""主窗口：组合工具栏、设备面板和功率曲线，并转发用户操作。

本文件负责界面装配和轻量显示状态，不解析 MQTT、不管理 paho 客户端。
"""

from __future__ import annotations

from PySide6.QtCore import QTimer
from PySide6.QtWidgets import (
    QColorDialog, QDialog, QHBoxLayout, QLabel, QMainWindow, QMessageBox,
    QPushButton, QSplitter, QVBoxLayout, QWidget,
)

from ..controller import AppController
from ..theme import OFFLINE, ONLINE, device_color
from .broker_dialog import BrokerDialog
from .device_panel import DevicePanel
from .power_chart import PowerChart
from .subscription_dialog import SubscriptionDialog


class MainWindow(QMainWindow):
    """主窗口及其与 AppController 的 Qt 信号连接。"""

    def __init__(self, controller: AppController) -> None:
        super().__init__()
        self.controller = controller
        # 数据刷新由 MQTT 消息驱动；150ms 仅用于合并同一批多设备消息。
        self._dirty = False
        self.setWindowTitle("PowerTest 多板卡功率监控")
        self.resize(1380, 820)

        # ---------------- 顶部操作区：只收集用户意图 ----------------
        self.connect_button = QPushButton("连接 Broker")
        self.connect_button.setProperty("primary", True)
        self.disconnect_button = QPushButton("断开")
        self.disconnect_button.setEnabled(False)
        self.subscription_button = QPushButton("订阅管理")
        self.clear_button = QPushButton("清除设备数据")
        self.run_button = QPushButton("开始")
        self.run_button.setToolTip("开始或暂停曲线显示；暂停时后台仍继续接收数据")

        self.connection_label = QLabel("○ 未连接")
        self.connection_label.setStyleSheet(
            f"color: {OFFLINE}; font-weight: 600;"
        )

        toolbar = QHBoxLayout()
        toolbar.addWidget(self.connect_button)
        toolbar.addWidget(self.disconnect_button)
        toolbar.addWidget(self.subscription_button)
        toolbar.addWidget(self.clear_button)
        toolbar.addWidget(self.run_button)
        toolbar.addStretch(1)
        toolbar.addSpacing(12)
        toolbar.addWidget(self.connection_label)

        # ---------------- 中央内容区：左侧设备/图例，右侧曲线 ----------------
        self.device_panel = DevicePanel()
        self.chart = PowerChart()
        splitter = QSplitter()
        splitter.addWidget(self.device_panel)
        splitter.addWidget(self.chart)
        splitter.setSizes([610, 770])

        central = QWidget()
        layout = QVBoxLayout(central)
        layout.setContentsMargins(10, 10, 10, 10)
        layout.addLayout(toolbar)
        layout.addWidget(splitter, 1)
        self.setCentralWidget(central)
        self.statusBar().showMessage("默认订阅: power/v1/+/status 和 power/v1/+/telemetry")

        # ---------------- 用户操作 → 对话框/控制器 ----------------
        self.connect_button.clicked.connect(self._show_broker_dialog)
        self.disconnect_button.clicked.connect(self.controller.disconnect_broker)
        self.subscription_button.clicked.connect(self._show_subscriptions)
        self.clear_button.clicked.connect(self._clear_devices)
        self.run_button.clicked.connect(self._toggle_curve_running)
        self.device_panel.visibility_changed.connect(self._change_visibility)
        self.device_panel.device_selected.connect(self._change_selected_device)
        self.device_panel.device_delete_requested.connect(self._delete_device)
        self.device_panel.device_color_requested.connect(self._change_device_color)

        # ---------------- 控制器通知 → 界面状态 ----------------
        self.controller.connection_changed.connect(self._connection_changed)
        self.controller.devices_changed.connect(self._mark_dirty)
        self.controller.log_message.connect(self._show_log)

        # 单次定时器只在有消息时启动，没有新数据就完全不做表格/曲线数据刷新。
        self.refresh_timer = QTimer(self)
        self.refresh_timer.setSingleShot(True)
        self.refresh_timer.setInterval(150)
        self.refresh_timer.timeout.connect(self._refresh_views)

    def _show_broker_dialog(self) -> None:
        """编辑连接参数；只有用户确认后才交给控制器保存并连接。"""
        dialog = BrokerDialog(self.controller.broker_config, self)
        if dialog.exec() == QDialog.DialogCode.Accepted:
            self.controller.connect_broker(dialog.config())

    def _show_subscriptions(self) -> None:
        """编辑主题列表，确认后由控制器执行订阅差量更新和持久化。"""
        dialog = SubscriptionDialog(self.controller.topics, self)
        if dialog.exec() == QDialog.DialogCode.Accepted:
            self.controller.update_topics(dialog.topics())

    def _clear_devices(self) -> None:
        """清除本地显示数据，不影响设备继续上报，也不修改 Broker。"""
        answer = QMessageBox.question(self, "清除数据", "确定清除全部设备、曲线和状态吗？")
        if answer == QMessageBox.StandardButton.Yes:
            self.controller.clear_devices()
            self.device_panel.clear()
            self.chart.clear()

    def _toggle_curve_running(self) -> None:
        """切换曲线运行状态，按钮文字始终表示下一步可执行的操作。"""
        running = not self.chart.running
        self.chart.set_running(running)
        self.run_button.setText("停止" if running else "开始")

    def _change_device_color(self, device_id: str) -> None:
        """让用户选择设备颜色，并同步更新表格色块和已有曲线。"""
        state = self.controller.device_store.get(device_id)
        if state is None:
            return
        initial = device_color(state.color_index, state.custom_color)
        color = QColorDialog.getColor(initial, self, f"选择 {device_id} 的曲线颜色")
        if not color.isValid():
            return
        self.controller.set_device_color(device_id, color.name())
        self.device_panel.refresh(self.controller.device_store.devices)
        self.chart.refresh(self.controller.device_store.devices, fit_y=False)

    def _delete_device(self, device_id: str) -> None:
        """删除单台设备的本地记录；后续收到新数据时可重新出现。"""
        answer = QMessageBox.question(
            self, "删除设备",
            f"确定删除 {device_id} 的本地状态和历史曲线吗？\n"
            "设备再次上报时会重新加入列表。",
        )
        if answer == QMessageBox.StandardButton.Yes:
            self.chart.set_selected(None)
            self.controller.remove_device(device_id)
            self._refresh_views()

    def _change_selected_device(self, device_id: str) -> None:
        """空字符串表示再次点击了已选设备，取消高亮。"""
        self.chart.set_selected(device_id or None)

    def _change_visibility(self, device_id: str, visible: bool) -> None:
        """隐藏只影响显示；DeviceStore 仍会继续追加该设备的新样本。"""
        self.controller.device_store.set_visible(device_id, visible)
        self.chart.refresh(self.controller.device_store.devices)

    def _connection_changed(self, connected: bool, text: str) -> None:
        """统一根据控制器状态更新按钮和连接文字。"""
        self.connection_label.setText(("● " if connected else "○ ") + text)
        # 在线绿色、离线红色；文字和圆点同时变化，不只依赖颜色表达状态。
        self.connection_label.setStyleSheet(
            f"color: {ONLINE if connected else OFFLINE}; font-weight: 600;"
        )
        self.connect_button.setEnabled(not connected)
        self.disconnect_button.setEnabled(connected)
        # Broker 断开时冻结时间窗口；已有曲线和手动缩放仍保留供查看。
        self.chart.set_broker_connected(connected)
        self.statusBar().showMessage(text, 5000)

    def _mark_dirty(self) -> None:
        """消息到达才安排刷新；150ms 内的多设备消息合并为一次 UI 更新。"""
        self._dirty = True
        if not self.refresh_timer.isActive():
            self.refresh_timer.start()

    def _show_log(self, message: str) -> None:
        self.statusBar().showMessage(message, 5000)

    def _refresh_views(self) -> None:
        """QTimer 只同步实际数据变化，视口平滑滚动由 PowerChart 自己负责。"""
        if not self._dirty:
            return
        devices = self.controller.device_store.devices
        self.device_panel.refresh(devices)
        self.chart.update_devices(devices)
        self._dirty = False

    def closeEvent(self, event) -> None:  # noqa: N802 - Qt virtual method
        """关闭窗口先停止定时器和网络线程，再进入 Qt 对象销毁流程。"""
        self.refresh_timer.stop()
        self.chart.shutdown()
        self.controller.shutdown()
        super().closeEvent(event)
