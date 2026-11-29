"""应用领域数据模型。

本模块只描述“数据是什么”，不描述如何接收、保存或显示数据，也不依赖 Qt/MQTT。
这样的模型既可以在上位机中使用，也可以在无界面的单元测试里直接构造。
"""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import Optional

import numpy as np


@dataclass(slots=True)
class BrokerConfig:
    """MQTT Broker 连接参数，由配置层读取、连接对话框编辑。"""

    host: str = "10.16.7.14"       # Broker 主机名或局域网 IP
    port: int = 1884               # MQTT TCP 端口
    username: str = ""             # 空字符串表示不设置用户名
    password: str = ""             # 仅用于 Broker 认证，不进入功率数据模型
    client_id: str = ""            # 上位机自身的 MQTT Client ID，不能与其他客户端重复
    keepalive: int = 30            # MQTT 保活时间，单位秒


@dataclass(frozen=True, slots=True)
class PowerSample:
    """一条不可变的功率采样记录。

    sample_time 保留设备上报的原始时间字符串，供表格显示；
    timestamp 是转换为 Unix 秒后的数值，供曲线 X 轴计算。
    如果设备时间无效，sample_time 为 None，timestamp 使用上位机接收时间。
    """

    device_id: str
    power_w: float
    sample_time: Optional[str]
    timestamp: float
    limit_status: str              # normal/high/low/unknown


@dataclass(frozen=True, slots=True)
class DeviceStatus:
    """设备在线状态消息，可以来自正常上线发布，也可以来自 Broker 的 LWT。"""

    device_id: str
    online: bool


class SampleBuffer:
    """定长预分配的功率采样缓冲，供曲线零拷贝绘制。

    数据始终从下标 0 连续存放，因此 arrays() 返回的 ``_x[:_n]`` 视图中没有空洞，
    可直接交给 pyqtgraph 的 setData 而无需 zip/复制（pyqtgraph 对 ndarray 只 .view()）。

    不用环形缓冲：绕回后有效数据分成两段，每次绘制都要 np.concatenate（O(n) 复制），
    反而抵消收益。这里满了就批量左移丢弃最旧的一批（C 级 memmove），摊还 O(1)，
    历史深度在 capacity-batch ~ capacity 之间浮动。
    """

    def __init__(self, capacity: int = 7200) -> None:
        self._x = np.empty(capacity, dtype=np.float64)
        self._y = np.empty(capacity, dtype=np.float64)
        self._cap = capacity
        self._n = 0
        self._batch = max(1, capacity // 8)

    def append(self, t: float, p: float) -> None:
        """追加一个采样；满了先左移丢最旧一批，再写入末尾。"""
        if self._n == self._cap:
            keep = self._n - self._batch
            self._x[:keep] = self._x[self._batch:self._n]
            self._y[:keep] = self._y[self._batch:self._n]
            self._n = keep
        self._x[self._n] = t
        self._y[self._n] = p
        self._n += 1

    def arrays(self) -> tuple[np.ndarray, np.ndarray]:
        """返回可直接喂给 setData 的连续视图（零拷贝）。"""
        return self._x[:self._n], self._y[:self._n]

    @classmethod
    def from_arrays(cls, x: np.ndarray, y: np.ndarray) -> "SampleBuffer":
        """用已有的时间/功率数组一次性填充（历史导入用，避免逐条 append）。

        历史缓冲建成后不再追加（实时样本走另一套 device_id），因此容量直接取
        实际长度，无需为后续追加预留空间。
        """
        n = int(len(x))
        buffer = cls(capacity=max(1, n))
        if n:
            buffer._x[:n] = x
            buffer._y[:n] = y
            buffer._n = n
        return buffer

    def reset(self) -> None:
        """丢弃全部采样；不清内存，仅把长度归零，后续 append 从头复用缓冲。"""
        self._n = 0

    def __len__(self) -> int:
        return self._n

    def __getitem__(self, index: int) -> tuple[float, float]:
        """支持 points[-1] 等索引访问，返回 (timestamp, power) 元组。"""
        if index < 0:
            index += self._n
        return float(self._x[index]), float(self._y[index])


@dataclass(slots=True)
class DeviceState:
    """上位机为某块板卡维护的完整运行状态。

    该对象会随 MQTT 消息更新，因此与 PowerSample 不同，不设置为 frozen。
    color_index 在设备首次出现时分配，之后不因刷新、隐藏或选中而变化。
    points 使用定长预分配的 SampleBuffer，避免长时间运行时内存无限增长。

    alias 是用户自定义的显示后缀名（不含真实 id，真实 id 只用于 MQTT 匹配与落库）。
    display_name 把「真实 id + 别名」拼成界面与 Excel 中展示的名字。
    """

    device_id: str
    color_index: int
    custom_color: Optional[str] = None  # 用户自定义的 #RRGGBB；None 使用默认调色板
    alias: Optional[str] = None        # 用户设置的可读后缀名；None 表示未命名
    sample_revision: int = 0       # 每个真实样本递增，曲线据此只追加变化设备的数据
    online: Optional[bool] = None  # True=在线，False=离线，None=尚未收到明确状态
    visible: bool = True           # 实时设备隐藏后只存库；历史设备隐藏时保留已导入数据
    latest: Optional[PowerSample] = None
    points: SampleBuffer = field(default_factory=SampleBuffer)
    is_history: bool = False        # 历史导入设备与实时设备即使原 ID 相同也分别存在
    origin_device_id: Optional[str] = None  # 历史库中的原始设备 ID
    added: bool = False             # 是否加入监控；status 发现的实时设备默认仅注册

    @property
    def display_name(self) -> str:
        """实时设备显示「ID-别名」，历史设备额外带“历史”标记。"""
        source_id = self.origin_device_id or self.device_id
        name = f"{source_id}-{self.alias}" if self.alias else source_id
        return f"历史｜{name}" if self.is_history else name
