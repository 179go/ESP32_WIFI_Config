"""数据转移对话框：整库归档 / Excel 导出两种方式。

两种入口共用本对话框：
- 表到期被动转移（由主窗口在表龄超限时弹出，此时监控已暂停）；
- 用户主动点击工具栏“导出历史数据”按钮（监控不暂停，后台安全操作）。

两种转移方式以标签页呈现：
1. 归档：把整个数据库用 SQLite 在线备份导出为 .db 快照，然后清空重开；
2. Excel：按“设备 + 时间区间”导出为 xlsx，可选删除已导出的行。

耗时操作（备份/导出百万行）均在后台 QThread 执行并显示忙碌进度，绝不阻塞界面。
对话框只依赖记录器的 persistence 接口，不涉及 MQTT/曲线等业务细节。
"""

from __future__ import annotations

import logging
from datetime import datetime

from PySide6.QtCore import QDateTime, QObject, Qt, QThread, Signal
from PySide6.QtWidgets import (
    QAbstractItemView, QDateTimeEdit, QDialog, QDialogButtonBox, QFileDialog,
    QHBoxLayout, QLabel, QListWidget, QListWidgetItem, QProgressDialog,
    QPushButton, QTabWidget, QVBoxLayout, QWidget,
)

from ..persistence.recorder import RetentionStatus, SqliteSampleRecorder

_LOG = logging.getLogger(__name__)


def _format_bytes(size: int) -> str:
    """把字节数转成易读单位。"""
    value = float(size)
    for unit in ("B", "KB", "MB", "GB", "TB"):
        if value < 1024 or unit == "TB":
            return f"{value:.1f} {unit}"
        value /= 1024
    return f"{value:.1f} TB"


class _ArchiveWorker(QObject):
    """后台执行整库归档。"""

    finished = Signal(bool, str)  # (成功?, 说明文字)

    def __init__(self, recorder: SqliteSampleRecorder, target) -> None:
        super().__init__()
        self._recorder = recorder
        self._target = target

    def run(self) -> None:
        try:
            rows = self._recorder.archive_to(self._target)
            self.finished.emit(True, f"已归档 {rows:,} 行到\n{self._target}")
        except Exception as exc:  # 失败交回 UI 提示重试，不让对话框崩溃
            _LOG.exception("归档失败")
            self.finished.emit(False, f"归档失败: {exc}")


class _ExcelWorker(QObject):
    """后台执行 Excel 导出（含超限检测与已导出行删除）。"""

    finished = Signal(bool, str)

    def __init__(self, recorder, target, device_ids, start, end, delete_exported: bool) -> None:
        super().__init__()
        self._recorder = recorder
        self._target = target
        self._device_ids = device_ids
        self._start = start
        self._end = end
        self._delete = delete_exported

    def run(self) -> None:
        from ..persistence.excel_export import ExcelTooLarge

        try:
            rows = self._recorder.export_excel(
                self._target, self._device_ids, self._start, self._end,
                delete_exported=self._delete,
            )
            suffix = "，已删除对应行" if self._delete else ""
            self.finished.emit(True, f"已导出 {rows:,} 行到\n{self._target}{suffix}")
        except ExcelTooLarge as exc:
            self.finished.emit(False, str(exc))
        except Exception as exc:
            _LOG.exception("Excel 导出失败")
            self.finished.emit(False, f"导出失败: {exc}")


