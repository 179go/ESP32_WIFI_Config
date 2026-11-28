"""实时设备发现与管理对话框。

DeviceStore 持续通过 status 主题维护注册表；本窗口只负责展示在线/离线状态、
勾选需要加入监控的设备。删除实时设备后仍保留在注册表中，可再次添加。
"""

from __future__ import annotations

from PySide6.QtCore import Qt, Signal
from PySide6.QtWidgets import (
    QAbstractItemView, QDialog, QHBoxLayout, QLabel, QListWidget,
    QListWidgetItem, QPushButton, QVBoxLayout,
)

from ..device_store import DeviceStore


class DeviceManagementDialog(QDialog):
    """显示全部已发现设备，在线设备始终排在离线/未知设备之前。"""

    devices_added = Signal(list)

    def __init__(self, store: DeviceStore, parent=None) -> None:
        super().__init__(parent)
        self._store = store
        self.setWindowTitle("设备管理")
        self.setMinimumSize(520, 520)

        self.list = QListWidget()
        # 同时支持勾选框，以及 Ctrl/Shift 标准行多选后批量添加。
        self.list.setSelectionMode(QAbstractItemView.SelectionMode.ExtendedSelection)

        self.refresh_button = QPushButton("刷新")
        self.refresh_button.clicked.connect(self.refresh_devices)
        self.select_all_button = QPushButton("全选可添加")
        self.select_all_button.clicked.connect(lambda: self._set_all_checked(True))
        self.select_none_button = QPushButton("全不选")
        self.select_none_button.clicked.connect(lambda: self._set_all_checked(False))
        self.status_label = QLabel("")
        refresh_row = QHBoxLayout()
        refresh_row.addWidget(self.status_label)
        refresh_row.addStretch(1)
        refresh_row.addWidget(self.select_all_button)
        refresh_row.addWidget(self.select_none_button)
        refresh_row.addWidget(self.refresh_button)

        self.add_button = QPushButton("添加选中设备")
        self.add_button.setProperty("primary", True)
        self.add_button.clicked.connect(self._add_selected)
        cancel_button = QPushButton("关闭")
        cancel_button.clicked.connect(self.reject)
        action_row = QHBoxLayout()
        action_row.addStretch(1)
        action_row.addWidget(self.add_button)
        action_row.addWidget(cancel_button)

        layout = QVBoxLayout(self)
        layout.addWidget(QLabel(
            "勾选设备，或按住 Ctrl/Shift 多选行，然后批量添加。"
            "已添加设备会标注；离线设备仍保留，可在上线后添加。"
        ))
        layout.addLayout(refresh_row)
        layout.addWidget(self.list, 1)
        layout.addLayout(action_row)
        self.refresh_devices()

    def refresh_devices(self) -> None:
        """从实时注册表重新读取状态；不修改设备，也不依赖固定上线时间。"""
        self.list.clear()
        devices = self._store.discovered_devices
        online_count = 0
        for state in devices:
            if state.online is True:
                status = "● 在线"
                online_count += 1
            elif state.online is False:
                status = "○ 离线"
            else:
                status = "? 未知"
            added = "（已添加）" if state.added else ""
            item = QListWidgetItem(f"{status}  {state.display_name}{added}")
            item.setData(Qt.ItemDataRole.UserRole, state.device_id)
            item.setFlags(item.flags() | Qt.ItemFlag.ItemIsUserCheckable)
            item.setCheckState(Qt.CheckState.Unchecked)
            # 已添加设备无需重复加入，但仍在列表中显示在线/离线状态。
            if state.added:
                item.setFlags(item.flags() & ~Qt.ItemFlag.ItemIsEnabled)
            self.list.addItem(item)
        self.status_label.setText(
            f"共 {len(devices)} 台：在线 {online_count}，"
            f"离线/未知 {len(devices) - online_count}"
        )

    def _set_all_checked(self, checked: bool) -> None:
        """只批量勾选仍可添加的设备；已添加设备保持禁用。"""
        state = Qt.CheckState.Checked if checked else Qt.CheckState.Unchecked
        for index in range(self.list.count()):
            item = self.list.item(index)
            if item.flags() & Qt.ItemFlag.ItemIsEnabled:
                item.setCheckState(state)

    def _add_selected(self) -> None:
        """勾选框与行选择取并集，一次添加多台设备；空选择不关闭窗口。"""
        selected_rows = {
            index.row() for index in self.list.selectionModel().selectedRows()
        }
        device_ids = []
        for index in range(self.list.count()):
            item = self.list.item(index)
            if not (item.flags() & Qt.ItemFlag.ItemIsEnabled):
                continue
            if (index in selected_rows or
                    item.checkState() == Qt.CheckState.Checked):
                device_ids.append(item.data(Qt.ItemDataRole.UserRole))
        if not device_ids:
            self.status_label.setText("请先勾选设备，或按住 Ctrl/Shift 多选设备行。")
            return
        self.devices_added.emit(device_ids)
        self.accept()
