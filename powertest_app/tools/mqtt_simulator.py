"""真实时序的多设备 MQTT 模拟器。

默认创建 30 个独立 MQTT 客户端，每台设备还有独立的启动/上报调度线程：
- 各设备在启动窗口内随机上线，不会同时上线；
- 首包时间和后续发送周期带随机抖动，不会整秒齐发；
- 终端输入 ``kill 1`` ～ ``kill 30`` 可让指定设备发布 retained 下线消息并停止；
- 兼容 ``keil 1`` 输入；``quit``/``exit`` 或 Ctrl+C 停止全部设备；
- 正常停止时先等待 QoS 1 离线消息发布完成，再断开 MQTT。

密码建议使用 MQTT_PASSWORD 环境变量，避免进入命令行历史。
"""

from __future__ import annotations

import argparse
import json
import logging
import math
import os
import random
import signal
import sys
import threading
import time
from datetime import datetime, timezone
from typing import Optional

import paho.mqtt.client as mqtt

_LOG = logging.getLogger(__name__)


def utc_now_iso8601() -> str:
    """生成与 ESP 相同的 UTC ISO8601 毫秒时间字符串。"""
    return datetime.now(timezone.utc).isoformat(timespec="milliseconds").replace(
        "+00:00", "Z"
    )


def status_payload(device_id: str, online: bool) -> str:
    return json.dumps(
        {"device_id": device_id, "online": online},
        ensure_ascii=False,
        separators=(",", ":"),
    )


def power_payload(
    device_id: str,
    power_w: float,
    lower_limit_w: float,
    upper_limit_w: float,
) -> str:
    """生成与 ESP 相同的四字段功率消息。"""
    limit_status = "high" if power_w > upper_limit_w else (
        "low" if power_w < lower_limit_w else "normal"
    )
    return json.dumps(
        {
            "device_id": device_id,
            "power_w": round(power_w, 2),
            "sample_time": utc_now_iso8601(),
            "limit_status": limit_status,
        },
        ensure_ascii=False,
        separators=(",", ":"),
    )


def parse_command(line: str, device_count: int) -> tuple[str, Optional[int]]:
    """解析终端命令。

    kill/keil N：下线第 N 台设备；quit/exit：退出全部。
    无效输入返回 ("none", None)，由调用方打印帮助。
    """
    parts = line.strip().lower().split()
    if not parts:
        return "none", None
    if parts[0] in {"quit", "exit"}:
        return "quit", None
    if len(parts) == 2 and parts[0] in {"kill", "keil"}:
        try:
            index = int(parts[1])
        except ValueError:
            return "none", None
        if 1 <= index <= device_count:
            return "kill", index
    return "none", None


class SimulatedDevice:
    """一块模拟板卡拥有独立 MQTT 连接和独立随机上报时钟。"""

    def __init__(
        self,
        index: int,
        host: str,
        port: int,
        username: str,
        password: str,
        keepalive: int,
        interval: float = 1.0,
        jitter: float = 0.20,
        startup_spread: float = 5.0,
    ) -> None:
        self.index = index
        self.device_id = f"PWR-SIM{index:04d}"
        self.telemetry_topic = f"power/v1/{self.device_id}/telemetry"
        self.status_topic = f"power/v1/{self.device_id}/status"
        self.client = mqtt.Client(
            callback_api_version=mqtt.CallbackAPIVersion.VERSION2,
            client_id=f"powertest-sim-{index:04d}",
            clean_session=True,
            protocol=mqtt.MQTTv311,
        )
        if username:
            self.client.username_pw_set(username, password)
        self.client.reconnect_delay_set(min_delay=1, max_delay=10)
        self.client.on_connect = self._on_connect
        self.client.on_disconnect = self._on_disconnect

        self._host = host
        self._port = port
        self._keepalive = keepalive
        self._interval = interval
        self._jitter = jitter
        # 每台设备在 [0, startup_spread] 内独立随机选择一个上线时刻。
        self._startup_delay = random.uniform(0.0, startup_spread)
        self._stop_event = threading.Event()
        self._state_lock = threading.Lock()
        self._stopped = False
        self._thread: threading.Thread | None = None
        self._lower_limit_w = 0.0
        self._upper_limit_w = 1000.0

    def start(self, lower_limit_w: float, upper_limit_w: float) -> None:
        """启动独立调度线程；真正联网发生在线程的随机启动延迟之后。"""
        if self._thread is not None:
            return
        self._lower_limit_w = lower_limit_w
        self._upper_limit_w = upper_limit_w
        self._thread = threading.Thread(
            target=self._run,
            name=f"sim-report-{self.index:04d}",
            daemon=True,
        )
        self._thread.start()

    def _run(self) -> None:
        """独立设备时钟：随机上线 → 随机首包 → 带抖动的后续上报。"""
        if self._stop_event.wait(self._startup_delay):
            return

        with self._state_lock:
            if self._stopped:
                return
            try:
                self.client.connect_async(self._host, self._port, self._keepalive)
                self.client.loop_start()
            except (OSError, ValueError) as exc:
                _LOG.error("%s 启动连接失败: %s", self.device_id, exc)
                return

        # 首包也不对齐：连接启动后随机等待 0～interval 秒。
        delay = random.uniform(0.0, self._interval)
        while not self._stop_event.wait(delay):
            with self._state_lock:
                if self._stopped:
                    break
                if self.client.is_connected():
                    # 不同相位让波形和上报时间都参差不齐。
                    phase = time.monotonic() * 0.25 + self.index * 0.17
                    power_w = 500.0 + 400.0 * math.sin(phase)
                    payload = power_payload(
                        self.device_id, power_w,
                        self._lower_limit_w, self._upper_limit_w,
                    )
                    self.client.publish(
                        self.telemetry_topic, payload, qos=1, retain=False
                    )
            # 周期在 interval-jitter ～ interval+jitter 内随机变化。
            delay = max(0.05, self._interval + random.uniform(-self._jitter, self._jitter))

    def _on_connect(self, client, userdata, flags, reason_code, properties) -> None:
        del userdata, flags, properties
        if reason_code != 0:
            _LOG.warning("%s 连接被拒绝: %s", self.device_id, reason_code)
            return
        with self._state_lock:
            if self._stopped:
                return
            client.publish(self.status_topic, status_payload(self.device_id, True),
                           qos=1, retain=True)
        _LOG.info("%s 已上线（启动延迟 %.2fs）", self.device_id, self._startup_delay)

    def _on_disconnect(self, client, userdata, disconnect_flags, reason_code, properties) -> None:
        del client, userdata, disconnect_flags, properties
        if reason_code != 0 and not self._stopped:
            _LOG.warning("%s 连接中断: %s", self.device_id, reason_code)

    def stop(self) -> None:
        """幂等停止：主动发布下线、等待 ACK、断开并回收两个设备线程。"""
        with self._state_lock:
            if self._stopped:
                return
            self._stopped = True
            self._stop_event.set()

            if self.client.is_connected():
                try:
                    info = self.client.publish(
                        self.status_topic, status_payload(self.device_id, False),
                        qos=1, retain=True,
                    )
                    info.wait_for_publish(timeout=3.0)
                    _LOG.info("%s 已发布下线消息", self.device_id)
                except (RuntimeError, ValueError) as exc:
                    _LOG.warning("%s 离线消息发布未完成: %s", self.device_id, exc)
            self.client.disconnect()
            self.client.loop_stop()

        thread = self._thread
        if thread is not None and thread is not threading.current_thread():
            thread.join(timeout=2.0)