class TransferDialog(QDialog):
    """数据转移对话框；{expiry_mode=True} 表示表到期被动转移。"""

    def __init__(
        self,
        recorder: SqliteSampleRecorder,
        status: RetentionStatus,
        expiry_mode: bool = False,
        parent=None,
    ) -> None:
        super().__init__(parent)
        self._recorder = recorder
        self._status = status
        self._expiry_mode = expiry_mode
        self._thread: QThread | None = None
        self._worker: QObject | None = None
        self._succeeded = False

        self.setWindowTitle(
            "数据库已满保留期，请转移数据" if expiry_mode else "导出历史数据"
        )
        self.setMinimumWidth(600)

        layout = QVBoxLayout(self)
        layout.addWidget(self._build_status_label(status, expiry_mode))

        self._tabs = QTabWidget()
        self._tabs.addTab(self._build_archive_tab(), "方式一：归档整库 (.db)")
        self._tabs.addTab(self._build_excel_tab(), "方式二：导出 Excel")
        layout.addWidget(self._tabs)

        self._buttons = QDialogButtonBox()
        self._finish_button = self._buttons.addButton(
            "完成并继续" if expiry_mode else "完成",
            QDialogButtonBox.ButtonRole.AcceptRole,
        )
        self._finish_button.setEnabled(False)  # 任一方式成功前不可关闭为“完成”
        self._buttons.addButton("取消", QDialogButtonBox.ButtonRole.RejectRole)
        self._buttons.accepted.connect(self.accept)
        self._buttons.rejected.connect(self.reject)
        layout.addWidget(self._buttons)

    # ------------------------------------------------------------------ 状态信息
    def _build_status_label(self, status: RetentionStatus, expiry_mode: bool) -> QLabel:
        started = datetime.fromtimestamp(status.started_at).strftime("%Y-%m-%d %H:%M:%S")
        age_days = status.age_seconds / 86400
        head = (
            "当前测试数据表已保存满保留期。请用下列任一方式转移数据，"
            "完成后程序将恢复正常。\n\n"
            if expiry_mode
            else "转移期间监控继续运行；以下操作不会丢失正在采集的数据。\n\n"
        )
        label = QLabel(
            head
            + f"建表时刻：{started}\n"
            + f"已保存时长：约 {age_days:.1f} 天（上限 {status.retention_days} 天）\n"
            + f"累计行数：{status.sample_count:,}\n"
            + f"文件大小：{_format_bytes(status.db_size_bytes)}"
        )
        label.setWordWrap(True)
        return label

    # ------------------------------------------------------------------ 归档标签页
    def _build_archive_tab(self) -> QWidget:
        page = QWidget()
        layout = QVBoxLayout(page)
        desc = QLabel(
            "把整个数据库导出为一个 .db 快照文件（含全部设备与时间），"
            "随后清空当前表并重新计时。适合长期完整留存原始数据。"
        )
        desc.setWordWrap(True)
        self._archive_result = QLabel("")
        self._archive_result.setWordWrap(True)
        self._archive_button = QPushButton("选择位置并归档…")
        self._archive_button.setProperty("primary", True)
        self._archive_button.clicked.connect(self._choose_and_archive)
        layout.addWidget(desc)
        layout.addWidget(self._archive_button)
        layout.addWidget(self._archive_result)
        layout.addStretch(1)
        return page

    def _choose_and_archive(self) -> None:
        default_name = f"powertest_{datetime.now():%Y-%m-%d}.db"
        target, _ = QFileDialog.getSaveFileName(
            self, "选择归档位置", default_name, "SQLite 数据库 (*.db)"
        )
        if not target:
            return
        self._archive_button.setEnabled(False)
        self._archive_result.setText("正在归档，请稍候…")
        self._run_worker(
            _ArchiveWorker(self._recorder, target),
            "正在归档数据库…",
            self._on_archive_done,
        )

    def _on_archive_done(self, ok: bool, message: str) -> None:
        self._archive_result.setText(message)
        self._archive_button.setEnabled(not ok)
        if ok:
            self._archive_button.setText("重新归档到其他位置…")
        self._mark_success_if_needed(ok)

    # ------------------------------------------------------------------ Excel 标签页
    def _build_excel_tab(self) -> QWidget:
        page = QWidget()
        layout = QVBoxLayout(page)

        desc = QLabel(
            "按“设备 + 时间区间”导出为 Excel：每台设备一个工作表，"
            "功率越限（高/低）的行整行标红。单个工作表最多约 104 万行，"
            "超出会提示缩短时间范围。勾选要导出的设备："
        )
        desc.setWordWrap(True)

        # 设备多选：从数据库读取出现过的设备 id，默认全选。
        # 真实 id 存入 UserRole 用于查询/删除；列表文字用「真实ID-别名」便于识别。
        self._device_list = QListWidget()
        self._device_list.setSelectionMode(QAbstractItemView.SelectionMode.NoSelection)
        aliases = self._recorder.get_aliases()
        for device_id in self._recorder.list_device_ids():
            alias = aliases.get(device_id)
            label = f"{device_id}-{alias}" if alias else device_id
            item = QListWidgetItem(label)
            item.setData(Qt.ItemDataRole.UserRole, device_id)
            item.setFlags(item.flags() | Qt.ItemFlag.ItemIsUserCheckable)
            item.setCheckState(Qt.CheckState.Checked)
            self._device_list.addItem(item)
        select_row = QHBoxLayout()
        select_all = QPushButton("全选")
        select_none = QPushButton("全不选")
        select_all.clicked.connect(lambda: self._set_all_checked(True))
        select_none.clicked.connect(lambda: self._set_all_checked(False))
        select_row.addWidget(QLabel("设备："))
        select_row.addStretch(1)
        select_row.addWidget(select_all)
        select_row.addWidget(select_none)

        # 时间区间：默认取表中已存数据的起止。
        start_ts, end_ts = self._recorder.row_time_bounds()
        self._start_edit = self._make_datetime_edit(start_ts)
        self._end_edit = self._make_datetime_edit(end_ts)
        range_row = QHBoxLayout()
        range_row.addWidget(QLabel("起始："))
        range_row.addWidget(self._start_edit)
        range_row.addWidget(QLabel("结束："))
        range_row.addWidget(self._end_edit)

        self._delete_check_hint = QLabel("导出成功后会自动删除已导出的这些行。")
        self._excel_result = QLabel("")
        self._excel_result.setWordWrap(True)
        self._export_button = QPushButton("选择位置并导出…")
        self._export_button.setProperty("primary", True)
        self._export_button.clicked.connect(self._choose_and_export)
        if self._device_list.count() == 0:
            self._export_button.setEnabled(False)
            self._excel_result.setText("当前表中暂无数据可导出。")

        layout.addWidget(desc)
        layout.addLayout(select_row)
        layout.addWidget(self._device_list, 1)
        layout.addLayout(range_row)
        layout.addWidget(self._delete_check_hint)
        layout.addWidget(self._export_button)
        layout.addWidget(self._excel_result)
        return page

    def _make_datetime_edit(self, ts: float | None) -> QDateTimeEdit:
        """基于 unix 时间构造日期时间选择框；None 时取当前时刻。"""
        if ts is None:
            dt = QDateTime.currentDateTime()
        else:
            dt = QDateTime.fromSecsSinceEpoch(int(ts))
        edit = QDateTimeEdit(dt)
        edit.setCalendarPopup(True)
        edit.setDisplayFormat("yyyy-MM-dd HH:mm:ss")
        return edit

    def _set_all_checked(self, checked: bool) -> None:
        state = Qt.CheckState.Checked if checked else Qt.CheckState.Unchecked
        for i in range(self._device_list.count()):
            self._device_list.item(i).setCheckState(state)

    def _selected_devices(self) -> list[str]:
        # 返回真实 id（UserRole），而非带别名的显示文字，保证按真实 id 查询/删除数据。
        return [
            self._device_list.item(i).data(Qt.ItemDataRole.UserRole)
            for i in range(self._device_list.count())
            if self._device_list.item(i).checkState() == Qt.CheckState.Checked
        ]

    def _choose_and_export(self) -> None:
        devices = self._selected_devices()
        if not devices:
            self._excel_result.setText("请至少勾选一台设备。")
            return
        start_ts = self._start_edit.dateTime().toSecsSinceEpoch()
        end_ts = self._end_edit.dateTime().toSecsSinceEpoch()
        if start_ts > end_ts:
            self._excel_result.setText("起始时间不能晚于结束时间。")
            return

        default_name = f"powertest_{datetime.now():%Y-%m-%d}.xlsx"
        target, _ = QFileDialog.getSaveFileName(
            self, "选择 Excel 导出位置", default_name, "Excel 工作簿 (*.xlsx)"
        )
        if not target:
            return
        self._export_button.setEnabled(False)
        self._excel_result.setText("正在导出，请稍候…")
        self._run_worker(
            _ExcelWorker(self._recorder, target, devices, start_ts, end_ts, True),
            "正在导出 Excel…",
            self._on_excel_done,
        )

    def _on_excel_done(self, ok: bool, message: str) -> None:
        self._excel_result.setText(message)
        self._export_button.setEnabled(True)
        self._mark_success_if_needed(ok)

    # ------------------------------------------------------------------ 共用
    def _run_worker(self, worker: QObject, busy_text: str, on_done) -> None:
        """在后台线程运行 worker，显示忙碌进度，完成后关闭进度并回调。"""
        progress = QProgressDialog(busy_text, None, 0, 0, self)
        progress.setWindowTitle("请稍候")
        progress.setMinimumDuration(0)
        progress.setCancelButton(None)  # 归档/导出不可中途取消，避免半截文件
        progress.show()

        self._thread = QThread(self)
        self._worker = worker
        worker.moveToThread(self._thread)
        self._thread.started.connect(worker.run)
        worker.finished.connect(progress.close)
        worker.finished.connect(on_done)
        worker.finished.connect(self._thread.quit)
        self._thread.start()

    def _mark_success_if_needed(self, ok: bool) -> None:
        if ok:
            self._succeeded = True
            self._finish_button.setEnabled(True)

    def succeeded(self) -> bool:
        """任一转移方式是否已成功（主窗口据此决定恢复/重置）。"""
        return self._succeeded

    def closeEvent(self, event) -> None:  # noqa: N802 - Qt virtual
        """关闭时等待后台线程收尾，避免线程仍在跑而对象销毁。"""
        if self._thread is not None and self._thread.isRunning():
            self._thread.quit()
            self._thread.wait(3000)
        super().closeEvent(event)