"""应用控制器：连接用户操作、MQTT、协议和设备仓库。

控制器不包含任何 QWidget 代码。UI 调用 connect_broker/update_topics 等方法，
控制器通过 Qt 信号通知界面，降低界面对网络和数据细节的依赖。
"""

from __future__ import annotations

import logging
import time
from pathlib import Path
from typing import Iterable

from PySide6.QtCore import QObject, QTimer, Signal

from .config_store import ConfigStore, normalize_topics
from .device_store import DeviceStore
from .history_lod import DisplayPlan, HistoryLodEngine, HistorySource
from .models import BrokerConfig, DeviceStatus, PowerSample, SampleBuffer
from .mqtt_service import MqttService
from .persistence.recorder import SqliteSampleRecorder
from .protocol import PayloadError, route_message

_LOG = logging.getLogger(__name__)


class AppController(QObject):
    """整个应用的协调入口，其公开方法通常由 MainWindow 调用。"""

    connection_changed = Signal(bool, str)  # 是否已连接、给状态栏显示的文本
    devices_changed = Signal()              # 设备列表、状态或样本发生变化
    subscriptions_changed = Signal()        # 订阅列表已经保存并提交
    log_message = Signal(str)               # 面向用户的简短运行提示
    history_display_changed = Signal(list)  # 需重绘曲线的历史设备 internal_id 列表

    def __init__(
        self,
        config_store: ConfigStore | None = None,
        recorder: SqliteSampleRecorder | None = None,
    ) -> None:
        super().__init__() #`AppController` 继承自 `QObject`，这里先初始化 Qt 对象基础设施，使其后续能够发射和接收 Qt 信号。
        # 可在测试中注入临时 ConfigStore；正常启动使用用户级配置路径。
        self.config_store = config_store or ConfigStore()
        self.broker_config, self._topics = self.config_store.load()

        # 持久化记录器可选：为 None 时完全不落盘，回到无数据库的旧行为。
        self.recorder = recorder
        # 暂停标志：表到期转移期间为 True，此时丢弃新消息、不更新曲线与数据库。
        self._monitoring_paused = False

        # DeviceStore 只由本控制器在 Qt 主线程更新，MainWindow 只读取或修改可见性。
        self.device_store = DeviceStore()
        # 设备首次出现时若库中存过别名，自动带上（设备可能在本次运行中才上线）。
        if self.recorder is not None:
            try:
                self.device_store.seed_aliases(self.recorder.get_aliases())
            except Exception:
                _LOG.exception("读取已保存的设备别名失败")
        self.mqtt = MqttService()

        # 历史曲线分层加载：内存只放概览，放大时异步回查源库窗口。
        self.history_lod = HistoryLodEngine()
        self.history_lod.updated.connect(self._on_history_updated)
        # internal_id → 当前已显示数据的去重键（概览或窗口代次），避免重复 setData。
        self._history_key: dict[str, tuple] = {}
        # 暂停态才启用历史窗口换挡；进入运行时置 False，丢弃迟到的窗口结果。
        self._history_interactive = True
        # 一批异步查询结果合并成一次刷新，避免 N 台设备触发 N×(N 曲线) 的重绘。
        self._history_pending: set[str] = set()
        self._history_flush_timer = QTimer(self)
        self._history_flush_timer.setSingleShot(True)
        self._history_flush_timer.setInterval(40)
        self._history_flush_timer.timeout.connect(self._flush_history_updates)

        # MqttService 的信号源于 paho 网络线程；Qt 根据对象线程归属把槽调用
        # 排队到主线程，因此下面的设备仓库更新不需要网络锁。
        self.mqtt.connected.connect(self._on_connected)
        self.mqtt.disconnected.connect(self._on_disconnected)
        self.mqtt.message_received.connect(self._on_message)
        self.mqtt.error_occurred.connect(self._on_error)
        self._connected = False

    @property
    def monitoring_paused(self) -> bool:
        """当前是否因表到期而暂停监控（暂停期间丢弃消息、停止写库）。"""
        return self._monitoring_paused

    def pause_monitoring(self) -> None:
        """表到期转移期间调用：停止写库并丢弃后续消息，保留 Broker 连接。

        只切断“数据处理”这条链路，不主动断开 MQTT，避免转移完成后还需重连。
        """
        if self._monitoring_paused:
            return
        self._monitoring_paused = True
        self.log_message.emit("监控已暂停：请先转移归档数据库")

    def resume_monitoring(self) -> None:
        """用户完成转移后调用，恢复正常的数据处理。"""
        if not self._monitoring_paused:
            return
        self._monitoring_paused = False
        self.log_message.emit("监控已恢复")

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

    def set_device_visibility(self, device_id: str, visible: bool) -> None:
        """切换某设备曲线显隐。

        隐藏=清空该设备内存曲线（历史已落库），之后新数据只写库不进内存；
        再次显示则曲线从最新数据重新累积。持久化与曲线同步由 MainWindow 处理。
        """
        if not visible and self.recorder is not None:
            # 先同步落库，确保清 RAM 前这段时间的样本已经进库，不丢数据。
            try:
                self.recorder.flush()
            except Exception:
                _LOG.exception("隐藏设备前同步落库失败")
        self.device_store.set_visible(device_id, visible)
        self.devices_changed.emit()

    def set_all_devices_visible(self, visible: bool) -> None:
        """批量切换全部设备显隐（“全部显示/全部隐藏”按钮）。"""
        if not visible and self.recorder is not None:
            # 隐藏前先同步落库，确保清各设备内存曲线前数据已进库，不丢数据。
            try:
                self.recorder.flush()
            except Exception:
                _LOG.exception("全部隐藏前同步落库失败")
        self.device_store.set_all_visible(visible)
        self.devices_changed.emit()

    def set_device_alias(self, device_id: str, alias: str | None) -> None:
        """设置设备别名：更新内存状态并持久化到数据库的 device_alias 表。

        真实 id 始终不变（MQTT 匹配、samples 表都不动）；别名只影响界面与导出显示。
        """
        self.device_store.set_alias(device_id, alias)
        state = self.device_store.get(device_id)
        if state is not None and not state.is_history and self.recorder is not None:
            # 实时设备别名才持久化到当前库；历史导入设备不修改源库或当前库。
            try:
                self.recorder.set_alias(device_id, alias)
            except Exception:  # 别名落库失败不能影响界面，仅记录
                _LOG.exception("保存设备别名失败")
        self.devices_changed.emit()

    def import_history(self, samples: dict, aliases: dict[str, str],
                       db_path: str | Path) -> int:
        """把历史库概览数据加入独立设备曲线，返回导入的真实样本总数。

        本路径不调用 _record_sample，因此不会把旧数据重复写回当前数据库。
        samples 的值是 HistorySamples（这里只含 ≤ OVERVIEW_POINTS 点的概览）；
        每台设备同时登记到 history_lod，供放大时按需回查源库窗口。
        """
        path = Path(db_path)
        total = 0
        decimated = 0
        for device_id, history in samples.items():
            if len(history.x) == 0:
                continue
            state = self.device_store.import_history_device(
                device_id, aliases.get(device_id),
                history.x, history.y, history.last,
            )
            self.history_lod.add_source(state.device_id, HistorySource(
                db_path=path,
                source_device_id=device_id,
                full_start=float(history.first_time),
                full_end=float(history.last_time),
                total_rows=int(history.total_rows),
                overview_x=history.x,
                overview_y=history.y,
            ))
            self._history_key[state.device_id] = ("overview",)
            total += history.total_rows
            if history.decimated:
                decimated += 1
        self.devices_changed.emit()
        note = f"已导入 {total:,} 条历史样本"
        if decimated:
            note += f"（{decimated} 台设备按峰值包络降采样以控制内存）"
        self.log_message.emit(note)
        return total

    def handle_history_view(self, requests: list) -> None:
        """视图变化（暂停态防抖后）→ 规划并应用概览/窗口数据。

        requests 为 [(internal_id, x0, x1, budget)]；仅在有设备数据实际变化时
        发一次 history_display_changed，由曲线按 id 定向重绘。
        """
        self._history_interactive = True
        changed: list[str] = []
        for internal_id, x0, x1, budget in requests:
            plan = self.history_lod.resolve(
                internal_id, float(x0), float(x1), int(budget)
            )
            if plan is None or self._history_key.get(internal_id) == plan.key:
                continue
            if self._apply_history_plan(internal_id, plan):
                changed.append(internal_id)
        if changed:
            self.history_display_changed.emit(changed)

    def _apply_history_plan(self, internal_id: str, plan: DisplayPlan) -> bool:
        """把规划数据换入设备缓冲；返回是否真的改动了一台历史设备。"""
        state = self.device_store.get(internal_id)
        if state is None or not state.is_history:
            return False
        state.points = SampleBuffer.from_arrays(plan.x, plan.y)
        state.sample_revision += 1
        self._history_key[internal_id] = plan.key
        return True

    def _on_history_updated(self, internal_id: str, _x, _y, _key) -> None:
        """异步窗口查询完成：先并入待刷新集合，用短定时器合并成一次整图刷新。

        多台设备同时回查时逐台 refresh 会变成 O(设备²) 的重复 Y 适配与重绘；
        这里只记录“哪台变了”，到期后统一按最新视图重新规划并一次性发出。
        """
        if not self._history_interactive:
            return
        self._history_pending.add(internal_id)
        if not self._history_flush_timer.isActive():
            self._history_flush_timer.start()

    def _flush_history_updates(self) -> None:
        """把本批异步结果合并应用；按最新视图重新规划，天然丢弃乱序/过期结果。"""
        pending = self._history_pending
        self._history_pending = set()
        if not self._history_interactive:
            return
        changed: list[str] = []
        for internal_id in pending:
            plan = self.history_lod.current_plan(internal_id)
            if plan is None or self._history_key.get(internal_id) == plan.key:
                continue
            if self._apply_history_plan(internal_id, plan):
                changed.append(internal_id)
        if changed:
            self.history_display_changed.emit(changed)

    def restore_history_overviews(self) -> None:
        """恢复运行时：所有历史设备回到概览，避免窗口数据被实时跟随误用。"""
        # 进入运行态后忽略历史换挡，防止迟到的窗口结果覆盖刚恢复的概览。
        self._history_interactive = False
        self._history_flush_timer.stop()
        self._history_pending.clear()
        changed: list[str] = []
        for state in self.device_store.devices:
            if not state.is_history:
                continue
            overview = self.history_lod.overview(state.device_id)
            if overview is None:
                continue
            x, y = overview
            state.points = SampleBuffer.from_arrays(x, y)
            state.sample_revision += 1
            self._history_key[state.device_id] = ("overview",)
            changed.append(state.device_id)
        if changed:
            self.history_display_changed.emit(changed)

    def add_devices(self, device_ids: list[str]) -> None:
        """把设备管理窗口选中的设备加入监控，支持误删后重新添加。"""
        count = self.device_store.add_devices(device_ids)
        if count:
            self.devices_changed.emit()
            self.log_message.emit(f"已添加 {count} 台设备")

    def remove_devices(self, device_ids: list[str]) -> None:
        """一次删除多台实时或历史设备，只发送一次 UI 更新信号。"""
        for device_id in device_ids:
            # 历史设备的查询源与去重键一并移除，在途查询结果会被代次检查丢弃。
            self.history_lod.remove(device_id)
            self._history_key.pop(device_id, None)
            self._history_pending.discard(device_id)
        count = self.device_store.remove_many(device_ids)
        if count:
            self.devices_changed.emit()
            self.log_message.emit(f"已删除 {count} 台设备")

    def remove_device(self, device_id: str) -> None:
        """保留单设备删除入口，内部复用批量实现。"""
        self.remove_devices([device_id])

    def clear_devices(self) -> None:
        """清空设备仓库，随后由 MainWindow 同步清空表格和曲线。"""
        self._history_flush_timer.stop()
        self._history_pending.clear()
        self.history_lod.clear()
        self._history_key.clear()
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
        """消息处理主路径：协议解析 → 落盘 → 更新仓库 → 通知 UI。

        单条异常消息只记录并丢弃，不能影响后续消息或导致应用退出。
        这里不直接刷新控件，MainWindow 用 dirty 标记和 QTimer 合并刷新。
        表到期转移期间（monitoring_paused）直接丢弃消息；记录器异常被吞掉，
        磁盘问题绝不能拖累实时监控。
        """
        if self._monitoring_paused:
            return
        try:
            message = route_message(topic, payload)
        except PayloadError as exc:
            _LOG.warning("Ignore MQTT message on %s: %s", topic, exc)
            return

        if isinstance(message, PowerSample):
            self._record_sample(message)
            self.device_store.apply_sample(message)
        elif isinstance(message, DeviceStatus):
            self.device_store.apply_status(message)
        else:  # 防御分支：未来扩展协议类型时，未处理类型不能误更新 UI。
            return
        self.devices_changed.emit()

    def _record_sample(self, sample: PowerSample) -> None:
        """把样本投递给持久化记录器；失败仅记录日志，不影响主业务。"""
        if self.recorder is None:
            return
        try:
            self.recorder.enqueue(sample, recv_time=time.time())
        except Exception:  # 记录器内部异常不应中断监控
            _LOG.exception("写入持久化记录器失败")

    def shutdown(self) -> None:
        """主窗口关闭时释放 MQTT 网络线程、历史查询线程与数据库写入线程。"""
        self._history_flush_timer.stop()
        self.history_lod.shutdown()
        self.mqtt.shutdown()
        if self.recorder is not None:
            self.recorder.close()
