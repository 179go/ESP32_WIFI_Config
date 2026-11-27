"""Broker 参数输入对话框，只收集和校验输入，不执行网络连接。"""

from __future__ import annotations

from PySide6.QtWidgets import (
    QDialog, QDialogButtonBox, QFormLayout, QLineEdit, QMessageBox,
    QSpinBox, QVBoxLayout,
)

from ..models import BrokerConfig


class BrokerDialog(QDialog):
    """以模态对话框编辑 BrokerConfig，确认后由 MainWindow 交给控制器。"""

    def __init__(self, config: BrokerConfig, parent=None) -> None:
        super().__init__(parent)
        self.setWindowTitle("连接 MQTT Broker")
        self.setMinimumWidth(420)

        # 使用当前配置初始化控件，用户再次打开时不必重复输入。
        self.host = QLineEdit(config.host)
        self.port = QSpinBox()
        self.port.setRange(1, 65535)
        self.port.setValue(config.port)
        self.username = QLineEdit(config.username)
        self.password = QLineEdit(config.password)
        self.password.setEchoMode(QLineEdit.EchoMode.Password)
        self.client_id = QLineEdit(config.client_id)
        self.client_id.setPlaceholderText("留空则由客户端库生成")
        self.keepalive = QSpinBox()
        self.keepalive.setRange(5, 300)
        self.keepalive.setSuffix(" 秒")
        self.keepalive.setValue(config.keepalive)

        form = QFormLayout()
        form.addRow("主机 / IP", self.host)
        form.addRow("端口", self.port)
        form.addRow("用户名", self.username)
        form.addRow("密码", self.password)
        form.addRow("Client ID", self.client_id)
        form.addRow("Keep Alive", self.keepalive)

        buttons = QDialogButtonBox(
            QDialogButtonBox.StandardButton.Ok | QDialogButtonBox.StandardButton.Cancel
        )
        buttons.button(QDialogButtonBox.StandardButton.Ok).setText("连接")
        buttons.button(QDialogButtonBox.StandardButton.Cancel).setText("取消")
        buttons.accepted.connect(self._accept_valid)
        buttons.rejected.connect(self.reject)

        layout = QVBoxLayout(self)
        layout.addLayout(form)
        layout.addWidget(buttons)

    def _accept_valid(self) -> None:
        """地址为空时保持对话框打开，其他格式由配置层继续校验。"""
        if not self.host.text().strip():
            QMessageBox.warning(self, "配置不完整", "请输入 Broker 主机或 IP 地址")
            return
        self.accept()

    def config(self) -> BrokerConfig:
        """把当前控件值转换为独立的数据对象，UI 之外不再依赖本对话框。"""
        return BrokerConfig(
            host=self.host.text().strip(),
            port=self.port.value(),
            username=self.username.text().strip(),
            password=self.password.text(),
            client_id=self.client_id.text().strip(),
            keepalive=self.keepalive.value(),
        )
