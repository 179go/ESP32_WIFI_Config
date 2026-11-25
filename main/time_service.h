/* SNTP 校时与采样时间工具；采样任务不依赖网络是否已连接。 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 注册网络事件并在 STA 已联网时启动 SNTP。 */
esp_err_t time_service_init(void);

/** 同时获取 Unix 时间和单调运行的 uptime；未校准时 time_valid=false。 */
void time_service_capture(int64_t *epoch_ms, uint64_t *uptime_ms, bool *time_valid);

/** 格式化为 UTC ISO8601，例如 2026-11-25T08:30:12.123Z。 */
bool time_service_format_iso8601(int64_t epoch_ms, char *out, size_t out_size);

#ifdef __cplusplus
}
#endif
