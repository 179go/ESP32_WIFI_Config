"""历史数据库导入对话框。

只负责选择文件、设备、别名和时间范围；实际 SQLite 读取在 QThread 中执行。
读取结果通过 samples_ready 信号交给 MainWindow/Controller，不在本类修改设备仓库。
"""

from __future__ import annotations

from pathlib import Path

from PySide6.QtCore import QDateTime, QObject, Qt, QThread, Signal
from PySide6.QtWidgets import (
    QAbstractItemView, QDateTimeEdit, QDialog, QFileDialog, QHBoxLayout,
    QLabel, QLineEdit, QListWidget, QListWidgetItem, QProgressDialog,
    QPushButton, QVBoxLayout,
)

from ..history_lod import OVERVIEW_POINTS
from ..paths import default_db_path
from ..persistence.history_reader import HistoryDatabaseReader, HistoryDeviceInfo


class _ImportWorker(QObject):
    finished = Signal(bool, object)

    def __init__(self, path: Path, device_ids: list[str], start: float, end: float,
                 aliases: dict[str, str]) -> None:
        super().__init__()
        self._path = path
        self._device_ids = device_ids
        self._start = start
        self._end = end
        self._aliases = aliases

    def run(self) -> None:
        try:
            # 只读概览：内存与源库行数无关；放大细节由 HistoryLodEngine 按需回查。
            samples = HistoryDatabaseReader(self._path).read_samples(
                self._device_ids, self._start, self._end,
                max_points=OVERVIEW_POINTS,
            )
            self.finished.emit(True, {
                "samples": samples,
                "aliases": self._aliases,
                "db_path": str(self._path),
            })
        except Exception as exc:
            self.finished.emit(False, str(exc))


