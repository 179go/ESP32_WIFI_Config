"""订阅主题编辑对话框。

本类只维护待保存的主题列表；真正的 subscribe/unsubscribe 由控制器和
MqttService 在用户点击保存后执行。
"""

from __future__ import annotations

from PySide6.QtWidgets import (
    QDialog, QDialogButtonBox, QHBoxLayout, QLabel, QLineEdit,
    QListWidget, QMessageBox, QPushButton, QVBoxLayout,
)

from ..config_store import DEFAULT_TOPICS, normalize_topics, validate_topic_filter


class SubscriptionDialog(QDialog):
    """支持新增、删除、去重、通配符校验和恢复默认主题。"""

    def __init__(self, topics: tuple[str, ...], parent=None) -> None:
        super().__init__(parent)
        self.setWindowTitle("订阅主题管理")
        self.setMinimumSize(560, 420)

        self.list = QListWidget()
        self.list.addItems(topics)
        self.input = QLineEdit()
        self.input.setPlaceholderText("例如 power/v1/+/telemetry")
        add_button = QPushButton("新增")
        remove_button = QPushButton("删除选中")
        defaults_button = QPushButton("恢复默认订阅")
        add_button.clicked.connect(self._add)
        remove_button.clicked.connect(self._remove)
        defaults_button.clicked.connect(self._defaults)
        self.input.returnPressed.connect(self._add)

        input_row = QHBoxLayout()
        input_row.addWidget(self.input, 1)
        input_row.addWidget(add_button)
        button_row = QHBoxLayout()
        button_row.addWidget(remove_button)
        button_row.addWidget(defaults_button)
        button_row.addStretch(1)

        buttons = QDialogButtonBox(
            QDialogButtonBox.StandardButton.Save | QDialogButtonBox.StandardButton.Cancel
        )
        buttons.button(QDialogButtonBox.StandardButton.Save).setText("保存")
        buttons.button(QDialogButtonBox.StandardButton.Cancel).setText("取消")
        buttons.accepted.connect(self.accept)
        buttons.rejected.connect(self.reject)

        layout = QVBoxLayout(self)
        layout.addWidget(QLabel("订阅 QoS 固定为 0;支持 MQTT + 和 # 通配符"))
        layout.addWidget(self.list, 1)
        layout.addLayout(input_row)
        layout.addLayout(button_row)
        layout.addWidget(buttons)

    def _add(self) -> None:
        """校验后添加单个主题；重复主题不重复插入。"""
        try:
            topic = validate_topic_filter(self.input.text())
        except ValueError as exc:
            QMessageBox.warning(self, "主题无效", str(exc))
            return
        if topic not in self.topics():
            self.list.addItem(topic)
        self.input.clear()

    def _remove(self) -> None:
        """只从待保存列表移除，关闭对话框前不会影响在线订阅。"""
        for item in self.list.selectedItems():
            self.list.takeItem(self.list.row(item))

    def _defaults(self) -> None:
        """补回固件默认状态和功率主题，保留用户已有的其他主题。"""
        for topic in DEFAULT_TOPICS:
            if topic not in self.topics():
                self.list.addItem(topic)

    def accept(self) -> None:
        """保存前再次校验整个列表，全部通过才关闭对话框。"""
        try:
            normalize_topics(self.topics())
        except ValueError as exc:
            QMessageBox.warning(self, "主题无效", str(exc))
            return
        super().accept()

    def topics(self) -> list[str]:
        """按界面顺序返回主题，供控制器持久化和差量订阅。"""
        return [self.list.item(index).text() for index in range(self.list.count())]
