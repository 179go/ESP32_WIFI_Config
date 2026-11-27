"""应用控制器：连接用户操作、MQTT、协议和设备仓库。

控制器不包含任何 QWidget 代码。UI 调用 connect_broker/update_topics 等方法，
控制器通过 Qt 信号通知界面，降低界面对网络和数据细节的依赖。
"""

from __future__ import annotations

import logging
from typing import Iterable

from PySide6.QtCore import QObject, Signal

from .config_store import ConfigStore, normalize_topics
from .device_store import DeviceStore
from .models import BrokerConfig, DeviceStatus, PowerSample
from .mqtt_service import MqttService
from .protocol import PayloadError, route_message

_LOG = logging.getLogger(__name__)


class AppController(QObject):
    """整个应用的协调入口，其公开方法通常由 MainWindow 调用。"""

    connection_changed = Signal(bool, str)  # 是否已连接、给状态栏显示的文本
    devices_changed = Signal()              # 设备列表、状态或样本发生变化
    subscriptions_changed = Signal()        # 订阅列表已经保存并提交
    log_message = Signal(str)               # 面向用户的简短运行提示

    def __init__(self, config_store: ConfigStore | None = None) -> None:
        super().__init__()
        # 可在测试中注入临时 ConfigStore；正常启动使用用户级配置路径。
        self.config_store = config_store or ConfigStore()
        self.broker_config, self._topics = self.config_store.load()

        # DeviceStore 只由本控制器在 Qt 主线程更新，MainWindow 只读取或修改可见性。
        self.device_store = DeviceStore()
        self.mqtt = MqttService()

        # MqttService 的信号源于 paho 网络线程；Qt 根据对象线程归属把槽调用
        # 排队到主线程，因此下面的设备仓库更新不需要网络锁。
        self.mqtt.connected.connect(self._on_connected)
        self.mqtt.disconnected.connect(self._on_disconnected)
        self.mqtt.message_received.connect(self._on_message)
        self.mqtt.error_occurred.connect(self._on_error)
        self._connected = False

    @property #这是装饰器，加上后，topics方法就变成了一个属性，可以像访问属性一样访问它，而不需要加括号调用。
    def topics(self) -> tuple[str, ...]:
        """当前订阅列表的只读副本。"""
        return tuple(self._topics)

    @property
    def connected(self) -> bool:
        """Broker 是否已经完成连接握手。"""
        return self._connected

    def connect_broker(self, config: BrokerConfig) -> None:
        """保存用户输入并开始异步连接，不等待网络结果。"""
        self.broker_config = config
        self.config_store.save(config, self._topics)
        self.connection_changed.emit(False, "正在连接 Broker…")
        self.mqtt.connect_broker(config, self._topics)

    def disconnect_broker(self) -> None:
        """用户主动断开，停止网络线程并立即更新界面状态。"""
        self.mqtt.shutdown()
        self._connected = False
        self.connection_changed.emit(False, "已断开")

    def update_topics(self, topics: Iterable[str]) -> None:
        """校验并持久化订阅，同时让在线客户端增量更新订阅。"""
        self._topics = normalize_topics(topics)
        self.mqtt.update_subscriptions(self._topics)
        self.config_store.save(self.broker_config, self._topics)
        self.subscriptions_changed.emit()
        self.log_message.emit("订阅配置已保存")

    def set_device_color(self, device_id: str, color: str) -> None:
        """更新单台设备的显示颜色并通知 UI。"""
        self.device_store.set_color(device_id, color)
        self.devices_changed.emit()

    def remove_device(self, device_id: str) -> None:
        """删除指定设备的本地状态，并通知表格和曲线同步移除。"""
        if self.device_store.remove(device_id):
            self.devices_changed.emit()
            self.log_message.emit(f"已删除设备 {device_id}")

    def clear_devices(self) -> None:
        """清空设备仓库，随后由 MainWindow 同步清空表格和曲线。"""
        self.device_store.clear()
        self.devices_changed.emit()

    def _on_connected(self) -> None:
        self._connected = True
        self.connection_changed.emit(True, "MQTT 已连接")
        self.log_message.emit("Broker 连接成功,默认订阅 QoS 0")

    def _on_disconnected(self, reason: str) -> None:
        self._connected = False
        self.connection_changed.emit(False, reason)

    def _on_error(self, message: str) -> None:
        self.connection_changed.emit(False, message)
        self.log_message.emit(message)

    def _on_message(self, topic: str, payload: str) -> None:
        """消息处理主路径：协议解析 → 更新仓库 → 通知 UI。

        单条异常消息只记录并丢弃，不能影响后续消息或导致应用退出。
        这里不直接刷新控件，MainWindow 用 dirty 标记和 QTimer 合并刷新。
        """
        try:
            message = route_message(topic, payload)
        except PayloadError as exc:
            _LOG.warning("Ignore MQTT message on %s: %s", topic, exc)
            return

        if isinstance(message, PowerSample):
            self.device_store.apply_sample(message)
        elif isinstance(message, DeviceStatus):
            self.device_store.apply_status(message)
        else:  # 防御分支：未来扩展协议类型时，未处理类型不能误更新 UI。
            return
        self.devices_changed.emit()

    def shutdown(self) -> None:
        """主窗口关闭时释放 MQTT 网络线程。"""
        self.mqtt.shutdown()
