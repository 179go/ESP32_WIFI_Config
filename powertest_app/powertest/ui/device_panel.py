"""设备列表面板：同时充当图例、当前值表格和曲线可见性控制器。"""

from __future__ import annotations

from PySide6.QtCore import Qt, Signal
from PySide6.QtGui import QColor
from PySide6.QtWidgets import (
    QAbstractItemView, QGroupBox, QHBoxLayout, QHeaderView, QInputDialog,
    QMenu, QPushButton, QTableWidget, QTableWidgetItem, QVBoxLayout,
)

from ..models import DeviceState
from ..theme import OFFLINE, ONLINE, TEXT_MUTED, device_color, set_button_action


class DevicePanel(QGroupBox):
    """显示设备状态并向外发送用户选择，不直接操作曲线图元。"""

    visibility_changed = Signal(str, bool)  # device_id、是否显示曲线
    device_selected = Signal(str)           # 选中的 device_id；空字符串表示取消高亮
    device_delete_requested = Signal(list)    # 批量删除选中的实时/历史设备 ID 列表
    device_color_requested = Signal(str)    # 请求修改指定设备的曲线颜色
    device_alias_changed = Signal(str, str)  # 设备被重命名：(device_id, 新后缀名)
    all_visibility_requested = Signal(bool)  # “全部显示/全部隐藏”切换请求
    manage_devices_requested = Signal()       # 打开设备发现/添加管理窗口

    COLUMNS = ("显示", "颜色", "设备 ID", "状态", "当前功率", "上下限", "采样时间")

    def __init__(self) -> None:
        super().__init__("设备 / 图例")
        # device_id → 固定表格行，后续刷新只更新单元格，不重建整张表。
        self._rows: dict[str, int] = {}
        self._selected_device_id: str | None = None
        self._all_visible = True  # 记录“全部显示/全部隐藏”按钮的当前目标状态
        self.table = QTableWidget(0, len(self.COLUMNS))
        self.table.setHorizontalHeaderLabels(self.COLUMNS)
        self.table.setAlternatingRowColors(True)
        self.table.setSelectionBehavior(QAbstractItemView.SelectionBehavior.SelectRows)
        self.table.setSelectionMode(QAbstractItemView.SelectionMode.ExtendedSelection)
        self.table.setEditTriggers(QAbstractItemView.EditTrigger.NoEditTriggers)
        # 设备数量达到 50 台时保持表格自身滚动，不把整个窗口无限撑高。
        self.table.setVerticalScrollBarPolicy(Qt.ScrollBarPolicy.ScrollBarAsNeeded)
        self.table.setVerticalScrollMode(QAbstractItemView.ScrollMode.ScrollPerPixel)
        self.table.verticalHeader().setDefaultSectionSize(30)
        self.table.verticalHeader().setVisible(False)
        self.table.horizontalHeader().setSectionResizeMode(QHeaderView.ResizeMode.ResizeToContents)
        self.table.horizontalHeader().setSectionResizeMode(2, QHeaderView.ResizeMode.Stretch)
        self.table.horizontalHeader().setSectionResizeMode(6, QHeaderView.ResizeMode.Stretch)

        # 右键菜单：在“设备 ID”列提供重命名/删除设备。
        self.table.setContextMenuPolicy(Qt.ContextMenuPolicy.CustomContextMenu)
        self.table.customContextMenuRequested.connect(self._on_context_menu)

        # itemClicked 每次点击都会触发，因此再次点击同一设备可以取消高亮；
        # itemSelectionChanged 在重复选中同一行时不会触发，不能满足切换需求。
        self.table.itemChanged.connect(self._on_item_changed)
        self.table.itemClicked.connect(self._on_item_clicked)
        self.table.itemDoubleClicked.connect(self._on_item_double_clicked)

        self._toggle_all_button = QPushButton("全部隐藏")
        set_button_action(self._toggle_all_button, "danger")
        self._toggle_all_button.clicked.connect(self._toggle_all_visibility)
        self.manage_button = QPushButton("设备管理")
        self.manage_button.clicked.connect(self.manage_devices_requested)

        buttons = QHBoxLayout()
        buttons.addWidget(self.manage_button)
        buttons.addWidget(self._toggle_all_button)
        buttons.addStretch(1)
        layout = QVBoxLayout(self)
        layout.addLayout(buttons)
        layout.addWidget(self.table)

    @staticmethod
    def _item(text: str = "") -> QTableWidgetItem:
        """创建只读单元格，用户只能通过专用勾选框改变状态。"""
        item = QTableWidgetItem(text)
        item.setFlags(Qt.ItemFlag.ItemIsEnabled | Qt.ItemFlag.ItemIsSelectable)
        return item

    def _ensure_row(self, state: DeviceState) -> int:
        """设备首次出现时创建一行，并绑定不会随排序文本变化的 device_id。"""
        if state.device_id in self._rows:
            return self._rows[state.device_id]
        row = self.table.rowCount()
        self.table.insertRow(row)
        self._rows[state.device_id] = row

        visible = self._item()
        visible.setFlags(
            Qt.ItemFlag.ItemIsEnabled | Qt.ItemFlag.ItemIsUserCheckable |
            Qt.ItemFlag.ItemIsSelectable
        )
        visible.setCheckState(Qt.CheckState.Checked if state.visible else Qt.CheckState.Unchecked)
        visible.setData(Qt.ItemDataRole.UserRole, state.device_id)
        self.table.setItem(row, 0, visible)

        # 色块与曲线使用同一个 color_index，因此表格就是持续可见的图例。
        swatch = self._item("")
        swatch.setBackground(device_color(state.color_index, state.custom_color))
        swatch.setToolTip("双击修改该设备的曲线颜色")
        self.table.setItem(row, 1, swatch)
        for column in range(2, len(self.COLUMNS)):
            self.table.setItem(row, column, self._item())
        return row

    def refresh(self, devices: tuple[DeviceState, ...]) -> None:
        """将仓库状态同步到表格，程序更新期间屏蔽信号避免递归刷新。"""
        self.table.blockSignals(True)

        # 先移除已从仓库删除的设备，再按新行号重建映射。
        current_ids = {state.device_id for state in devices}
        removed_ids = set(self._rows) - current_ids
        if removed_ids:
            # 按行绑定的 device_id 逐行剔除：连续 removeRow 会让后续行号前移，
            # 用旧行号继续删会误删其他设备，导致被删设备残留在列表里。
            # 这里顺带按剩余行重建映射，不依赖删除前的行号。
            kept_rows: dict[str, int] = {}
            row = 0
            while row < self.table.rowCount():
                bound_id = self.table.item(row, 0).data(Qt.ItemDataRole.UserRole)
                if bound_id in removed_ids:
                    self.table.removeRow(row)
                    continue
                kept_rows[bound_id] = row
                row += 1
            self._rows = kept_rows
            if self._selected_device_id in removed_ids:
                self._selected_device_id = None

        for state in devices:
            row = self._ensure_row(state)
            self.table.item(row, 1).setBackground(
                device_color(state.color_index, state.custom_color)
            )
            self.table.item(row, 0).setCheckState(
                Qt.CheckState.Checked if state.visible else Qt.CheckState.Unchecked
            )

            # 状态同时提供图形符号和文字，不只依赖红绿颜色区分。
            online = state.online
            status_item = self.table.item(row, 3)
            if state.is_history:
                status_item.setText("◆ 历史")
                status_item.setForeground(QColor(TEXT_MUTED))
            elif online is True:
                status_item.setText("● 在线")
                status_item.setForeground(QColor(ONLINE))
            elif online is False:
                status_item.setText("○ 离线")
                status_item.setForeground(QColor(OFFLINE))
            else:
                status_item.setText("? 未知")
                status_item.setForeground(QColor(TEXT_MUTED))

            sample = state.latest
            # 设备 ID 列显示「真实ID-别名」；鼠标悬停仍能看到完整显示名。
            display = state.display_name
            id_item = self.table.item(row, 2)
            id_item.setText(display)
            if state.is_history:
                id_item.setToolTip(
                    f"历史导入设备\n来源设备 ID: {state.origin_device_id}\n"
                    "与同名实时设备使用独立曲线"
                )
            else:
                id_item.setToolTip(f"真实 ID: {state.device_id}\n右键可重命名或删除")
            self.table.item(row, 4).setText(f"{sample.power_w:.2f} W" if sample else "—")
            limit_text = {
                "normal": "正常", "high": "超过上限", "low": "低于下限"
            }.get(sample.limit_status if sample else "", "—")
            self.table.item(row, 5).setText(limit_text)
            self.table.item(row, 6).setText(
                sample.sample_time if sample and sample.sample_time else "—"
            )
        self.table.blockSignals(False)

    def clear(self) -> None:
        """清除行映射、选择状态和全部表格内容。"""
        self._rows.clear()
        self._selected_device_id = None
        self.table.setRowCount(0)

    def selected_device(self) -> str | None:
        """返回逻辑选中设备；取消高亮后不再依赖 currentRow。"""
        return self._selected_device_id

    def selected_devices(self) -> list[str]:
        """返回当前多选行，去重且保持界面顺序。"""
        result = []
        for index in self.table.selectionModel().selectedRows():
            device_id = self.table.item(index.row(), 0).data(Qt.ItemDataRole.UserRole)
            if device_id not in result:
                result.append(device_id)
        return result

    def _on_item_changed(self, item: QTableWidgetItem) -> None:
        """只有用户改变第 0 列勾选状态时才向外发送显隐事件。"""
        if item.column() != 0:
            return
        device_id = item.data(Qt.ItemDataRole.UserRole)
        self.visibility_changed.emit(device_id, item.checkState() == Qt.CheckState.Checked)

    def _on_item_clicked(self, item: QTableWidgetItem) -> None:
        """点击设备在“选中高亮”和“取消高亮”之间切换。"""
        device_id = self.table.item(item.row(), 0).data(Qt.ItemDataRole.UserRole)
        if device_id == self._selected_device_id:
            self._selected_device_id = None
            self.table.clearSelection()
            self.device_selected.emit("")
        else:
            self._selected_device_id = device_id
            self.device_selected.emit(device_id)

    def _on_item_double_clicked(self, item: QTableWidgetItem) -> None:
        """双击颜色列打开颜色选择；其他列保持原有选中行为。"""
        if item.column() == 1:
            device_id = self.table.item(item.row(), 0).data(Qt.ItemDataRole.UserRole)
            self.device_color_requested.emit(device_id)

    def _on_context_menu(self, pos) -> None:
        """右键支持单台重命名和单台/多台批量删除。"""
        item = self.table.itemAt(pos)
        if item is None or item.column() != 2:
            return
        row = item.row()
        device_id = self.table.item(row, 0).data(Qt.ItemDataRole.UserRole)
        selected = self.selected_devices()
        # 在未选中的行上右键时，先把该行作为唯一选择，符合常见桌面交互。
        if device_id not in selected:
            self.table.clearSelection()
            self.table.selectRow(row)
            selected = [device_id]

        menu = QMenu(self.table)
        rename_action = menu.addAction("重命名设备…")
        rename_action.setEnabled(len(selected) == 1)
        delete_action = menu.addAction(f"删除选中设备（{len(selected)} 台）")
        chosen = menu.exec(self.table.viewport().mapToGlobal(pos))
        if chosen is rename_action and len(selected) == 1:
            self._prompt_rename(device_id, self.table.item(row, 2).text())
        elif chosen is delete_action:
            self.device_delete_requested.emit(selected)

    def _prompt_rename(self, device_id: str, current_display: str) -> None:
        """让用户输入可读后缀名；真实 id 保持不变，仅作为固定前缀。"""
        # 已显示名去掉前缀后即为当前别名，作为编辑框初值。
        current_alias = ""
        if current_display.startswith(device_id + "-"):
            current_alias = current_display[len(device_id) + 1:]
        text, ok = QInputDialog.getText(
            self, "重命名设备",
            f"真实 ID：{device_id}\n请输入显示后缀名（留空则恢复为仅显示真实 ID）：",
            text=current_alias,
        )
        if ok:
            self.device_alias_changed.emit(device_id, text.strip())

    def _toggle_all_visibility(self) -> None:
        """在“全部显示/全部隐藏”之间切换，按钮文字始终表示下一步操作。"""
        target = not self._all_visible
        self._all_visible = target
        # 屏蔽单行信号，避免逐设备触发 visibility_changed（隐藏时每台都 flush 数据库）；
        # 统一改为发一次批量请求，由控制器一次性处理。
        self.table.blockSignals(True)
        try:
            for row in range(self.table.rowCount()):
                item = self.table.item(row, 0)
                item.setCheckState(Qt.CheckState.Checked if target else Qt.CheckState.Unchecked)
        finally:
            self.table.blockSignals(False)
        self.all_visibility_requested.emit(target)
        self._toggle_all_button.setText("全部隐藏" if target else "全部显示")
        set_button_action(
            self._toggle_all_button, "danger" if target else "success"
        )