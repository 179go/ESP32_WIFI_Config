"""历史曲线分层加载（LOD）：内存只放概览，放大时异步回查 SQLite 窗口。

背景：pyqtgraph 的 peak 降采样每次 X 范围变化都要对“可见区间内全部原始点”
做一次 min/max 归约，成本与可见点数成正比。把整段历史塞进内存后，全览拖拽
就是每帧扫数十万点，必然卡顿。

本模块把内存中的历史数据拆成两层：
- 概览（overview）：每设备固定 ≤ OVERVIEW_POINTS 的峰值包络，覆盖全区间，
  由导入线程一次性读入，内存与源库行数无关。
- 窗口（window）：用户放大到子区间后，防抖地从源库回查该区间（同样按峰值
  包络降采样到按像素预算确定的点数），换进曲线。

纯函数（budget_for_width/query_range/plan_display）不依赖 Qt，便于直接单测。
HistoryLodEngine 负责源登记、异步查询调度、代次丢弃过期结果。
"""

from __future__ import annotations

import logging
import queue
import threading
from dataclasses import dataclass
from pathlib import Path

import numpy as np
from PySide6.QtCore import QObject, QThread, Signal

from .persistence.history_reader import HistoryDatabaseReader

_LOG = logging.getLogger(__name__)

OVERVIEW_POINTS = 2048        # 每设备全区间概览点数上限
OVERVIEW_FRAC = 0.9           # 可见跨度 ≥ 全区间 90% 时直接用概览
PREFETCH_MARGIN = 0.25        # 查询窗口在可见区间两侧各留 25% 余量
WINDOW_BUDGET_MIN = 2048      # 窗口点数预算下界
WINDOW_BUDGET_MAX = 16384     # 窗口点数预算上界
REDETAIL_FRAC = 1.0 / 3.0     # 可见跨度 < 已加载窗口跨度 1/3 时考虑重查（滞回）


@dataclass(slots=True)
class HistorySource:
    """某台历史设备的内存概览 + 当前已加载窗口（仅主线程读写）。"""

    db_path: Path
    source_device_id: str
    full_start: float
    full_end: float
    total_rows: int
    overview_x: np.ndarray
    overview_y: np.ndarray
    window_x: np.ndarray | None = None
    window_y: np.ndarray | None = None
    window_start: float | None = None
    window_end: float | None = None
    window_budget: int = 0
    window_generation: int = 0
    # 该窗口是否是源库全分辨率（未做包络降采样）。不能用“点数 < 预算”推断：
    # 降采样输出点数也可能略少于预算，会把粗糙窗口误判成全分辨率而拒绝重查。
    window_full: bool = False
    last_view: tuple[float, float, int] | None = None
    pending_key: tuple[float, float, int] | None = None


@dataclass(slots=True)
class DisplayPlan:
    """某次视图请求应显示的数据及其去重键；needs_query=True 时已排队回查。"""

    x: np.ndarray
    y: np.ndarray
    key: tuple
    needs_query: bool
    query_start: float
    query_end: float
    budget: int


def budget_for_width(pixel_width: float) -> int:
    """按绘图区像素宽度确定窗口点数预算（每像素约 3 点）。"""
    return max(WINDOW_BUDGET_MIN, min(WINDOW_BUDGET_MAX, int(pixel_width * 3)))


def query_range(full_start: float, full_end: float, x0: float, x1: float,
                margin: float = PREFETCH_MARGIN) -> tuple[float, float]:
    """把可见区间向两侧各扩 margin 倍跨度并夹到全区间，减少平移时重查。"""
    span = max(0.0, x1 - x0)
    q0 = x0 - span * margin
    q1 = x1 + span * margin
    q0 = max(full_start, min(q0, full_end))
    q1 = max(full_start, min(q1, full_end))
    if q1 < q0:
        q0, q1 = q1, q0
    return q0, q1


def _covers(source: HistorySource, x0: float, x1: float) -> bool:
    if source.window_start is None or source.window_end is None:
        return False
    win_span = source.window_end - source.window_start
    eps = max(1e-9, win_span * 1e-6)
    return x0 >= source.window_start - eps and x1 <= source.window_end + eps


