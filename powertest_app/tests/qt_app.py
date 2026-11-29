"""测试共享的 Qt 应用实例。

统一创建 QApplication（而非 QCoreApplication），让后续需要 QWidget 的用例
（如设备表格）能与控制器/引擎用例在同一进程内共存；headless 环境走 offscreen。
"""

from __future__ import annotations

import os

os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")

from PySide6.QtWidgets import QApplication  # noqa: E402 - 需先设置平台环境变量

app = QApplication.instance() or QApplication([])