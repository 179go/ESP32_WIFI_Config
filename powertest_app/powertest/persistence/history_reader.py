"""只读历史 SQLite 数据访问。

与实时 SqliteSampleRecorder 完全分离：不启动写线程、不修改源数据库、不执行
归档或删除。仅负责设备/别名/时间范围查询，以及按用户选择读取功率样本。

大区间读取采用“流式游标 + 峰值包络降采样”：不把整段原始行物化成 Python
对象列表，而是逐行聚合到 min/max 桶，内存只与输出点数（max_points）有关，
与源库行数无关。包络保留每个桶的峰谷，绘图既不失真又不会因点太多而卡顿。
"""

from __future__ import annotations

import math
import sqlite3
from dataclasses import dataclass
from datetime import datetime, timezone
from pathlib import Path
from typing import Callable, Sequence

import numpy as np

from ..models import PowerSample

# 单台设备导入到曲线的显示点数上限。超过即按峰值包络降采样，
# 既限制常驻内存（≈ max_points × 16B），也把每条曲线的绘制/降采样成本封顶。
MAX_DISPLAY_POINTS = 100_000


@dataclass(frozen=True, slots=True)
class HistoryDeviceInfo:
    device_id: str
    alias: str | None
    first_time: float
    last_time: float
    sample_count: int


@dataclass(frozen=True, slots=True)
class HistorySamples:
    """某台设备在所选区间内的绘图数据（已按需降采样）。"""

    x: np.ndarray            # 升序时间戳（float64）
    y: np.ndarray            # 对应功率（float64）
    last: PowerSample | None  # 区间内最后一条真实样本，供表格显示最新值
    total_rows: int           # 源库真实行数（降采样前的数量）
    decimated: bool           # 是否做了包络降采样
    first_time: float         # 区间内真实最早时间（降采样端点可能偏移，须用 MIN 值）
    last_time: float          # 区间内真实最晚时间


def _iso_time(timestamp: float) -> str:
    """把 unix 时间转成与实时样本一致的 UTC ISO 字符串。"""
    return datetime.fromtimestamp(
        timestamp, timezone.utc
    ).isoformat(timespec="milliseconds").replace("+00:00", "Z")