def plan_display(source: HistorySource, x0: float, x1: float,
                 budget: int) -> DisplayPlan:
    """决定当前视图显示概览还是窗口，并在必要时标记需要回查。"""
    full_span = source.full_end - source.full_start
    span = max(0.0, x1 - x0)
    overview_is_full = (
        source.total_rows <= OVERVIEW_POINTS
        or (full_span > 0 and span >= OVERVIEW_FRAC * full_span)
    )
    if overview_is_full:
        return DisplayPlan(source.overview_x, source.overview_y, ("overview",),
                           False, x0, x1, budget)

    if source.window_x is not None and _covers(source, x0, x1):
        win_span = source.window_end - source.window_start
        count = len(source.window_x)
        density = count * span / win_span if win_span > 0 else 0.0
        reuse = source.window_budget == budget and (
            # 窗口本来就没被降采样：已是该区间的全分辨率，再查也拿不到更多点。
            source.window_full
            # 已加载窗口仍足够密，且没有放大到远小于窗口跨度。
            or (density >= 0.5 * budget and span >= REDETAIL_FRAC * win_span)
        )
        key = ("window", source.window_generation)
        if reuse:
            return DisplayPlan(source.window_x, source.window_y, key, False,
                               x0, x1, budget)
        q0, q1 = query_range(source.full_start, source.full_end, x0, x1)
        return DisplayPlan(source.window_x, source.window_y, key, True,
                           q0, q1, budget)

    q0, q1 = query_range(source.full_start, source.full_end, x0, x1)
    return DisplayPlan(source.overview_x, source.overview_y, ("overview",),
                       True, q0, q1, budget)


class _QueryWorker(QObject):
    """在独立线程中顺序执行回查任务；每个任务是一个返回 payload 的可调用对象。"""

    done = Signal(object)

    def __init__(self) -> None:
        super().__init__()
        self._queue: queue.Queue = queue.Queue()

    def submit(self, job) -> None:
        self._queue.put(job)

    def stop(self) -> None:
        self._queue.put(None)

    def run(self) -> None:  # 绑定到 QThread.started，阻塞消费队列直到收到哨兵
        while True:
            job = self._queue.get()
            if job is None:
                return
            try:
                payload = job()
            except Exception:
                _LOG.exception("历史窗口查询失败")
                payload = None
            self.done.emit(payload)


