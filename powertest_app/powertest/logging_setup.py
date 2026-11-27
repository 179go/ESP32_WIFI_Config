"""全局日志与未捕获异常兜底。

把日志同时写到控制台（仅开发时有控制台）和本地文件，文件放在程序同目录的
``logs/`` 下，按天轮转、保留 7 天。封装成 --windowed exe 后没有控制台，
sys.stderr 为 None，此时只写文件；未捕获异常（主线程与工作线程）也会被记录，
避免外发版本“闪退无痕迹”。

文件位置：
- 冻结程序（PyInstaller 等）：exe 所在目录/logs/
- 源码运行：powertest_app/logs/
"""

from __future__ import annotations

import logging
import logging.handlers
import sys
import threading
from pathlib import Path

_LOG_FORMAT = "%(asctime)s %(levelname)s %(name)s: %(message)s"
_LOG_DATE_FORMAT = "%Y-%m-%d %H:%M:%S"
_BACKUP_DAYS = 7
_LOG_FILENAME = "powertest.log"


def _app_dir() -> Path:
    """返回程序所在目录：冻结时为 exe 同目录，否则为项目根（powertest_app）。"""
    if getattr(sys, "frozen", False):
        return Path(sys.executable).resolve().parent
    # 本文件位于 powertest_app/powertest/logging_setup.py，上两级即 powertest_app。
    return Path(__file__).resolve().parent.parent


def log_directory() -> Path:
    """日志目录；集中在此定义，便于 UI 或帮助文档引用同一路径。"""
    return _app_dir() / "logs"


def _install_exception_hooks() -> None:
    """把主线程和工作线程的未捕获异常写入日志。

    --windowed exe 没有控制台，默认的异常打印会丢失；这里统一落盘，
    并保留原始 sys.excepthook 行为之外的最小化处理。
    """
    logger = logging.getLogger("powertest.crash")

    def handle_exception(exc_type, exc_value, exc_tb) -> None:
        if issubclass(exc_type, KeyboardInterrupt):
            sys.__excepthook__(exc_type, exc_value, exc_tb)
            return
        logger.critical("未捕获异常", exc_info=(exc_type, exc_value, exc_tb))

    def handle_thread_exception(args: threading.ExceptHookArgs) -> None:
        if args.exc_type is not None and issubclass(args.exc_type, SystemExit):
            return
        logger.critical(
            "线程未捕获异常 (thread=%s)",
            args.thread.name if args.thread else "?",
            exc_info=(args.exc_type, args.exc_value, args.exc_traceback),
        )

    sys.excepthook = handle_exception
    threading.excepthook = handle_thread_exception


def setup_logging(level: int = logging.INFO) -> Path | None:
    """配置根日志：控制台（如有）+ 按天轮转文件。返回日志文件路径。

    重复调用安全：已配置过文件 handler 则直接返回其路径，避免重复输出。
    文件目录不可写时降级为仅控制台/无文件，不阻止程序启动。
    """
    root = logging.getLogger()
    root.setLevel(level)
    formatter = logging.Formatter(_LOG_FORMAT, datefmt=_LOG_DATE_FORMAT)

    # 控制台 handler：仅当存在真实控制台（开发运行）时添加。
    if sys.stderr is not None and not any(
        isinstance(h, logging.StreamHandler)
        and not isinstance(h, logging.FileHandler)
        for h in root.handlers
    ):
        stream = logging.StreamHandler(sys.stderr)
        stream.setFormatter(formatter)
        root.addHandler(stream)

    log_path = log_directory() / _LOG_FILENAME
    for handler in root.handlers:
        if isinstance(handler, logging.FileHandler):
            return Path(handler.baseFilename)

    try:
        log_path.parent.mkdir(parents=True, exist_ok=True)
        file_handler = logging.handlers.TimedRotatingFileHandler(
            filename=log_path,
            when="midnight",
            backupCount=_BACKUP_DAYS,
            encoding="utf-8",
            delay=True,
        )
        file_handler.setFormatter(formatter)
        root.addHandler(file_handler)
        resolved = log_path
    except OSError as exc:
        logging.getLogger(__name__).warning(
            "无法创建日志文件 %s: %s；仅输出到控制台", log_path, exc
        )
        resolved = None

    _install_exception_hooks()
    return resolved