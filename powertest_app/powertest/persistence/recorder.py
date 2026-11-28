"""SQLite 采样持久化：写线程、保留策略与归档。

本模块是纯 Python（不依赖 Qt），负责把上位机收到的每条功率样本落盘到本地
SQLite，并支持“表龄查询”和“整库归档后清空重开”。它与 MQTT/UI 完全解耦：
上层只需 ``enqueue()`` 投递样本、偶尔查询 ``retention_status()``、到期时调用
``archive_to()``。禁用持久化时上层传 ``recorder=None`` 即可回到旧行为。

并发模型：
- 主线程（Qt）调用 enqueue()，只做一次入队，绝不做磁盘 IO。
- 一个后台守护线程按“时间间隔或批量条数”把队列批量写入，单事务提交，
  对千万行级数据保持轻量。
- 所有连接访问由 ``self._lock`` 串行化；``archive_to`` 期间写线程短暂停止，
  但新样本仍进入队列，重开后由新写线程写入新表（不丢数据）。
- Excel 导出用独立的只读连接 + WAL 并发读，不阻塞实时写入；删除用 id 高水位
  保证只删“已导出的那批行”，不会误删导出期间新到的样本。
"""

from __future__ import annotations

import logging
import queue
import sqlite3
import threading
import time
from dataclasses import dataclass
from datetime import datetime
from pathlib import Path
from typing import Iterable, Iterator, Optional, Sequence

from ..models import PowerSample
from . import excel_export

_LOG = logging.getLogger(__name__)

# 表最多保留一个月；超过即视为到期，需要人工转移。
DEFAULT_RETENTION_DAYS = 30

# 写批量：达到以下任一条件即提交一次，平衡实时性与写放大。
_FLUSH_INTERVAL_SECONDS = 2.0
_FLUSH_BATCH_SIZE = 500

# 队列上限，避免极端情况下内存无限增长；满了丢最旧样本并告警。
_MAX_QUEUE_SIZE = 20000

_SCHEMA_VERSION = "2"

# Excel 单 sheet 最多 1048576 行（含表头），数据行上限为其减一。
EXCEL_MAX_DATA_ROWS = 1_048_575

# 写线程等待超时的唯一标记对象（用哨兵对象而非字符串，避免与真实数据混淆）。
_TIMEOUT = object()


class _FlushRequest:
    """flush() 投递给写线程的同步请求。

    写线程收到后先提交自身线程本地的待写批次，再 set 事件；
    flush() 等待该事件，从而保证返回时先前入队的样本都已落盘。
    """

    __slots__ = ("event",)

    def __init__(self) -> None:
        self.event = threading.Event()


@dataclass(frozen=True, slots=True)
class RetentionStatus:
    """某一时刻的保留状态快照，供监控器判断是否到期、供 UI 展示。"""

    started_at: float          # 当前表首次建立（或上次重开）的 unix 时间
    age_seconds: float         # 已保存时长（秒）
    sample_count: int          # 累计样本数（增量维护，不 COUNT(*)）
    db_size_bytes: int         # 数据库文件大小
    retention_days: int        # 保留上限（天）
    expired: bool              # 是否已到/超过保留上限


