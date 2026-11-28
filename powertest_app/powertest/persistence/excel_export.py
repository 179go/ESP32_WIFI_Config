"""Excel 导出底层实现（openpyxl，write-only 模式）。

单独成模块的原因：
- 把 openpyxl 的导入延迟到真正导出时，核心持久化模块（recorder）即使在没有
  openpyxl 的环境里也能正常导入、跑单测。
- 用 write_only 工作簿流式写入，几百万行也不会把内存撑爆。
- 每台设备写入独立的 sheet（sheet 名即设备 id），并把功率越限（high/low）的行
  整行标红，便于人工快速定位异常。

每台设备的 sheet 上限为 Excel 单表 1048576 行（含表头），由调用方（recorder）
逐设备预先统计并给出清晰的报错；本模块的 ``write_devices_to_excel`` 也会在
写入前兜底校验一次。
"""

from __future__ import annotations

import logging
from datetime import datetime
from pathlib import Path
from typing import Iterable, Iterator

_LOG = logging.getLogger(__name__)

# 每台设备 sheet 的列顺序与中文表头（接收时间、功率、限值状态三列；设备 id 已作
# sheet 名，不再重复成列）。
EXCEL_HEADERS: tuple[str, ...] = ("接收时间", "功率(W)", "限值状态")

# 越限行的整行填充色（浅红）。
_OVER_LIMIT_FILL = "FFFFC7CE"


class ExcelTooLarge(ValueError):
    """待导出行数超过单 sheet 上限，需要用户缩短时间范围。"""


def iter_device_rows(cursor) -> Iterator[tuple[float, float, str]]:
    """把某台设备的 SQLite 游标转成 (接收时间戳, 功率, 限值状态) 行。"""
    for recv_time, power_w, limit_status in cursor:
        yield recv_time, power_w, limit_status


def _format_recv_time(recv_time) -> str:
    """把 unix 接收时间格式化为可读本地时间字符串，异常值回退为空串。"""
    try:
        return datetime.fromtimestamp(float(recv_time)).strftime("%Y-%m-%d %H:%M:%S")
    except (TypeError, ValueError, OSError):
        return ""


def write_devices_to_excel(
    target_path: Path,
    sheets: "dict[str, Iterable[tuple[float, float, str]]]",
    max_rows: int,
    sheet_titles: "dict[str, str] | None" = None,
) -> int:
    """把多台设备分别写入独立 sheet，返回写入的总数据行数（不含表头）。

    参数：
    - target_path：输出文件路径。
    - sheets：{设备 id: 行迭代器}，每行按 (接收时间戳, 功率, 限值状态) 顺序。
    - max_rows：单 sheet 允许的最大数据行数（不含表头）。
    - sheet_titles：可选的 {设备 id: 工作表名}；缺省用设备 id 本身。用于把用户
      设置的别名拼进工作表名（「真实ID-别名」），而数据仍按真实 id 组织。

    write-only 模式无法回读单元格，因此对每行一次性填入时间字符串与「功率/状态」
    两个单元格，再对越限行整行施加填充样式——无需事后回写，仍保持流式低内存。
    任一设备行数超过 max_rows 时抛 ExcelTooLarge（调用方已逐设备预检，此处兜底）。
    """
    from openpyxl import Workbook
    from openpyxl.cell import WriteOnlyCell
    from openpyxl.styles import PatternFill

    over_limit_fill = PatternFill(fill_type="solid", start_color=_OVER_LIMIT_FILL,
                                  end_color=_OVER_LIMIT_FILL)
    titles = sheet_titles or {}
    used_titles: set[str] = set()

    workbook = Workbook(write_only=True)
    total_written = 0
    for device_id, rows in sheets.items():
        # Excel 工作表名上限 31 字符且不能重复；按顺序去重，冲突时追加序号。
        base = (titles.get(device_id) or device_id)[:31] or "sheet"
        title = base
        suffix = 2
        while title in used_titles:
            tag = f"~{suffix}"
            title = base[: 31 - len(tag)] + tag
            suffix += 1
        used_titles.add(title)
        sheet = workbook.create_sheet(title=title)
        sheet.append(list(EXCEL_HEADERS))
        written = 0
        for recv_time, power_w, limit_status in rows:
            written += 1
            if written > max_rows:
                raise ExcelTooLarge(
                    f"设备 {device_id} 待导出行数超过 Excel 单表上限 {max_rows:,} 行，"
                    f"请缩短时间范围"
                )
            recv_cell = WriteOnlyCell(sheet, value=_format_recv_time(recv_time))
            power_cell = WriteOnlyCell(sheet, value=power_w)
            status_cell = WriteOnlyCell(sheet, value=limit_status)
            if limit_status in ("high", "low"):
                for cell in (recv_cell, power_cell, status_cell):
                    cell.fill = over_limit_fill
            sheet.append([recv_cell, power_cell, status_cell])
        total_written += written

    workbook.save(str(target_path))
    _LOG.info(
        "已导出 %d 台设备、共 %d 行到 Excel: %s",
        len(sheets), total_written, target_path,
    )
    return total_written