class HistoryDatabaseReader:
    """某个用户选择的 .db 文件的只读访问器。"""

    def __init__(self, db_path: Path) -> None:
        self.db_path = Path(db_path)

    def _connect(self) -> sqlite3.Connection:
        if not self.db_path.is_file():
            raise FileNotFoundError(f"数据库不存在: {self.db_path}")
        # as_uri 同时处理 Windows 盘符和特殊字符；mode=ro 防止误写历史库。
        uri = self.db_path.resolve().as_uri() + "?mode=ro"
        conn = sqlite3.connect(uri, uri=True)
        conn.execute("PRAGMA query_only=ON")
        return conn

    def read_devices(self) -> list[HistoryDeviceInfo]:
        """读取设备、用户重命名、样本数量和各自时间范围。"""
        conn = self._connect()
        try:
            if conn.execute(
                "SELECT 1 FROM sqlite_master WHERE type='table' AND name='samples'"
            ).fetchone() is None:
                raise ValueError("所选文件不包含 samples 数据表")
            has_alias = conn.execute(
                "SELECT 1 FROM sqlite_master WHERE type='table' AND name='device_alias'"
            ).fetchone() is not None
            rows = conn.execute(
                "SELECT device_id, MIN(recv_time), MAX(recv_time), COUNT(*) "
                "FROM samples GROUP BY device_id ORDER BY device_id"
            ).fetchall()
            aliases = {}
            if has_alias:
                aliases = dict(conn.execute(
                    "SELECT device_id, alias FROM device_alias"
                ).fetchall())
            return [
                HistoryDeviceInfo(
                    device_id=device_id,
                    alias=aliases.get(device_id),
                    first_time=float(first),
                    last_time=float(last),
                    sample_count=int(count),
                )
                for device_id, first, last, count in rows
            ]
        finally:
            conn.close()

    def read_samples(
        self,
        device_ids: Sequence[str],
        start: float,
        end: float,
        max_points: int = MAX_DISPLAY_POINTS,
        cancel: Callable[[], bool] | None = None,
    ) -> dict[str, HistorySamples]:
        """读取指定设备和闭区间 [start, end]。

        行数不超过 max_points 时按原样返回；超过时用峰值包络降采样到约
        max_points 个点。两种路径都用流式游标，内存与源行数无关。
        cancel 返回 True 时提前结束（结果可能不完整，调用方应按代次丢弃）。
        """
        if not device_ids:
            return {}
        conn = self._connect()
        try:
            result: dict[str, HistorySamples] = {}
            for device_id in device_ids:
                row = conn.execute(
                    "SELECT COUNT(*), MIN(recv_time), MAX(recv_time) FROM samples "
                    "WHERE device_id=? AND recv_time>=? AND recv_time<=?",
                    (device_id, start, end),
                ).fetchone()
                count = int(row[0])
                if count == 0:
                    continue
                first_time = float(row[1])
                last_time = float(row[2])
                cursor = conn.execute(
                    "SELECT recv_time, power_w, limit_status FROM samples "
                    "WHERE device_id=? AND recv_time>=? AND recv_time<=? "
                    "ORDER BY recv_time, id",
                    (device_id, start, end),
                )
                if count <= max_points:
                    data = self._read_all(cursor, count, cancel)
                    decimated = False
                else:
                    data = self._read_decimated(cursor, count, max_points, cancel)
                    decimated = True
                if data is None:
                    break  # 已取消：丢弃未完成的设备结果
                x, y, last = data
                if last is None:
                    # 并发删除等极端情况下 COUNT 与游标不一致：跳过空结果。
                    continue
                recv_time, power_w, limit_status = last
                result[device_id] = HistorySamples(
                    x=x,
                    y=y,
                    last=PowerSample(
                        device_id=device_id,
                        power_w=float(power_w),
                        sample_time=_iso_time(float(recv_time)),
                        timestamp=float(recv_time),
                        limit_status=str(limit_status),
                    ),
                    total_rows=count,
                    decimated=decimated,
                    first_time=first_time,
                    last_time=last_time,
                )
            return result
        finally:
            conn.close()

    @staticmethod
    def _read_all(cursor, count: int, cancel: Callable[[], bool] | None
                  ) -> tuple[np.ndarray, np.ndarray, tuple | None] | None:
        """行数已知且不大：预分配到 numpy 数组，逐行填充。"""
        x = np.empty(count, dtype=np.float64)
        y = np.empty(count, dtype=np.float64)
        last = None
        i = 0
        for recv_time, power_w, limit_status in cursor:
            if cancel is not None and (i & 4095) == 0 and cancel():
                return None
            x[i] = recv_time
            y[i] = power_w
            i += 1
            last = (float(recv_time), float(power_w), limit_status)
        return x[:i], y[:i], last

    @staticmethod
    def _read_decimated(
        cursor, count: int, max_points: int, cancel: Callable[[], bool] | None
    ) -> tuple[np.ndarray, np.ndarray, tuple | None] | None:
        """大区间：按固定桶聚合 min/max，输出约 max_points 个峰谷点。

        每个桶输出两个点（最小、最大，按时间排序），因此尖峰不会被漏掉。
        输出时间戳非严格递增，满足曲线与 searchsorted 的前提。
        """
        pairs = max(2, max_points // 2)
        bucket = max(2, math.ceil(count / pairs))
        x_out = np.empty(pairs * 2 + 2, dtype=np.float64)
        y_out = np.empty(pairs * 2 + 2, dtype=np.float64)
        n = 0
        seen = 0
        last = None
        b_count = 0
        b_min = b_max = 0.0
        b_min_t = b_max_t = 0.0

        def emit(min_t: float, min_v: float, max_t: float, max_v: float) -> None:
            nonlocal n
            # 两点的先后按时间排序，保证 x 升序。
            points = ((min_t, min_v), (max_t, max_v)) if min_t <= max_t else (
                (max_t, max_v), (min_t, min_v))
            for timestamp, value in points:
                x_out[n] = timestamp
                y_out[n] = value
                n += 1

        for recv_time, power_w, limit_status in cursor:
            if cancel is not None and (seen & 4095) == 0 and cancel():
                return None
            seen += 1
            timestamp = float(recv_time)
            power = float(power_w)
            last = (timestamp, power, limit_status)
            if b_count == 0:
                b_min = b_max = power
                b_min_t = b_max_t = timestamp
            else:
                if power < b_min:
                    b_min, b_min_t = power, timestamp
                if power > b_max:
                    b_max, b_max_t = power, timestamp
            b_count += 1
            if b_count >= bucket:
                emit(b_min_t, b_min, b_max_t, b_max)
                b_count = 0

        if b_count:
            emit(b_min_t, b_min, b_max_t, b_max)
        return x_out[:n], y_out[:n], last