class HistoryLodEngine(QObject):
    """登记历史源、调度异步窗口查询，并按代次丢弃过期结果。

    synchronous=True 时不启动线程，查询在 resolve 内联执行，供无 Qt 事件循环
    的单元测试使用。
    """

    updated = Signal(str, object, object, object)  # internal_id, x, y, key

    def __init__(self, synchronous: bool = False) -> None:
        super().__init__()
        self._sources: dict[str, HistorySource] = {}
        self._synchronous = synchronous
        # 单查询线程：窗口回查的逐行聚合是 Python 级、受 GIL 限制，实测多线程
        # 并行反而更慢（30 台约 0.26s 串行 vs 0.93s 四线程），故保持串行。
        self._thread: QThread | None = None
        self._worker: _QueryWorker | None = None
        self._lock = threading.Lock()
        self._max_req: dict[str, int] = {}
        self._stopping = False
        self._seq = 0

    # ---------------- 源与生命周期 ----------------
    def add_source(self, internal_id: str, source: HistorySource) -> None:
        # 重新导入同一设备时抬升代次，让上一版源的在途查询结果作废。
        with self._lock:
            self._seq += 1
            self._max_req[internal_id] = self._seq
        self._sources[internal_id] = source
        self._ensure_worker()

    def remove(self, internal_id: str) -> None:
        self._sources.pop(internal_id, None)
        with self._lock:
            # 抬高代次而不是删除条目：让在途查询立刻 cancel，避免白白读完才释放。
            self._seq += 1
            self._max_req[internal_id] = self._seq

    def clear(self) -> None:
        internal_ids = set(self._sources) | set(self._max_req)
        self._sources.clear()
        with self._lock:
            for internal_id in internal_ids:
                self._seq += 1
                self._max_req[internal_id] = self._seq

    def overview(self, internal_id: str) -> tuple[np.ndarray, np.ndarray] | None:
        source = self._sources.get(internal_id)
        if source is None:
            return None
        return source.overview_x, source.overview_y

    def current_plan(self, internal_id: str) -> DisplayPlan | None:
        """按该源最后一次请求的视图重新规划应显示数据（纯计算，不触发查询）。"""
        source = self._sources.get(internal_id)
        if source is None or source.last_view is None:
            return None
        x0, x1, budget = source.last_view
        return plan_display(source, x0, x1, budget)

    def shutdown(self) -> None:
        with self._lock:
            self._stopping = True
        worker, thread = self._worker, self._thread
        self._worker = None
        self._thread = None
        if worker is not None:
            worker.stop()
        if thread is not None:
            thread.quit()
            thread.wait(3000)

    # ---------------- 视图解析 ----------------
    def resolve(self, internal_id: str, x0: float, x1: float,
                budget: int) -> DisplayPlan | None:
        """返回应显示的数据计划；需要回查时自动入队。"""
        source = self._sources.get(internal_id)
        if source is None:
            return None
        source.last_view = (x0, x1, budget)
        plan = plan_display(source, x0, x1, budget)
        if plan.needs_query:
            key = (plan.query_start, plan.query_end, plan.budget)
            if source.pending_key != key:
                source.pending_key = key
                self._submit(internal_id, source, plan.query_start,
                             plan.query_end, plan.budget)
                if self._synchronous:
                    # 内联执行后窗口已就位，重新规划即可拿到最终数据。
                    plan = plan_display(source, x0, x1, budget)
        return plan

    def _ensure_worker(self) -> None:
        if self._synchronous or self._worker is not None:
            return
        self._thread = QThread()
        self._worker = _QueryWorker()
        self._worker.moveToThread(self._thread)
        self._thread.started.connect(self._worker.run)
        self._worker.done.connect(self._on_query_done)
        self._thread.start()

    def _submit(self, internal_id: str, source: HistorySource,
                q0: float, q1: float, budget: int) -> None:
        self._seq += 1
        req_id = self._seq
        with self._lock:
            self._max_req[internal_id] = req_id
        if self._synchronous or self._worker is None:
            payload = self._run_query(req_id, internal_id, source, q0, q1, budget)
            self._finish(payload, emit=False)
            return
        self._worker.submit(
            lambda: self._run_query(req_id, internal_id, source, q0, q1, budget)
        )

    def _make_cancel(self, internal_id: str, req_id: int):
        def cancel() -> bool:
            with self._lock:
                if self._stopping:
                    return True
                return req_id < self._max_req.get(internal_id, req_id)
        return cancel

    def _run_query(self, req_id: int, internal_id: str, source: HistorySource,
                   q0: float, q1: float, budget: int) -> object:
        cancel = self._make_cancel(internal_id, req_id)
        try:
            samples = HistoryDatabaseReader(source.db_path).read_samples(
                [source.source_device_id], q0, q1, max_points=budget, cancel=cancel
            )
        except Exception:
            _LOG.exception("历史窗口查询失败: %s", internal_id)
            return (req_id, internal_id, None, None, q0, q1, budget, True)
        history = samples.get(source.source_device_id)
        if history is None:
            # 无数据/已取消也要回传请求参数：否则 pending_key 会永久滞留该视图，
            # 之后同一视图再放大也不会重新提交查询。
            return (req_id, internal_id, None, None, q0, q1, budget, True)
        return (req_id, internal_id, history.x, history.y,
                q0, q1, budget, history.decimated)

    def _on_query_done(self, payload: object) -> None:
        self._finish(payload, emit=True)

    def _finish(self, payload: object, emit: bool) -> None:
        if payload is None:
            return
        req_id, internal_id, x, y, q0, q1, budget, decimated = payload
        source = self._sources.get(internal_id)
        if source is None:
            return
        with self._lock:
            if self._stopping or req_id != self._max_req.get(internal_id):
                return  # 过期结果：更新的请求已取代本次查询
        if source.pending_key == (q0, q1, budget):
            source.pending_key = None
        if x is None:
            # 查询失败/取消/无数据：保持原窗口，但已释放该视图的待提交标记。
            return
        source.window_x = x
        source.window_y = y
        source.window_start = q0
        source.window_end = q1
        source.window_budget = budget
        source.window_generation = req_id
        source.window_full = not decimated
        if not emit or source.last_view is None:
            return
        x0, x1, view_budget = source.last_view
        plan = plan_display(source, x0, x1, view_budget)
        self.updated.emit(internal_id, plan.x, plan.y, plan.key)