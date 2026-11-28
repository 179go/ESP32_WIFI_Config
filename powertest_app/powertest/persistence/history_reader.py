"""只读历史 SQLite 数据访问。

与实时 SqliteSampleRecorder 完全分离：不启动写线程、不修改源数据库、不执行
归档或删除。仅负责设备/别名/时间范围查询，以及按用户选择读取功率样本。
"""

from __future__ import annotations

import sqlite3
from dataclasses import dataclass
from datetime import datetime, timezone
from pathlib import Path
from typing import Sequence

from ..models import PowerSample


@dataclass(frozen=True, slots=True)
class HistoryDeviceInfo:
    device_id: str
    alias: str | None
    first_time: float
    last_time: float
    sample_count: int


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
    ) -> dict[str, list[PowerSample]]:
        """读取指定设备和闭区间 [start, end]，按接收时间排序。"""
        if not device_ids:
            return {}
        conn = self._connect()
        try:
            result: dict[str, list[PowerSample]] = {}
            for device_id in device_ids:
                rows = conn.execute(
                    "SELECT recv_time, power_w, limit_status FROM samples "
                    "WHERE device_id=? AND recv_time>=? AND recv_time<=? "
                    "ORDER BY recv_time, id",
                    (device_id, start, end),
                )
                samples = []
                for recv_time, power_w, limit_status in rows:
                    timestamp = float(recv_time)
                    sample_time = datetime.fromtimestamp(
                        timestamp, timezone.utc
                    ).isoformat(timespec="milliseconds").replace("+00:00", "Z")
                    samples.append(PowerSample(
                        device_id=device_id,
                        power_w=float(power_w),
                        sample_time=sample_time,
                        timestamp=timestamp,
                        limit_status=str(limit_status),
                    ))
                result[device_id] = samples
            return result
        finally:
            conn.close()