def command_loop(devices: list[SimulatedDevice], stop_all: threading.Event) -> None:
    """stdin 命令线程，不阻塞主线程的设备调度。"""
    for line in sys.stdin:
        command, index = parse_command(line, len(devices))
        if command == "quit":
            stop_all.set()
            return
        if command == "kill" and index is not None:
            devices[index - 1].stop()
            continue
        if line.strip():
            print("命令: kill 1-30 下线设备; quit/exit 退出全部", flush=True)
        if stop_all.is_set():
            return


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="PowerTest 随机时序多设备 MQTT 模拟器")
    parser.add_argument("--host", default=os.getenv("MQTT_HOST", "192.168.0.112"))
    parser.add_argument("--port", type=int, default=int(os.getenv("MQTT_PORT", "1883")))
    parser.add_argument("--username", default=os.getenv("MQTT_USERNAME", "LCH"))
    parser.add_argument("--password", default=os.getenv("MQTT_PASSWORD", ""))
    parser.add_argument("--count", type=int, default=30, help="模拟设备数量，默认 30")
    parser.add_argument("--interval", type=float, default=1.0, help="平均发送周期，默认 1 秒")
    parser.add_argument("--jitter", type=float, default=0.20, help="周期随机抖动秒数，默认 ±0.20 秒")
    parser.add_argument("--startup-spread", type=float, default=5.0,
                        help="随机上线时间窗口，默认 5 秒")
    parser.add_argument("--duration", type=float, default=0.0, help="运行秒数；0 表示持续运行")
    parser.add_argument("--keepalive", type=int, default=30)
    parser.add_argument("--lower", type=float, default=0.0)
    parser.add_argument("--upper", type=float, default=1000.0)
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    if args.count <= 0 or args.interval <= 0 or args.duration < 0:
        raise SystemExit("count/interval 必须大于 0，duration 不能小于 0")
    if not 0 <= args.jitter < args.interval:
        raise SystemExit("jitter 必须大于等于 0 且小于 interval")
    if args.startup_spread < 0 or args.lower > args.upper:
        raise SystemExit("startup-spread 不能小于 0，功率下限不能大于上限")

    logging.basicConfig(level=logging.INFO,
                        format="%(asctime)s %(levelname)s %(message)s")
    stop_all = threading.Event()

    def request_stop(signum=None, frame=None) -> None:
        del signum, frame
        stop_all.set()

    signal.signal(signal.SIGINT, request_stop)
    signal.signal(signal.SIGTERM, request_stop)

    devices = [
        SimulatedDevice(
            index=index,
            host=args.host,
            port=args.port,
            username=args.username,
            password=args.password,
            keepalive=args.keepalive,
            interval=args.interval,
            jitter=args.jitter,
            startup_spread=args.startup_spread,
        )
        for index in range(1, args.count + 1)
    ]

    # 终端命令在后台读取；stdin 阻塞不会妨碍设备上线和上报。
    threading.Thread(
        target=command_loop, args=(devices, stop_all),
        name="sim-command", daemon=True,
    ).start()

    _LOG.info("启动 %d 台设备，随机上线窗口 %.2fs，平均周期 %.2fs ± %.2fs",
              len(devices), args.startup_spread, args.interval, args.jitter)
    print("输入 kill 1-%d 可下线指定设备；输入 quit 或 Ctrl+C 退出全部。" % args.count,
          flush=True)
    for device in devices:
        device.start(args.lower, args.upper)

    started = time.monotonic()
    try:
        while not stop_all.wait(0.2):
            if args.duration > 0 and time.monotonic() - started >= args.duration:
                break
    finally:
        stop_all.set()
        _LOG.info("正在停止全部模拟设备...")
        for device in devices:
            device.stop()
        _LOG.info("全部模拟连接已关闭")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
