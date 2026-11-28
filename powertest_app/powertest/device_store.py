"""设备状态仓库：集中保存设备身份、最新值和有限长度的历史曲线点。

本类不是 Qt Model，也不发送界面信号。controller 更新仓库后统一通知 UI，
避免每个设备对象分别连接多个控件造成难以维护的依赖关系。
"""

from __future__ import annotations

from collections import OrderedDict
from typing import Optional

from .models import DeviceState, DeviceStatus, PowerSample, SampleBuffer


class DeviceStore:
    """仅在 Qt 主线程中读写，因此无需再加锁。

    OrderedDict 同时提供按 device_id 查找和稳定的首次出现顺序；
    颜色索引依赖这个顺序，设备刷新不会改变已有颜色。
    """

    def __init__(self) -> None:
        self._devices: OrderedDict[str, DeviceState] = OrderedDict()
        # 真实 id → 别名 的持久化缓存：设备首次创建时据此自动带上历史别名。
        self._alias_cache: dict[str, str] = {}

    @property
    def devices(self) -> tuple[DeviceState, ...]:
        """返回已加入监控的实时设备和历史设备，供表格与曲线使用。"""
        return tuple(
            state for state in self._devices.values()
            if state.added or state.is_history
        )

    @property
    def discovered_devices(self) -> tuple[DeviceState, ...]:
        """全部实时注册设备，在线优先，离线/未知统一排在后面。"""
        discovered = [state for state in self._devices.values() if not state.is_history]
        return tuple(sorted(
            discovered,
            key=lambda state: (state.online is not True, state.display_name),
        ))

    def get(self, device_id: str) -> Optional[DeviceState]:
        """按设备 ID 查询，不存在时返回 None。"""
        return self._devices.get(device_id)

    def _ensure(self, device_id: str) -> tuple[DeviceState, bool]:
        """取得已有设备，或首次创建并分配固定颜色索引。

        返回 (设备状态, 是否新建)，便于上层扩展“新设备出现”的提示逻辑。
        """
        state = self._devices.get(device_id)
        if state is not None:
            return state, False
        state = DeviceState(device_id=device_id, color_index=len(self._devices))
        state.alias = self._alias_cache.get(device_id) or None
        self._devices[device_id] = state
        return state, True

    def apply_sample(self, sample: PowerSample) -> tuple[DeviceState, bool]:
        """应用一条功率样本，并追加曲线点。

        收到实时功率本身说明设备正在通信，因此同步把状态标记为在线。
        历史点由固定容量的 SampleBuffer 自动淘汰最旧数据。
        设备被隐藏（清除内存曲线）期间，新样本仍由记录器写入数据库，但不再进内存
        缓冲——这正是“存库不进内存”的省 RAM 语义；再次显示后从最新数据重新画。
        """
        state, created = self._ensure(sample.device_id)
        state.online = True
        state.latest = sample
        # 未加入监控或已隐藏的设备仍可正常接收并落库，但不占用实时曲线内存。
        if state.added and state.visible:
            state.points.append(sample.timestamp, sample.power_w)
            state.sample_revision += 1
        return state, created

    def apply_status(self, status: DeviceStatus) -> tuple[DeviceState, bool]:
        """应用在线/离线状态，不清空该设备已有曲线。"""
        state, created = self._ensure(status.device_id)
        state.online = status.online
        return state, created

    def add_devices(self, device_ids) -> int:
        """把注册表中的实时设备加入监控；已删除设备可由此重新添加。"""
        count = 0
        for device_id in device_ids:
            state = self._devices.get(device_id)
            if state is None or state.is_history or state.added:
                continue
            state.added = True
            state.visible = True
            count += 1
        return count

    def set_color(self, device_id: str, color: str) -> None:
        """保存用户为设备选择的自定义颜色，不改变默认颜色索引。"""
        state = self._devices.get(device_id)
        if state is not None:
            state.custom_color = color

    def set_visible(self, device_id: str, visible: bool) -> None:
        """切换曲线显隐。

        取消勾选（隐藏）表示用户不再需要该设备的实时曲线：立即清空其内存缓冲，
        之后新样本只写库不进内存（见 apply_sample）。重新勾选时缓冲为空，
        曲线从最新数据重新累积，随即恢复显示。
        """
        state = self._devices.get(device_id)
        if state is None:
            return
        state.visible = visible
        if not visible and not state.is_history:
            # 实时设备隐藏可释放 RAM；静态历史数据保留，重新显示时无需重新导入。
            state.points.reset()
            state.sample_revision += 1  # 让已经变短的缓冲强制刷新一次曲线

    def import_history_device(
        self,
        source_device_id: str,
        alias: Optional[str],
        samples: list[PowerSample],
    ) -> DeviceState:
        """创建或替换一条独立的历史设备曲线。

        内部键使用 history:: 前缀，确保与正在采集的同名设备完全分离。
        历史样本不调用 apply_sample，不修改在线状态，也不会被记录器再次写库。
        """
        internal_id = f"history::{source_device_id}"
        state, _ = self._ensure(internal_id)
        state.is_history = True
        state.origin_device_id = source_device_id
        state.alias = (alias or "").strip() or None
        state.online = None
        state.added = True
        state.visible = True
        # 历史导入按实际行数分配容量，避免默认 7200 点把所选时间段截断。
        state.points = SampleBuffer(capacity=max(7200, len(samples)))
        for sample in samples:
            state.points.append(sample.timestamp, sample.power_w)
        state.latest = samples[-1] if samples else None
        state.sample_revision += 1
        return state

    def set_all_visible(self, visible: bool) -> None:
        """批量切换显隐；隐藏时同样清空各设备内存缓冲。"""
        for state in self._devices.values():
            if state.added or state.is_history:
                self.set_visible(state.device_id, visible)

    def set_alias(self, device_id: str, alias: Optional[str]) -> bool:
        """设置用户自定义后缀名；空/None 表示清除别名。返回是否命中设备。"""
        state = self._devices.get(device_id)
        if state is None:
            return False
        cleaned = (alias or "").strip()
        state.alias = cleaned or None
        if state.alias:
            self._alias_cache[device_id] = state.alias
        else:
            self._alias_cache.pop(device_id, None)
        return True

    def seed_aliases(self, aliases: dict[str, str]) -> None:
        """把已持久化的别名灌入缓存与现存设备。"""
        for device_id, alias in aliases.items():
            cleaned = (alias or "").strip()
            if cleaned:
                self._alias_cache[device_id] = cleaned
            state = self._devices.get(device_id)
            if state is not None and not state.alias:
                state.alias = cleaned or None

    def remove(self, device_id: str) -> bool:
        """实时设备仅移出监控，历史设备才真正从仓库删除。

        实时设备仍保留在 discovered_devices 中，status 消息继续更新其在线状态，
        后续可通过设备管理窗口重新加入，不会形成“误删后无法再接收”的死路。
        """
        state = self._devices.get(device_id)
        if state is None:
            return False
        if state.is_history:
            self._devices.pop(device_id, None)
            return True
        if not state.added:
            return False
        state.added = False
        state.visible = False
        state.points.reset()
        state.sample_revision += 1
        return True

    def remove_many(self, device_ids) -> int:
        """批量删除实时/历史设备，返回实际删除数量。"""
        return sum(1 for device_id in device_ids if self.remove(device_id))

    def clear(self) -> None:
        """清除全部设备、状态和历史点；设备再次上报时会作为新设备创建。

        别名缓存也一并清空，避免“清除数据”后再上报时凭空带回旧别名。
        """
        self._devices.clear()
        self._alias_cache.clear()
