"""paho-mqtt 网络适配层。

paho 的 loop_start() 会创建自己的网络线程；其 on_connect/on_message 等回调
都在该线程执行。回调只做轻量处理并 emit Qt 信号，controller 与 UI 在 Qt 主线程
通过排队连接接收结果，从而避免网络线程直接操作控件或设备仓库。
"""

from __future__ import annotations

import logging
from typing import Iterable

import paho.mqtt.client as mqtt
from PySide6.QtCore import QObject, Signal

from .config_store import normalize_topics
from .models import BrokerConfig

_LOG = logging.getLogger(__name__)


class MqttService(QObject):
    """封装 paho 客户端生命周期、订阅和消息转发。

    对上层只暴露 Qt 信号和普通 Python 方法，MainWindow 不需要知道 paho 的存在。
    """

    connected = Signal()                    # Broker 已接受连接且默认订阅已提交
    disconnected = Signal(str)              # 参数是断开原因/当前重连说明
    message_received = Signal(str, str)     # topic、UTF-8 解码后的 payload
    error_occurred = Signal(str)            # 连接启动或 Broker 拒绝等错误

    def __init__(self) -> None:
        super().__init__()
        self._client: mqtt.Client | None = None
        self._topics: list[str] = []
        self._intentional_disconnect = False

    @property
    def topics(self) -> tuple[str, ...]:
        """返回当前期望订阅的主题；重连时会重新使用这份列表。"""
        return tuple(self._topics)

    def connect_broker(self, config: BrokerConfig, topics: Iterable[str]) -> None:
        """创建新的异步 MQTT 客户端并启动网络线程。

        connect_async 只启动连接流程，不等待 CONNACK；是否真正连接成功以
        _on_connect 回调为准，因此不会阻塞 Qt 主线程。
        """
        self.shutdown()  # 重新连接前释放旧客户端，避免残留两个网络线程
        self._intentional_disconnect = False
        self._topics = normalize_topics(topics)

        client = mqtt.Client(
            callback_api_version=mqtt.CallbackAPIVersion.VERSION2,
            client_id=config.client_id,
            clean_session=True,
            protocol=mqtt.MQTTv311,
        )
        if config.username:
            client.username_pw_set(config.username, config.password)
        client.reconnect_delay_set(min_delay=1, max_delay=15)

        # 这些函数由 paho 网络线程调用，不在此处直接更新 UI。
        client.on_connect = self._on_connect
        client.on_disconnect = self._on_disconnect
        client.on_message = self._on_message
        client.on_log = self._on_log
        self._client = client

        try:
            client.connect_async(config.host, config.port, config.keepalive)
            client.loop_start()
        except (OSError, ValueError) as exc:
            self._client = None
            self.error_occurred.emit(f"MQTT 启动失败: {exc}")

    def update_subscriptions(self, topics: Iterable[str]) -> None:
        """比较新旧集合，只取消删除项并订阅新增项。

        未连接时仅保存目标列表，等 _on_connect 后统一订阅；已连接时立即生效。
        """
        new_topics = normalize_topics(topics)
        old_topics = set(self._topics)
        new_set = set(new_topics)
        self._topics = new_topics
        client = self._client
        if client is None:
            return
        for topic in sorted(old_topics - new_set):
            client.unsubscribe(topic)
        for topic in new_topics:
            if topic not in old_topics:
                # 上位机只要求 Broker→上位机 QoS 0，不改变设备→Broker 的 QoS 1。
                client.subscribe(topic, qos=0)

    def _on_connect(self, client, userdata, flags, reason_code, properties) -> None:
        """处理 CONNACK；成功后恢复全部目标订阅。"""
        del userdata, flags, properties
        if reason_code != 0:
            self.error_occurred.emit(f"Broker 拒绝连接: {reason_code}")
            return
        for topic in self._topics:
            client.subscribe(topic, qos=0)
        self.connected.emit()

    def _on_disconnect(self, client, userdata, disconnect_flags, reason_code, properties) -> None:
        """区分主动断开与异常断线，后者由 paho 按退避时间自动重连。"""
        del client, userdata, disconnect_flags, properties
        if self._intentional_disconnect:
            self.disconnected.emit("已断开")
        else:
            self.disconnected.emit(f"连接中断,自动重连中: {reason_code}")

    def _on_message(self, client, userdata, message) -> None:
        """网络线程只解码和转发，不解析 JSON、不写设备仓库、不刷新曲线。"""
        del client, userdata
        payload = message.payload.decode("utf-8", errors="replace")
        self.message_received.emit(message.topic, payload)

    def _on_log(self, client, userdata, level, message) -> None:
        """把 paho 内部日志接入应用 logging，便于排查连接问题。"""
        del client, userdata
        _LOG.log(logging.DEBUG if level <= mqtt.MQTT_LOG_DEBUG else logging.INFO,
                 "paho: %s", message)

    def shutdown(self) -> None:
        """停止网络循环并释放客户端，重复调用安全。"""
        client, self._client = self._client, None
        if client is None:
            return
        self._intentional_disconnect = True
        try:
            client.disconnect()
        finally:
            # loop_stop 必须在 disconnect 之后调用，确保网络线程能够退出。
            client.loop_stop()
