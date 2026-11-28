"""SQLite 采样持久化子包。

对外只暴露记录器、保留状态与相关工具；上层不应直接 import recorder.py 内部实现。
"""

from __future__ import annotations

from ..paths import default_db_path
from .recorder import (
    DEFAULT_RETENTION_DAYS,
    EXCEL_MAX_DATA_ROWS,
    RetentionStatus,
    SqliteSampleRecorder,
)

__all__ = [
    "DEFAULT_RETENTION_DAYS",
    "EXCEL_MAX_DATA_ROWS",
    "RetentionStatus",
    "SqliteSampleRecorder",
    "default_db_path",
]