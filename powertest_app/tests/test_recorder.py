"""SqliteSampleRecorder 的单元测试。

全部使用临时目录，不触碰用户真实数据库；不启动 Qt，验证纯持久化行为：
建表、字段落盘、表龄判断、到期标记、整库归档后清空重开。
"""

from __future__ import annotations

import sqlite3
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from powertest.models import PowerSample
from powertest.persistence import excel_export
from powertest.persistence import recorder as recorder_mod
from powertest.persistence.recorder import SqliteSampleRecorder


class RecorderTests(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.db_path = Path(self._tmp.name) / "test.db"
        self.recorder = SqliteSampleRecorder(self.db_path, retention_days=30)
        self.recorder.start()

    def tearDown(self) -> None:
        self.recorder.close()
        self._tmp.cleanup()

    def _sample(self, dev: str, power: float, ts: float, limit: str = "normal") -> PowerSample:
        return PowerSample(dev, power, "2026-11-27T00:00:00Z", ts, limit)

    def test_schema_and_fields_persisted(self) -> None:
        for i in range(3):
            self.recorder.enqueue(self._sample("DEV-A", 10.0 + i, 1000.0 + i, "high"),
                                  recv_time=5000.0 + i)
        self.recorder.flush()

        conn = sqlite3.connect(self.db_path)
        try:
            rows = conn.execute(
                "SELECT recv_time, device_id, power_w, limit_status "
                "FROM samples ORDER BY id"
            ).fetchall()
        finally:
            conn.close()

        self.assertEqual(len(rows), 3)
        self.assertEqual(rows[0][1], "DEV-A")
        self.assertEqual(rows[0][2], 10.0)
        self.assertEqual(rows[0][3], "high")
        self.assertEqual(self.recorder.retention_status().sample_count, 3)

    def test_retention_status_not_expired_when_fresh(self) -> None:
        status = self.recorder.retention_status()
        self.assertFalse(status.expired)
        self.assertLess(status.age_seconds, 60)
        self.assertEqual(status.retention_days, 30)

    def test_retention_status_expired_when_old(self) -> None:
        # 直接把建表时刻改到 31 天前，模拟表龄超限。
        conn = sqlite3.connect(self.db_path)
        try:
            conn.execute(
                "UPDATE meta SET value=? WHERE key='table_started_at'",
                (str(0.0),),  # 1970 年，必然远超 30 天
            )
            conn.commit()
        finally:
            conn.close()

        status = self.recorder.retention_status()
        self.assertTrue(status.expired)
        self.assertGreaterEqual(status.age_seconds, 30 * 86400)

    def test_archive_copies_all_rows_then_clears(self) -> None:
        for i in range(5):
            self.recorder.enqueue(self._sample("DEV-B", float(i), 2000.0 + i),
                                  recv_time=6000.0 + i)
        self.recorder.flush()
        self.assertEqual(self.recorder.retention_status().sample_count, 5)

        archive_path = Path(self._tmp.name) / "archived.db"
        archived_rows = self.recorder.archive_to(archive_path)

        self.assertEqual(archived_rows, 5)
        self.assertTrue(archive_path.exists())

        # 归档库保留了全部历史行。
        conn = sqlite3.connect(archive_path)
        try:
            archived = conn.execute("SELECT COUNT(*) FROM samples").fetchone()[0]
        finally:
            conn.close()
        self.assertEqual(archived, 5)

        # 源库被清空并重置元数据：计行为 0，表龄重新从近 0 开始。
        fresh = self.recorder.retention_status()
        self.assertEqual(fresh.sample_count, 0)
        self.assertLess(fresh.age_seconds, 60)
        self.assertFalse(fresh.expired)

    def test_exceeds_batch_but_flush_writes_all(self) -> None:
        # 超过单批 500 条，确认 flush 后全部落盘、计数一致。
        for i in range(1200):
            self.recorder.enqueue(self._sample("DEV-C", 1.0, float(i)), recv_time=float(i))
        self.recorder.flush()
        self.assertEqual(self.recorder.retention_status().sample_count, 1200)

    def test_flush_sees_in_flight_samples(self) -> None:
        # 写线程可能已把样本取到线程本地批次（不在共享队列里）；同步 flush 必须
        # 保证返回时这些在途样本都已落盘，不能依赖 2 秒定时器。
        for i in range(50):
            self.recorder.enqueue(self._sample("DEV-D", 2.0, float(i)), recv_time=float(i))
        self.recorder.flush()
        self.assertEqual(self.recorder.retention_status().sample_count, 50)

    def test_close_is_idempotent(self) -> None:
        self.recorder.close()
        self.recorder.close()  # 第二次不应抛异常

    # ------------------------------------------------------------------ 导出
    def _seed(self, specs) -> None:
        """按 (device_id, power, recv_time) 批量灌数据并落盘。"""
        for dev, power, ts in specs:
            self.recorder.enqueue(
                self._sample(dev, power, ts), recv_time=ts
            )
        self.recorder.flush()

    def test_list_device_ids_and_bounds(self) -> None:
        self._seed([("A", 1.0, 100.0), ("B", 2.0, 200.0), ("A", 3.0, 300.0)])
        self.assertEqual(self.recorder.list_device_ids(), ["A", "B"])
        self.assertEqual(self.recorder.row_time_bounds(), (100.0, 300.0))
        self.assertEqual(self.recorder.count_export_rows(["A"], 0.0, 1000.0), 2)

    def test_export_deletes_only_selected_by_device_and_time(self) -> None:
        # A: 100/200/300, B: 150/250；只导出 A 且时间 [100, 200] -> 删 A 的 100、200。
        self._seed([
            ("A", 1.0, 100.0), ("A", 2.0, 200.0), ("A", 3.0, 300.0),
            ("B", 4.0, 150.0), ("B", 5.0, 250.0),
        ])
        out = Path(self._tmp.name) / "out.xlsx"
        written = self.recorder.export_excel(out, ["A"], 100.0, 200.0, delete_exported=True)
        self.assertEqual(written, 2)
        self.assertTrue(out.exists())

        # 只删了 A 的 100、200；A 的 300 与所有 B 都保留。
        conn = sqlite3.connect(self.db_path)
        try:
            a_rows = conn.execute(
                "SELECT recv_time FROM samples WHERE device_id='A' ORDER BY recv_time"
            ).fetchall()
            b_count = conn.execute(
                "SELECT COUNT(*) FROM samples WHERE device_id='B'"
            ).fetchone()[0]
        finally:
            conn.close()
        self.assertEqual([r[0] for r in a_rows], [300.0])
        self.assertEqual(b_count, 2)
        self.assertEqual(self.recorder.retention_status().sample_count, 3)

    def test_export_without_delete_keeps_all(self) -> None:
        self._seed([("A", 1.0, 100.0), ("A", 2.0, 200.0)])
        out = Path(self._tmp.name) / "keep.xlsx"
        written = self.recorder.export_excel(out, ["A"], 0.0, 1000.0, delete_exported=False)
        self.assertEqual(written, 2)
        self.assertEqual(self.recorder.retention_status().sample_count, 2)

    def test_export_over_row_limit_raises_without_deleting(self) -> None:
        # 把单 sheet 上限临时调小到 3，灌 5 行触发超限；断言抛错且数据未删。
        self._seed([("A", float(i), float(i)) for i in range(5)])
        out = Path(self._tmp.name) / "big.xlsx"
        with mock.patch.object(recorder_mod, "EXCEL_MAX_DATA_ROWS", 3):
            with self.assertRaises(excel_export.ExcelTooLarge):
                self.recorder.export_excel(out, ["A"], 0.0, 10000.0, delete_exported=True)
        # 超限时既没有生成文件，也没有删除任何数据。
        self.assertFalse(out.exists())
        self.assertEqual(self.recorder.retention_status().sample_count, 5)

    def test_export_one_sheet_per_device_with_red_over_limit_rows(self) -> None:
        # 两台设备各一 sheet，sheet 名即设备 id；越限行整行标红。
        self._seed([
            ("A", 1.0, 100.0), ("A", 2.0, 200.0),
            ("B", 3.0, 300.0),
        ])
        # 覆盖 A 的一条越限行与一条正常行，验证着色差异。
        self.recorder.enqueue(self._sample("A", 9.0, 150.0, limit="high"), recv_time=150.0)
        self.recorder.flush()

        out = Path(self._tmp.name) / "per_device.xlsx"
        written = self.recorder.export_excel(
            out, ["A", "B"], 0.0, 10000.0, delete_exported=False
        )
        self.assertEqual(written, 4)

        from openpyxl import load_workbook
        wb = load_workbook(out)
        self.assertEqual(sorted(wb.sheetnames), ["A", "B"])

        sheet_a = wb["A"]
        # 表头 + 3 行 A；列顺序：接收时间 / 功率 / 限值状态。
        self.assertEqual(sheet_a.max_row, 4)
        self.assertEqual([c.value for c in sheet_a[1]], list(excel_export.EXCEL_HEADERS))
        # 越限行（功率 9.0）应为红色实心填充，正常行不着色。
        fill_by_power = {}
        for row in sheet_a.iter_rows(min_row=2):
            power = row[1].value
            cell_fill = row[0].fill
            fill_by_power[power] = (
                cell_fill.fill_type,
                (cell_fill.fgColor.rgb or ""),
            )
        self.assertEqual(fill_by_power[9.0][0], "solid")
        self.assertIn("FFC7CE", fill_by_power[9.0][1])
        self.assertIsNone(fill_by_power[1.0][0])
        wb.close()

    def test_export_empty_device_selection_is_noop(self) -> None:
        self._seed([("A", 1.0, 100.0)])
        out = Path(self._tmp.name) / "none.xlsx"
        self.assertEqual(self.recorder.export_excel(out, [], 0.0, 1000.0), 0)
        self.assertFalse(out.exists())

    def test_alias_persisted_and_reloadable(self) -> None:
        self._seed([("A", 1.0, 100.0)])
        self.recorder.set_alias("A", "  一号机  ")  # 前后空格应被裁掉
        self.assertEqual(self.recorder.get_aliases().get("A"), "一号机")
        self.recorder.set_alias("A", "改个名")
        self.assertEqual(self.recorder.get_aliases().get("A"), "改个名")
        self.recorder.set_alias("A", "")  # 空别名 = 清除
        self.assertNotIn("A", self.recorder.get_aliases())

    def test_alias_used_as_excel_sheet_title(self) -> None:
        # 别名只影响 Excel 的工作表名/显示，不改 samples 表里的真实 device_id。
        self._seed([("A", 1.0, 100.0), ("A", 2.0, 200.0)])
        self.recorder.set_alias("A", "一号机")
        # 真实 id 未变，仍可按 A 查到数据。
        self.assertEqual(self.recorder.list_device_ids(), ["A"])

        out = Path(self._tmp.name) / "alias.xlsx"
        written = self.recorder.export_excel(out, ["A"], 0.0, 10000.0, delete_exported=False)
        self.assertEqual(written, 2)

        from openpyxl import load_workbook
        wb = load_workbook(out)
        self.assertEqual(wb.sheetnames, ["A-一号机"])
        wb.close()

    def test_legacy_six_column_table_is_migrated(self) -> None:
        # 手工建一个旧版 6 列库并插入一行，再让记录器打开，应迁移为 4 列且保留数据。
        legacy = Path(self._tmp.name) / "legacy.db"
        conn = sqlite3.connect(legacy)
        try:
            conn.executescript(
                """
                CREATE TABLE samples (
                    id INTEGER PRIMARY KEY AUTOINCREMENT,
                    recv_time REAL NOT NULL,
                    device_id TEXT NOT NULL,
                    power_w REAL NOT NULL,
                    limit_status TEXT NOT NULL,
                    sample_time TEXT,
                    sample_timestamp REAL NOT NULL
                );
                INSERT INTO samples
                    (recv_time, device_id, power_w, limit_status, sample_time, sample_timestamp)
                    VALUES (123.0, 'OLD', 5.0, 'high', '2026-01-01T00:00:00Z', 123.0);
                """
            )
            conn.commit()
        finally:
            conn.close()

        rec = SqliteSampleRecorder(legacy, retention_days=30)
        rec.start()
        try:
            check = sqlite3.connect(legacy)
            try:
                columns = {
                    row[1] for row in check.execute("PRAGMA table_info(samples)")
                }
                only = check.execute(
                    "SELECT device_id, power_w, limit_status FROM samples"
                ).fetchone()
            finally:
                check.close()
            self.assertEqual(
                columns, {"id", "recv_time", "device_id", "power_w", "limit_status"}
            )
            self.assertEqual(only, ("OLD", 5.0, "high"))
        finally:
            rec.close()


if __name__ == "__main__":
    unittest.main()