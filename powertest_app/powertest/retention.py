"""表龄监控：定期查询 SQLite 建表时长，到期发一次信号。

本模块只依赖记录器的 ``retention_status()``，不关心 MQTT、曲线或界面；
谁接收 ``expired`` 信号、到期后如何暂停/弹窗，都由上层决定，从而与业务解耦。
"""

from __future__ import annotations

import logging
from typing import Optional

from PySide6.QtCore import QObject, QTimer, Signal

from .persistence.recorder import RetentionStatus, SqliteSampleRecorder

_LOG = logging.getLogger(__name__)

# 默认每 30 分钟检查一次；对一个月的保留期足够灵敏，又尽量降低对主线程的打扰。
_DEFAULT_INTERVAL_MS = 30 * 60 * 1000


class RetentionMonitor(QObject):
    """周期性地检查表龄，到期时发出 ``expired`` 信号（每个保留周期只发一次）。

    生命周期：``start()`` 开始监控 → 到期 ``expired`` → 上层处理转移后调用
    ``reset()`` 让监控器在下个周期重新可用 → ``stop()`` 在关闭时停止定时器。
    """

    expired = Signal(RetentionStatus)

    def __init__(
        self,
        recorder: SqliteSampleRecorder,
        interval_ms: int = _DEFAULT_INTERVAL_MS,
        parent: Optional[QObject] = None,
    ) -> None:
        super().__init__(parent)
        self._recorder = recorder
        self._timer = QTimer(self)
        self._timer.setInterval(interval_ms)
        self._timer.timeout.connect(self.check_now)
        self._fired = False

    def start(self) -> None:
        """启动监控并立即做一次检查（程序可能启动时表已到期）。"""
        if not self._timer.isActive():
            self._timer.start()
        self.check_now()

    def stop(self) -> None:
        self._timer.stop()

    def reset(self) -> None:
        """在用户完成转移、表已重开后调用，允许下个周期再次触发到期。"""
        self._fired = False

    def check_now(self) -> None:
        """查询一次保留状态；到期且尚未通知过则发出一次 ``expired``。"""
        status = self._recorder.retention_status()
        if status.expired and not self._fired:
            self._fired = True
            _LOG.warning(
                "SQLite 表龄已达 %.1f 天（上限 %d 天），请求转移归档",
                status.age_seconds / 86400,
                status.retention_days,
            )
            self.expired.emit(status)