"""Qt 应用装配与事件循环入口。

本模块只负责“把各层对象组装起来”，不处理 MQTT 报文，也不直接更新曲线。
启动顺序：日志 → QApplication → 全局样式 → 控制器 → 主窗口 → 事件循环。
"""

from __future__ import annotations

import logging
import sys
from pathlib import Path

from PySide6.QtWidgets import QApplication

from .controller import AppController
from .logging_setup import setup_logging
from .persistence import SqliteSampleRecorder, default_db_path
from .theme import APP_STYLESHEET
from .ui.main_window import MainWindow


def _create_recorder(logger: logging.Logger) -> SqliteSampleRecorder | None:
    """创建并启动 SQLite 记录器；目录不可写时降级为不落盘，不阻止启动。

    持久化是增强功能，绝不能因为磁盘问题导致程序无法打开。
    """
    db_path: Path = default_db_path()
    recorder = SqliteSampleRecorder(db_path)
    try:
        recorder.start()
    except OSError:
        logger.exception("无法初始化数据库 %s，本次运行不落盘", db_path)
        return None
    logger.info("SQLite 数据保存到: %s", db_path)
    return recorder


def main() -> int:
    """创建桌面应用并运行到主窗口关闭，返回 Qt 事件循环退出码。"""
    # 在任何界面创建之前配置日志：控制台 + 本地按天轮转文件，并装好崩溃兜底。
    # 封装成 --windowed exe 后没有控制台，日志与未捕获异常都靠该文件记录。
    log_path = setup_logging(logging.INFO)
    _log = logging.getLogger(__name__)
    _log.info("启动 PowerTest，日志文件: %s", log_path or "（不可写，仅控制台）")

    # 持久化记录器：可选依赖，失败则返回 None，控制器按“不落盘”运行。
    recorder = _create_recorder(_log)

    # QApplication 是 Qt GUI 的全局应用对象，负责事件分发、窗口系统和主事件循环。
    # 它必须先于 QWidget/对话框等 UI 对象创建，整个进程只创建一个。
    app = QApplication(sys.argv)
    app.setApplicationName("PowerTest")
    app.setOrganizationName("PowerTest")
    app.setStyle("Fusion")
    app.setStyleSheet(APP_STYLESHEET)

    # 控制器加载配置并建立 MQTT 服务、设备仓库和信号连接。
    # MainWindow 只持有控制器引用，通过调用控制器方法表达用户意图。
    try:
        controller = AppController(recorder=recorder)
        window = MainWindow(controller)
        window.show()
        # app.exec() 会阻塞在这里，持续处理鼠标、键盘、定时器和 Qt 信号。
        # paho 网络线程通过 Qt 信号把消息送到主线程后，界面才能安全刷新。
        # 主窗口关闭且事件循环退出后，main() 返回退出码。
        return app.exec()
    finally:
        # 关闭窗口已调用 controller.shutdown()；此处兜底确保写线程一定停止。
        if recorder is not None:
            recorder.close()
