"""共享界面样式和曲线视觉参数。

颜色集中管理，DevicePanel 的色块和 PowerChart 的画笔调用同一组函数。
所有曲线统一使用实线；颜色索引不因筛选、隐藏或刷新而变化。
"""

from PySide6.QtGui import QColor

SURFACE = "#fcfcfb"
PAGE = "#f4f5f2"
TEXT_PRIMARY = "#0b0b0b"
TEXT_SECONDARY = "#52514e"
TEXT_MUTED = "#898781"
GRID = "#e1e0d9"
BORDER = "#c3c2b7"
ONLINE = "#0ca30c"
OFFLINE = "#d03b3b"
ACCENT = "#2a78d6"

SERIES_COLORS = (
    "#2a78d6", "#eb6834", "#1baf7a", "#eda100",
    "#e87ba4", "#008300", "#6250d6", "#e34948",
)


def series_color(index: int) -> QColor:
    """按设备首次出现顺序选择默认颜色，超过 8 台后固定复用。"""
    return QColor(SERIES_COLORS[index % len(SERIES_COLORS)])


def device_color(index: int, custom_color: str | None = None) -> QColor:
    """优先使用用户自定义颜色，否则回退到设备固定索引对应的默认色。"""
    if custom_color and QColor(custom_color).isValid():
        return QColor(custom_color)
    return series_color(index)


def set_button_action(button, action: str) -> None:
    """设置切换按钮的动作颜色：success=连接/开始，danger=断开/停止/隐藏。"""
    button.setProperty("action", action)
    # Qt 动态属性变化后需要重新计算 QSS，否则文字变了但颜色可能不变。
    button.style().unpolish(button)
    button.style().polish(button)


APP_STYLESHEET = f"""
QWidget {{
    background: {PAGE};
    color: {TEXT_PRIMARY};
    font-family: "Segoe UI", "Microsoft YaHei", sans-serif;
    font-size: 13px;
}}
QMainWindow, QDialog {{ background: {PAGE}; }}
QGroupBox {{
    background: {SURFACE};
    border: 1px solid {GRID};
    border-radius: 8px;
    margin-top: 12px;
    padding: 12px 8px 8px 8px;
    font-weight: 600;
}}
QGroupBox::title {{
    subcontrol-origin: margin;
    left: 10px;
    padding: 0 5px;
}}
QPushButton {{
    background: {SURFACE};
    border: 1px solid {BORDER};
    border-radius: 6px;
    padding: 7px 12px;
}}
QPushButton:hover {{ border-color: {ACCENT}; }}
QPushButton:pressed {{ background: #e8eef8; }}
QPushButton:disabled {{ color: {TEXT_MUTED}; background: #eeeeeb; }}
QPushButton[primary="true"] {{
    background: {ACCENT};
    color: white;
    border-color: {ACCENT};
    font-weight: 600;
}}
QPushButton[action="success"] {{
    background: {ONLINE};
    color: white;
    border-color: {ONLINE};
    font-weight: 600;
}}
QPushButton[action="danger"] {{
    background: {OFFLINE};
    color: white;
    border-color: {OFFLINE};
    font-weight: 600;
}}
QPushButton[action="success"]:hover, QPushButton[action="danger"]:hover {{
    border-color: {TEXT_PRIMARY};
}}
QLineEdit, QSpinBox, QComboBox {{
    background: {SURFACE};
    border: 1px solid {BORDER};
    border-radius: 5px;
    padding: 6px 8px;
    selection-background-color: #b7d3f6;
}}
QLineEdit:focus, QSpinBox:focus, QComboBox:focus {{ border-color: {ACCENT}; }}
QTableWidget, QListWidget {{
    background: {SURFACE};
    alternate-background-color: #f5f5f2;
    border: 1px solid {GRID};
    border-radius: 5px;
    gridline-color: {GRID};
    selection-background-color: #dce9fa;
    selection-color: {TEXT_PRIMARY};
}}
QHeaderView::section {{
    background: #f0f0ec;
    color: {TEXT_SECONDARY};
    border: none;
    border-bottom: 1px solid {GRID};
    padding: 7px 4px;
    font-weight: 600;
}}
QStatusBar {{ background: {SURFACE}; color: {TEXT_SECONDARY}; }}
QToolTip {{
    background: {SURFACE};
    color: {TEXT_PRIMARY};
    border: 1px solid {BORDER};
    padding: 6px;
}}
"""