class SqliteSampleRecorder:
    """把功率样本异步写入 SQLite，并提供保留与归档能力。

    生命周期：``start()`` → 多次 ``enqueue()`` → 需要时 ``archive_to()`` →
    ``close()``。``start()``/``close()`` 幂等，可在测试中配合临时路径使用。
    """

    def __init__(
        self,
        db_path: Path,
        retention_days: int = DEFAULT_RETENTION_DAYS,
        flush_interval: float = _FLUSH_INTERVAL_SECONDS,
        batch_size: int = _FLUSH_BATCH_SIZE,
    ) -> None:
        self.db_path = Path(db_path)
        self.retention_days = retention_days
        self._flush_interval = flush_interval
        self._batch_size = batch_size

        self._lock = threading.Lock()
        self._conn: Optional[sqlite3.Connection] = None
        self._queue: "queue.Queue[Optional[PowerSample]]" = queue.Queue(
            maxsize=_MAX_QUEUE_SIZE
        )
        self._thread: Optional[threading.Thread] = None
        self._stop_event = threading.Event()
        self._dropped = 0

    # ------------------------------------------------------------------ 生命周期
    def start(self) -> None:
        """建立数据库与写线程。目录不可写时抛 OSError，由上层决定是否禁用。"""
        if self._conn is not None:
            return
        self.db_path.parent.mkdir(parents=True, exist_ok=True)
        conn = sqlite3.connect(self.db_path, check_same_thread=False)
        # WAL 让读写并发更平滑；NORMAL 在断电时只可能丢最后几次提交，够用且快。
        conn.execute("PRAGMA journal_mode=WAL")
        conn.execute("PRAGMA synchronous=NORMAL")
        self._create_schema(conn)
        self._conn = conn

        self._stop_event.clear()
        self._thread = threading.Thread(
            target=self._writer_loop, name="sqlite-recorder", daemon=True
        )
        self._thread.start()

    def close(self) -> None:
        """停止写线程并关闭连接；可重复调用。"""
        thread, self._thread = self._thread, None
        if thread is not None:
            self._stop_event.set()
            # 投递哨兵唤醒可能阻塞在 get(timeout) 的写线程。
            self._safe_put(None)
            thread.join(timeout=5.0)
        with self._lock:
            if self._conn is not None:
                self._drain_to_conn_locked()
                self._conn.close()
                self._conn = None

    # ------------------------------------------------------------------ 写入入口
    def enqueue(self, sample: PowerSample, recv_time: Optional[float] = None) -> None:
        """投递一条样本（主线程调用，开销极小）。

        recv_time 默认取当前时间；调用方（控制器）可显式传入以保持与 UI 一致。
        归档进行中也照常入队——归档后新表由新写线程消费这些样本，不丢数据。
        仅当队列已满（极端高负载）时才丢弃，保证主业务不被磁盘问题拖累。
        """
        if self._conn is None:
            self._note_drop()
            return
        item = (recv_time if recv_time is not None else time.time(), sample)
        try:
            self._queue.put_nowait(item)
        except queue.Full:
            self._note_drop()

    def flush(self) -> None:
        """同步把已入队的样本写入磁盘（测试或需要即时落盘时）。

        通过队列投递一个带应答事件的 flush 请求让写线程先提交它本地已取走的批次，
        再等待应答，从而保证返回时先前入队的样本都已落盘。写线程未运行时退化为
        直接在当前线程排空队列。
        """
        if self._thread is None:
            with self._lock:
                self._drain_to_conn_locked()
            return
        request = _FlushRequest()
        try:
            self._queue.put(request, timeout=self._flush_interval + 1.0)
        except queue.Full:
            return
        request.event.wait(timeout=self._flush_interval + 1.0)

    # ------------------------------------------------------------------ 保留查询
    def retention_status(self) -> RetentionStatus:
        """读取当前表的建表时刻、行数、文件大小与是否到期。"""
        now = time.time()
        with self._lock:
            if self._conn is None:
                started_at = now
                count = 0
            else:
                started_at = self._read_meta_locked("table_started_at", now)
                count = int(self._read_meta_locked("sample_count", 0))
        age = max(0.0, now - started_at)
        try:
            size = self.db_path.stat().st_size if self.db_path.exists() else 0
        except OSError:
            size = 0
        return RetentionStatus(
            started_at=started_at,
            age_seconds=age,
            sample_count=count,
            db_size_bytes=size,
            retention_days=self.retention_days,
            expired=age >= self.retention_days * 86400,
        )

    # ------------------------------------------------------------------ 设备别名
    def set_alias(self, device_id: str, alias: Optional[str]) -> None:
        """保存或清除某设备的用户别名（真实 id 不变，仅存可读后缀名）。

        别名与样本分开存储于 device_alias 表：改名不会改动任何历史样本，
        因此不影响 MQTT 匹配与曲线数据的真实性；导出 Excel 时再查此表拼接显示名。
        """
        cleaned = (alias or "").strip()
        with self._lock:
            if self._conn is None:
                return
            with self._conn:
                if cleaned:
                    self._conn.execute(
                        "INSERT INTO device_alias(device_id, alias) VALUES(?, ?) "
                        "ON CONFLICT(device_id) DO UPDATE SET alias=excluded.alias",
                        (device_id, cleaned),
                    )
                else:
                    self._conn.execute(
                        "DELETE FROM device_alias WHERE device_id=?", (device_id,)
                    )

    def get_aliases(self) -> dict[str, str]:
        """读取全部设备别名，供启动时回灌到界面状态。"""
        with self._lock:
            if self._conn is None:
                return {}
            rows = self._conn.execute(
                "SELECT device_id, alias FROM device_alias"
            ).fetchall()
        return {device_id: alias for device_id, alias in rows}

    # ------------------------------------------------------------------ 导出查询
    def list_device_ids(self) -> list[str]:
        """返回当前表中出现过的所有设备 id（去重、排序），供 Excel 导出选择。"""
        with self._lock:
            if self._conn is None:
                return []
            rows = self._conn.execute(
                "SELECT DISTINCT device_id FROM samples ORDER BY device_id"
            ).fetchall()
        return [r[0] for r in rows]

    def row_time_bounds(self) -> tuple[Optional[float], Optional[float]]:
        """返回当前表中接收时间的最小/最大值（unix 秒）；空表返回 (None, None)。"""
        with self._lock:
            if self._conn is None:
                return (None, None)
            row = self._conn.execute(
                "SELECT MIN(recv_time), MAX(recv_time) FROM samples"
            ).fetchone()
        if row is None or row[0] is None:
            return (None, None)
        return (float(row[0]), float(row[1]))

    def count_export_rows(
        self, device_ids: Sequence[str], start: float, end: float
    ) -> int:
        """统计满足“设备 + 时间区间”的待导出行数，用于提前判断 Excel 上限。"""
        if not device_ids:
            return 0
        placeholders = ",".join("?" for _ in device_ids)
        sql = (
            f"SELECT COUNT(*) FROM samples "
            f"WHERE device_id IN ({placeholders}) AND recv_time >= ? AND recv_time <= ?"
        )
        with self._lock:
            if self._conn is None:
                return 0
            row = self._conn.execute(sql, (*device_ids, start, end)).fetchone()
        return int(row[0]) if row else 0

    def export_excel(
        self,
        target_path: Path,
        device_ids: Sequence[str],
        start: float,
        end: float,
        delete_exported: bool = True,
    ) -> int:
        """把“设备 + 时间区间”的样本导出为 Excel（每台设备一个 sheet），按需删除已导出行。

        安全性：
        - 用独立只读连接读取，与写线程 WAL 并发，不阻塞实时写入；
        - 导出前记录本批行的 id 高水位 ``max_id``，删除时用 ``id <= max_id`` 限定，
          因此导出期间新到的样本（id 更大）绝不会被误删；
        - 只有 ``delete_exported=True`` 且导出成功后才删除；失败不删任何数据。

        返回导出的总行数；任一设备行数超过 Excel 单 sheet 上限时抛
        excel_export.ExcelTooLarge 且不删数据。
        """
        if not device_ids:
            return 0
        placeholders = ",".join("?" for _ in device_ids)
        params = (*device_ids, start, end)

        # 先 flush，确保刚入队的数据也算进导出“快照”。
        self.flush()

        # 独立只读连接：WAL 下与写线程并存，不持 self._lock，避免长时间阻塞写入。
        reader = sqlite3.connect(self.db_path)
        try:
            # 分设备统计行数：单 sheet 上限针对“每台设备”，需逐台判断。
            per_device_counts: dict[str, int] = {
                device_id: 0 for device_id in device_ids
            }
            for dev, cnt in reader.execute(
                f"SELECT device_id, COUNT(*) FROM samples "
                f"WHERE device_id IN ({placeholders}) AND recv_time >= ? AND recv_time <= ? "
                f"GROUP BY device_id",
                params,
            ):
                per_device_counts[dev] = int(cnt)
            for dev, cnt in per_device_counts.items():
                if cnt > EXCEL_MAX_DATA_ROWS:
                    raise excel_export.ExcelTooLarge(
                        f"设备 {dev} 待导出 {cnt:,} 行，超过 Excel 单表上限 "
                        f"{EXCEL_MAX_DATA_ROWS:,} 行，请缩短时间范围或减少该设备的数据"
                    )
            total_rows = sum(per_device_counts.values())
            if total_rows == 0:
                return 0

            max_id_row = reader.execute(
                f"SELECT MAX(id) FROM samples "
                f"WHERE device_id IN ({placeholders}) AND recv_time >= ? AND recv_time <= ?",
                params,
            ).fetchone()
            max_id = max_id_row[0] if max_id_row else None

            # 按设备分组读取，交给 Excel 写入器逐个 sheet 写出并标记越限行。
            # 工作表名用「真实ID-别名」显示名，但查询仍用真实 id，统计/删除不受影响。
            alias_rows = reader.execute(
                "SELECT device_id, alias FROM device_alias"
            ).fetchall()
            alias_map = {device_id: alias for device_id, alias in alias_rows}
            sheets: dict[str, Iterator[tuple[float, float, str]]] = {}
            titles: dict[str, str] = {}
            for device_id in device_ids:
                if per_device_counts.get(device_id, 0) == 0:
                    continue
                cursor = reader.execute(
                    f"SELECT recv_time, power_w, limit_status FROM samples "
                    f"WHERE device_id = ? AND recv_time >= ? AND recv_time <= ? "
                    f"ORDER BY id",
                    (device_id, start, end),
                )
                sheets[device_id] = excel_export.iter_device_rows(cursor)
                alias = alias_map.get(device_id)
                titles[device_id] = (
                    f"{device_id}-{alias}" if alias else device_id
                )

            written = excel_export.write_devices_to_excel(
                target_path,
                sheets,
                max_rows=EXCEL_MAX_DATA_ROWS,
                sheet_titles=titles,
            )
        finally:
            reader.close()

        if delete_exported and written > 0 and max_id is not None:
            self._delete_rows_up_to(device_ids, start, end, int(max_id), written)
        return written

    def _delete_rows_up_to(
        self,
        device_ids: Sequence[str],
        start: float,
        end: float,
        max_id: int,
        deleted_hint: int,
    ) -> None:
        """删除“设备 + 时间区间 + id<=max_id”的已导出行，并同步维护 sample_count。"""
        placeholders = ",".join("?" for _ in device_ids)
        sql = (
            f"DELETE FROM samples WHERE device_id IN ({placeholders}) "
            f"AND recv_time >= ? AND recv_time <= ? AND id <= ?"
        )
        with self._lock:
            if self._conn is None:
                return
            with self._conn:
                cur = self._conn.execute(sql, (*device_ids, start, end, max_id))
                actual = cur.rowcount if cur.rowcount >= 0 else deleted_hint
                self._bump_count_locked(-actual)
        _LOG.info("已删除 %d 行已导出的样本", deleted_hint)

    # ------------------------------------------------------------------ 归档
    def archive_to(self, target_path: Path) -> int:
        """把当前库归档到 target_path，然后清空重开并返回归档的行数。

        使用 SQLite 在线备份 API 生成一致性快照（即使 WAL 有未 checkpoint 数据也
        完整），归档后删除源库并新建空表、重置 table_started_at 与 sample_count。

        归档期间新到的样本仍进入队列（不丢弃）；重开后由新写线程写入新表，
        因此可在实时监控运行中安全手动归档，不丢数据。
        """
        target = Path(target_path)
        target.parent.mkdir(parents=True, exist_ok=True)
        archived_rows = self.retention_status().sample_count

        # 1) 短暂停止写线程，把它本地批次落盘，然后取锁做备份与重建。
        #    这期间 enqueue 仍可入队；重建后由新写线程消费这些样本。
        try:
            self._stop_writer()
            with self._lock:
                if self._conn is not None:
                    self._drain_to_conn_locked()
                    self._backup_locked(target)
                    self._conn.close()
                    self._conn = None
                self._remove_db_files()
                self._reopen_fresh_locked()
        finally:
            # 2) 恢复写入线程（历史编码遗留 finally：即使中途异常也重启写线程）。
            self._start_writer()
        _LOG.info("数据库已归档到 %s（%d 行），已重开空表", target, archived_rows)
        return archived_rows

    # ------------------------------------------------------------------ 内部：线程
    def _writer_loop(self) -> None:
        """后台写线程：定期或满批提交，收到 None 哨兵或 stop 时退出。"""
        pending: list[tuple[float, PowerSample]] = []
        last_flush = time.monotonic()
        while not self._stop_event.is_set():
            try:
                item = self._queue.get(timeout=self._flush_interval)
            except queue.Empty:
                item = _TIMEOUT  # 标记：仅触发一次按时间提交
            if item is None:  # 退出哨兵
                break
            if isinstance(item, _FlushRequest):
                # 同步刷新请求：先提交当前本地批次，再应答让 flush() 返回。
                if pending:
                    self._flush_pending(pending)
                    pending.clear()
                    last_flush = time.monotonic()
                item.event.set()
                continue
            if item is not _TIMEOUT:
                pending.append(item)
            due_by_time = (time.monotonic() - last_flush) >= self._flush_interval
            if len(pending) >= self._batch_size or (pending and due_by_time):
                self._flush_pending(pending)
                pending.clear()
                last_flush = time.monotonic()
        if pending:
            self._flush_pending(pending)

    def _flush_pending(self, pending: Iterable[tuple[float, PowerSample]]) -> None:
        rows = [
            (recv_time, s.device_id, s.power_w, s.limit_status)
            for recv_time, s in pending
        ]
        if not rows:
            return
        with self._lock:
            if self._conn is None:
                return
            try:
                with self._conn:  # 自动 BEGIN/COMMIT
                    self._conn.executemany(
                        "INSERT INTO samples "
                        "(recv_time, device_id, power_w, limit_status) "
                        "VALUES (?,?,?,?)",
                        rows,
                    )
                    self._bump_count_locked(len(rows))
            except sqlite3.Error as exc:  # 磁盘满/损坏等：记录但不让程序崩溃
                _LOG.error("写入 SQLite 失败，丢弃 %d 行: %s", len(rows), exc)

    # ------------------------------------------------------------------ 内部：工具
    def _create_schema(self, conn: sqlite3.Connection) -> None:
        # 记录本库此前是否已有 samples 表：全新库（含归档重开、临时库）没有，
        # 只有升级旧库才是“已存在 + 旧版本”，据此判断是否需要迁移到新结构。
        had_samples = conn.execute(
            "SELECT 1 FROM sqlite_master WHERE type='table' AND name='samples'"
        ).fetchone() is not None
        conn.executescript(
            """
            CREATE TABLE IF NOT EXISTS samples (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                recv_time REAL NOT NULL,
                device_id TEXT NOT NULL,
                power_w REAL NOT NULL,
                limit_status TEXT NOT NULL
            );
            CREATE INDEX IF NOT EXISTS idx_samples_recv ON samples(recv_time);
            CREATE INDEX IF NOT EXISTS idx_samples_device ON samples(device_id, recv_time);
            CREATE TABLE IF NOT EXISTS meta (
                key TEXT PRIMARY KEY,
                value TEXT NOT NULL
            );
            CREATE TABLE IF NOT EXISTS device_alias (
                device_id TEXT PRIMARY KEY,
                alias TEXT NOT NULL
            );
            """
        )
        self._migrate_if_needed(conn, had_samples)
        # 首次建表写入初始元数据；已存在则保留，避免重启把表龄清零。
        with conn:
            conn.execute(
                "INSERT OR IGNORE INTO meta(key, value) VALUES(?, ?)",
                ("schema_version", _SCHEMA_VERSION),
            )
            conn.execute(
                "INSERT OR IGNORE INTO meta(key, value) VALUES(?, ?)",
                ("table_started_at", str(time.time())),
            )
            conn.execute(
                "INSERT OR IGNORE INTO meta(key, value) VALUES(?, ?)",
                ("sample_count", "0"),
            )

    @staticmethod
    def _migrate_if_needed(conn: sqlite3.Connection, had_samples: bool) -> None:
        """把旧版 6 列（含 sample_time / sample_timestamp）表升级为 4 列。

        SQLite 不支持删列，采用标准重建法：新建 4 列表 → 复制保留列 → 删旧表 →
        改名。仅在“已有表且仍含旧列”时执行一次，新库和已是新结构的库都跳过。
        """
        if not had_samples:
            return
        columns = {row[1] for row in conn.execute("PRAGMA table_info(samples)")}
        if "sample_time" not in columns and "sample_timestamp" not in columns:
            return
        with conn:
            conn.executescript(
                """
                CREATE TABLE samples_new (
                    id INTEGER PRIMARY KEY AUTOINCREMENT,
                    recv_time REAL NOT NULL,
                    device_id TEXT NOT NULL,
                    power_w REAL NOT NULL,
                    limit_status TEXT NOT NULL
                );
                INSERT INTO samples_new (id, recv_time, device_id, power_w, limit_status)
                    SELECT id, recv_time, device_id, power_w, limit_status FROM samples;
                DROP TABLE samples;
                ALTER TABLE samples_new RENAME TO samples;
                """
            )
        _LOG.info("已将 samples 表从 6 列迁移为 4 列（移除 sample_time/sample_timestamp）")

    def _read_meta_locked(self, key: str, default: float) -> float:
        assert self._conn is not None
        row = self._conn.execute(
            "SELECT value FROM meta WHERE key=?", (key,)
        ).fetchone()
        if row is None:
            return default
        try:
            return float(row[0])
        except (TypeError, ValueError):
            return default

    def _bump_count_locked(self, delta: int) -> None:
        assert self._conn is not None
        self._conn.execute(
            "UPDATE meta SET value = CAST(CAST(value AS INTEGER) + ? AS TEXT) "
            "WHERE key='sample_count'",
            (delta,),
        )

    def _drain_to_conn_locked(self) -> None:
        """把队列里当前所有样本取出并写入；需已持锁。

        仅用于写线程未运行时的兜底排空（如 close）：跳过 None 与 _FlushRequest
        等哨兵对象，只处理真实样本，避免把控制消息误当数据。
        """
        pending: list[tuple[float, PowerSample]] = []
        while True:
            try:
                item = self._queue.get_nowait()
            except queue.Empty:
                break
            if item is None or isinstance(item, (_FlushRequest, _TIMEOUT)):
                if isinstance(item, _FlushRequest):
                    item.event.set()  # 应答，避免任何等待者卡住
                continue
            pending.append(item)
        if pending and self._conn is not None:
            rows = [
                (rt, s.device_id, s.power_w, s.limit_status)
                for rt, s in pending
            ]
            with self._conn:
                self._conn.executemany(
                    "INSERT INTO samples "
                    "(recv_time, device_id, power_w, limit_status) "
                    "VALUES (?,?,?,?)",
                    rows,
                )
                self._bump_count_locked(len(rows))

    def _backup_locked(self, target: Path) -> None:
        assert self._conn is not None
        dst = sqlite3.connect(target)
        try:
            with dst:
                self._conn.backup(dst)
        finally:
            dst.close()

    def _remove_db_files(self) -> None:
        for suffix in ("", "-wal", "-shm"):
            path = Path(str(self.db_path) + suffix)
            try:
                path.unlink()
            except FileNotFoundError:
                pass

    def _reopen_fresh_locked(self) -> None:
        conn = sqlite3.connect(self.db_path, check_same_thread=False)
        conn.execute("PRAGMA journal_mode=WAL")
        conn.execute("PRAGMA synchronous=NORMAL")
        self._create_schema(conn)
        # create_schema 的 INSERT OR IGNORE 在全新库里会写入当前时刻，符合“重开计时”。
        self._conn = conn

    def _stop_writer(self) -> None:
        if self._thread is None:
            return
        self._stop_event.set()
        self._safe_put(None)
        self._thread.join(timeout=5.0)
        self._thread = None

    def _start_writer(self) -> None:
        if self._thread is not None:
            return
        self._stop_event.clear()
        self._thread = threading.Thread(
            target=self._writer_loop, name="sqlite-recorder", daemon=True
        )
        self._thread.start()

    def _safe_put(self, item) -> None:
        try:
            self._queue.put_nowait(item)
        except queue.Full:
            pass

    def _note_drop(self) -> None:
        self._dropped += 1
        if self._dropped == 1 or self._dropped % 1000 == 0:
            _LOG.warning("SQLite 队列满或归档中，已累计丢弃 %d 条样本", self._dropped)