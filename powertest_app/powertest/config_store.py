"""应用配置持久化。

负责默认订阅、MQTT Topic 通配符校验，以及 Broker/订阅配置的 JSON 读写。
本模块不访问网络，也不创建 Qt 控件；保存采用“临时文件 + 原子替换”，
避免程序在写配置途中退出时留下半个 JSON 文件。
"""

from __future__ import annotations

import json
import logging
import os
import uuid
from pathlib import Path
from typing import Iterable

from .models import BrokerConfig

# 上位机启动后默认接收全部设备的在线状态和功率数据。
DEFAULT_TOPICS = (
    "power/v1/+/status",
    "power/v1/+/telemetry",
)
_LOG = logging.getLogger(__name__)


def default_config_path() -> Path:
    """按操作系统选择用户级配置目录，不把运行配置写进源码目录。"""
    if os.name == "nt" and os.getenv("LOCALAPPDATA"):
        return Path(os.environ["LOCALAPPDATA"]) / "PowerTest" / "config.json"
    return Path.home() / ".powertest" / "config.json"


def validate_topic_filter(topic: str) -> str:
    """检查 MQTT 订阅过滤器并返回去空格后的主题。

    “+”必须独占一个层级；“#”只能作为最后一个完整层级。
    例如 power/v1/+/telemetry 合法，power/v1/device+ 不合法。
    """
    topic = topic.strip()
    if not topic or "\x00" in topic:
        raise ValueError("主题不能为空或包含空字符")
    levels = topic.split("/")
    for index, level in enumerate(levels):
        if "#" in level and (level != "#" or index != len(levels) - 1):
            raise ValueError("# 只能作为最后一个完整层级")
        if "+" in level and level != "+":
            raise ValueError("+ 必须独占一个层级")
    return topic


def normalize_topics(topics: Iterable[str]) -> list[str]:
    """校验全部主题、保持原顺序并删除重复项。"""
    result: list[str] = []
    for raw in topics:
        topic = validate_topic_filter(raw)
        if topic not in result:
            result.append(topic)
    return result


class ConfigStore:
    """配置读写器；测试时可传入临时路径，避免操作用户真实配置。"""

    def __init__(self, path: Path | None = None) -> None:
        self.path = path or default_config_path()

    def load(self) -> tuple[BrokerConfig, list[str]]:
        """加载 Broker 与订阅配置，损坏或缺失时回退到默认值。

        返回新对象，调用方修改加载结果不会反向修改 JSON 文件。
        """
        if not self.path.exists():
            return BrokerConfig(client_id=f"powertest-{uuid.uuid4().hex[:10]}"), list(DEFAULT_TOPICS)
        try:
            data = json.loads(self.path.read_text(encoding="utf-8"))
            broker_data = data.get("broker", {})
            config = BrokerConfig(
                host=str(broker_data.get("host", "10.16.7.14")),
                port=int(broker_data.get("port", 1884)),
                username=str(broker_data.get("username", "")),
                password=str(broker_data.get("password", "")),
                client_id=str(broker_data.get("client_id", "")),
                keepalive=int(broker_data.get("keepalive", 30)),
            )
            # 对文件内容再次校验，因为用户可能手工编辑 config.json。
            if not config.host or not 1 <= config.port <= 65535:
                raise ValueError("invalid broker address")
            if not 5 <= config.keepalive <= 300:
                raise ValueError("invalid keepalive")
            if not config.client_id:
                config.client_id = f"powertest-{uuid.uuid4().hex[:10]}"
            topics = normalize_topics(data.get("subscriptions", DEFAULT_TOPICS))
            return config, topics
        except (OSError, ValueError, TypeError, json.JSONDecodeError) as exc:
            # 配置损坏不阻止程序启动；后续保存时会生成新的有效配置。
            _LOG.warning("Cannot load config %s: %s", self.path, exc)
            return BrokerConfig(client_id=f"powertest-{uuid.uuid4().hex[:10]}"), list(DEFAULT_TOPICS)

    def save(self, broker: BrokerConfig, topics: Iterable[str]) -> None:
        """把当前 Broker 和订阅配置写入用户配置文件。

        当前版本密码也以 JSON 字段保存，后续如需加强本机凭据保护，可在本层
        单独替换为系统凭据库，而不影响 MQTT 和 UI 模块。
        """
        payload = {
            "version": 1,
            "broker": {
                "host": broker.host,
                "port": broker.port,
                "username": broker.username,
                "password": broker.password,
                "client_id": broker.client_id,
                "keepalive": broker.keepalive,
            },
            "subscriptions": normalize_topics(topics),
        }
        self.path.parent.mkdir(parents=True, exist_ok=True)
        temporary = self.path.with_suffix(".tmp")
        temporary.write_text(
            json.dumps(payload, ensure_ascii=False, indent=2), encoding="utf-8"
        )
        # 同一目录内 replace，Windows 下已存在的目标文件也会被替换。
        temporary.replace(self.path)
