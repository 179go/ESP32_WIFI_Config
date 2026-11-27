"""MQTT Topic 与 JSON 协议解析。

输入是 MQTT 原始 topic/payload，输出是 models 中的领域对象。
本层不创建 MQTT 客户端，也不操作设备仓库或 UI，因此协议修改不会影响界面。
"""

from __future__ import annotations

import json
import math
import re
import time
from datetime import datetime, timezone
from typing import Any, Optional, Union

from .models import DeviceStatus, PowerSample

# 限制设备 ID 的字符集和长度，防止异常 Topic 或 JSON 产生无效设备名称。
_DEVICE_ID = re.compile(r"^[A-Za-z0-9_.-]{1,64}$")


class PayloadError(ValueError):
    """MQTT 消息不是受支持的功率/状态协议，控制器会忽略并记录日志。"""


def _decode_payload(payload: Union[str, bytes, bytearray]) -> dict[str, Any]:
    """把 UTF-8 JSON 转成字典，并统一转换为领域层可识别的异常。"""
    try:
        if isinstance(payload, (bytes, bytearray)):
            payload = payload.decode("utf-8")
        value = json.loads(payload)
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise PayloadError(f"invalid JSON: {exc}") from exc
    if not isinstance(value, dict):
        raise PayloadError("JSON root must be an object")
    return value


def _device_id(value: Any) -> str:
    """校验设备 ID；标准主题和自定义主题最终都使用同一套规则。"""
    if not isinstance(value, str) or not _DEVICE_ID.fullmatch(value):
        raise PayloadError("invalid device_id")
    return value


def _topic_device_id(topic: str, suffix: str) -> Optional[str]:
    """从 power/v1/{device_id}/status|telemetry 提取设备 ID。

    非标准主题返回 None，由 route_message 继续根据 payload 内容判断类型。
    """
    parts = topic.split("/")
    if len(parts) == 4 and parts[:2] == ["power", "v1"] and parts[3] == suffix:
        return _device_id(parts[2])
    return None


def _timestamp(value: Any) -> tuple[Optional[str], float]:
    """将 ISO8601 字符串转换为曲线需要的 Unix 时间戳。

    设备未校时、字段为空或格式错误时，不把无效时间画到曲线上，而是退化为
    上位机接收时间；返回 None 可让表格保持“无有效采样时间”的显示。
    """
    if not isinstance(value, str):
        return None, time.time()
    try:
        # Python fromisoformat 对不同版本 Z 后缀支持不一，统一转换为 +00:00。
        parsed = datetime.fromisoformat(value.replace("Z", "+00:00"))
        if parsed.tzinfo is None:
            # 无时区的字符串按 UTC 解释，避免不同电脑时区导致曲线位置不同。
            parsed = parsed.replace(tzinfo=timezone.utc)
        return value, parsed.timestamp()
    except ValueError:
        return None, time.time()


def parse_telemetry(
    topic: str, payload: Union[str, bytes, bytearray]
) -> PowerSample:
    """解析功率消息，并校验主题与 JSON 中的设备身份是否一致。"""
    data = _decode_payload(payload)
    topic_id = _topic_device_id(topic, "telemetry")
    # 标准主题可从 Topic 补充 ID，但当前固件 JSON 仍会显式携带 device_id。
    device_id = _device_id(data.get("device_id", topic_id))
    if topic_id is not None and device_id != topic_id:
        raise PayloadError("topic and payload device_id do not match")

    power = data.get("power_w")
    # bool 是 int 的子类，必须单独排除，避免 true 被当作 1W。
    if isinstance(power, bool) or not isinstance(power, (int, float)):
        raise PayloadError("power_w must be a number")
    if not math.isfinite(float(power)):
        raise PayloadError("power_w must be finite")

    sample_time, timestamp = _timestamp(data.get("sample_time"))
    limit_status = data.get("limit_status", "unknown")
    if limit_status not in {"normal", "high", "low", "unknown"}:
        limit_status = "unknown"
    return PowerSample(device_id, float(power), sample_time, timestamp, limit_status)


def parse_status(topic: str, payload: Union[str, bytes, bytearray]) -> DeviceStatus:
    """解析上线/离线状态，online 必须是真正的 JSON 布尔值。"""
    data = _decode_payload(payload)
    topic_id = _topic_device_id(topic, "status")
    device_id = _device_id(data.get("device_id", topic_id))
    if topic_id is not None and device_id != topic_id:
        raise PayloadError("topic and payload device_id do not match")
    online = data.get("online")
    if not isinstance(online, bool):
        raise PayloadError("online must be boolean")
    return DeviceStatus(device_id, online)


def route_message(
    topic: str, payload: Union[str, bytes, bytearray]
) -> Union[PowerSample, DeviceStatus]:
    """识别消息类型并调用对应解析器。

    标准固件主题按后缀直接路由；用户新增的自定义主题则按 JSON 字段路由。
    这使订阅管理可以扩展，而 MQTT 传输层不需要了解功率协议。
    """
    if _topic_device_id(topic, "telemetry") is not None:
        return parse_telemetry(topic, payload)
    if _topic_device_id(topic, "status") is not None:
        return parse_status(topic, payload)

    data = _decode_payload(payload)
    if "power_w" in data:
        return parse_telemetry(topic, payload)
    if "online" in data:
        return parse_status(topic, payload)
    raise PayloadError("unsupported payload")
