"""应用领域数据模型。

本模块只描述“数据是什么”，不描述如何接收、保存或显示数据，也不依赖 Qt/MQTT。
这样的模型既可以在上位机中使用，也可以在无界面的单元测试里直接构造。
"""

from __future__ import annotations

from collections import deque
from dataclasses import dataclass, field
from typing import Optional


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


@dataclass(slots=True)
class DeviceState:
    """上位机为某块板卡维护的完整运行状态。

    该对象会随 MQTT 消息更新，因此与 PowerSample 不同，不设置为 frozen。
    color_index 在设备首次出现时分配，之后不因刷新、隐藏或选中而变化。
    points 使用有最大长度的 deque，避免长时间运行时内存无限增长。
    """

    device_id: str
    color_index: int
    custom_color: Optional[str] = None  # 用户自定义的 #RRGGBB；None 使用默认调色板
    sample_revision: int = 0       # 每个真实样本递增，曲线据此只追加变化设备的数据
    online: Optional[bool] = None  # True=在线，False=离线，None=尚未收到明确状态
    visible: bool = True           # 仅控制曲线显示，不影响数据继续采集
    latest: Optional[PowerSample] = None
    points: deque[tuple[float, float]] = field(
        default_factory=lambda: deque(maxlen=7200)
    )
