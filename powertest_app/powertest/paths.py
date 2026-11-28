"""程序目录解析。

集中定义“程序根目录 / 数据目录 / 日志目录”，供日志与 SQLite 持久化等模块共用，
避免每个模块各自推算路径而在打包成 exe 后出现分歧。

约定：
- 冻结程序（PyInstaller 等 sys.frozen）：根目录 = exe 所在目录。
- 源码运行：根目录 = powertest_app/（本文件上两级）。

外发 exe 时若安装目录只读，这些目录会创建失败；调用方需自行降级处理
（日志已降级为仅控制台，数据库由调用方决定是否禁用）。
"""

from __future__ import annotations

import sys
from pathlib import Path


def app_dir() -> Path:
    """返回程序所在目录：冻结时为 exe 同目录，否则为项目根（powertest_app）。"""
    if getattr(sys, "frozen", False):
        return Path(sys.executable).resolve().parent
    # 本文件位于 powertest_app/powertest/paths.py，上两级即 powertest_app。
    return Path(__file__).resolve().parent.parent


def data_directory() -> Path:
    """SQLite 数据库等业务数据目录。"""
    return app_dir() / "data"


def log_directory() -> Path:
    """日志文件目录。"""
    return app_dir() / "logs"


def default_db_path() -> Path:
    """默认 SQLite 数据库文件路径。"""
    return data_directory() / "powertest.db"