class HistoryImportDialog(QDialog):
    """选择历史 .db、设备和时间范围，并在后台读取。"""

    samples_ready = Signal(object)  # {samples: dict[str, list[PowerSample]], aliases: dict}

    def __init__(self, db_path: Path | None = None, parent=None) -> None:
        super().__init__(parent)
        self.setWindowTitle("导入历史数据")
        self.setMinimumSize(680, 560)
        self._infos: list[HistoryDeviceInfo] = []
        self._thread: QThread | None = None
        self._worker: _ImportWorker | None = None

        # 默认就是当前实时记录器正在使用的数据库位置，用户可另行浏览。
        self.path_edit = QLineEdit(str(db_path or default_db_path()))
        browse = QPushButton("浏览…")
        browse.clicked.connect(self._browse)
        reload_button = QPushButton("重新读取")
        reload_button.clicked.connect(self._load_devices)
        path_row = QHBoxLayout()
        path_row.addWidget(self.path_edit, 1)
        path_row.addWidget(browse)
        path_row.addWidget(reload_button)

        self.device_list = QListWidget()
        self.device_list.setSelectionMode(QAbstractItemView.SelectionMode.NoSelection)
        self.device_list.itemChanged.connect(self._sync_time_range)
        all_button = QPushButton("全选")
        none_button = QPushButton("全不选")
        all_button.clicked.connect(lambda: self._set_all_checked(True))
        none_button.clicked.connect(lambda: self._set_all_checked(False))
        selection_row = QHBoxLayout()
        selection_row.addWidget(QLabel("选择设备（保留数据库中的重命名）："))
        selection_row.addStretch(1)
        selection_row.addWidget(all_button)
        selection_row.addWidget(none_button)

        self.start_edit = self._make_datetime_edit(None)
        self.end_edit = self._make_datetime_edit(None)
        time_row = QHBoxLayout()
        time_row.addWidget(QLabel("起始："))
        time_row.addWidget(self.start_edit)
        time_row.addWidget(QLabel("结束："))
        time_row.addWidget(self.end_edit)

        self.status_label = QLabel("")
        self.status_label.setWordWrap(True)
        self.import_button = QPushButton("导入")
        self.import_button.setProperty("primary", True)
        self.import_button.clicked.connect(self._start_import)
        cancel_button = QPushButton("取消")
        cancel_button.clicked.connect(self.reject)
        action_row = QHBoxLayout()
        action_row.addStretch(1)
        action_row.addWidget(self.import_button)
        action_row.addWidget(cancel_button)

        layout = QVBoxLayout(self)
        layout.addWidget(QLabel("历史数据库文件（只读，不会修改源库）："))
        layout.addLayout(path_row)
        layout.addLayout(selection_row)
        layout.addWidget(self.device_list, 1)
        layout.addLayout(time_row)
        layout.addWidget(self.status_label)
        layout.addLayout(action_row)
        self._load_devices()

    @staticmethod
    def _make_datetime_edit(timestamp: float | None) -> QDateTimeEdit:
        value = (QDateTime.currentDateTime() if timestamp is None else
                 QDateTime.fromSecsSinceEpoch(int(timestamp)))
        edit = QDateTimeEdit(value)
        edit.setCalendarPopup(True)
        edit.setDisplayFormat("yyyy-MM-dd HH:mm:ss")
        return edit

    def _browse(self) -> None:
        target, _ = QFileDialog.getOpenFileName(
            self, "选择历史数据库", self.path_edit.text(),
            "SQLite 数据库 (*.db *.sqlite *.sqlite3);;所有文件 (*)",
        )
        if target:
            self.path_edit.setText(target)
            self._load_devices()

    def _load_devices(self) -> None:
        """读取设备元数据；真正的大量样本读取仍在后台线程执行。"""
        self.device_list.blockSignals(True)
        self.device_list.clear()
        self._infos = []
        try:
            self._infos = HistoryDatabaseReader(Path(self.path_edit.text())).read_devices()
        except Exception as exc:
            self.status_label.setText(str(exc))
            self.import_button.setEnabled(False)
            self.device_list.blockSignals(False)
            return

        for info in self._infos:
            display = f"{info.device_id}-{info.alias}" if info.alias else info.device_id
            item = QListWidgetItem(
                f"{display}    ({info.sample_count:,} 条)"
            )
            item.setData(Qt.ItemDataRole.UserRole, info.device_id)
            item.setFlags(item.flags() | Qt.ItemFlag.ItemIsUserCheckable)
            item.setCheckState(Qt.CheckState.Checked)
            self.device_list.addItem(item)
        self.device_list.blockSignals(False)
        self.import_button.setEnabled(bool(self._infos))
        self.status_label.setText(
            f"发现 {len(self._infos)} 台设备" if self._infos else "数据库中暂无样本"
        )
        self._sync_time_range()

    def _selected_infos(self) -> list[HistoryDeviceInfo]:
        selected_ids = set(self._selected_device_ids())
        return [info for info in self._infos if info.device_id in selected_ids]

    def _selected_device_ids(self) -> list[str]:
        return [
            self.device_list.item(i).data(Qt.ItemDataRole.UserRole)
            for i in range(self.device_list.count())
            if self.device_list.item(i).checkState() == Qt.CheckState.Checked
        ]

    def _set_all_checked(self, checked: bool) -> None:
        for i in range(self.device_list.count()):
            self.device_list.item(i).setCheckState(
                Qt.CheckState.Checked if checked else Qt.CheckState.Unchecked
            )
        self._sync_time_range()

    def _sync_time_range(self, *args) -> None:
        del args
        selected = self._selected_infos()
        if not selected:
            return
        start = min(info.first_time for info in selected)
        end = max(info.last_time for info in selected)
        self.start_edit.setDateTime(QDateTime.fromSecsSinceEpoch(int(start)))
        self.end_edit.setDateTime(QDateTime.fromSecsSinceEpoch(int(end)))

    def _start_import(self) -> None:
        device_ids = self._selected_device_ids()
        if not device_ids:
            self.status_label.setText("请至少选择一台设备。")
            return
        start = self.start_edit.dateTime().toSecsSinceEpoch()
        end = self.end_edit.dateTime().toSecsSinceEpoch()
        if start > end:
            self.status_label.setText("起始时间不能晚于结束时间。")
            return

        aliases = {
            info.device_id: info.alias
            for info in self._infos if info.alias and info.device_id in device_ids
        }
        self.import_button.setEnabled(False)
        self.status_label.setText("正在读取历史样本…")
        progress = QProgressDialog("正在读取历史数据库…", None, 0, 0, self)
        progress.setWindowTitle("请稍候")
        progress.setMinimumDuration(0)
        progress.setCancelButton(None)
        progress.show()

        self._thread = QThread(self)
        self._worker = _ImportWorker(
            Path(self.path_edit.text()), device_ids, start, end, aliases
        )
        self._worker.moveToThread(self._thread)
        self._thread.started.connect(self._worker.run)
        self._worker.finished.connect(progress.close)
        self._worker.finished.connect(self._on_import_done)
        self._worker.finished.connect(self._thread.quit)
        self._thread.start()

    def _on_import_done(self, ok: bool, payload: object) -> None:
        self.import_button.setEnabled(True)
        if not ok:
            self.status_label.setText(f"导入失败：{payload}")
            return
        # 先在主线程交给控制器创建独立历史设备，再关闭对话框。
        self.samples_ready.emit(payload)
        self.accept()

    def closeEvent(self, event) -> None:  # noqa: N802 - Qt virtual method
        if self._thread is not None and self._thread.isRunning():
            self._thread.quit()
            self._thread.wait(3000)
        super().closeEvent(event)
