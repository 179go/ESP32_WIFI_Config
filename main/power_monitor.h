/*
 * 功率采集与上下限判断。
 *
 * 当前只提供软件模拟采样源，不包含任何功率芯片/SPI 驱动。后续接入硬件时，
 * 只需替换 power_monitor.c 内的采样来源，MQTT 和配置模块无需改变。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    float    power_w;             /* 当前有功功率 */
    int64_t  sample_epoch_ms;     /* 采样时刻的 Unix 时间戳 */
    bool     time_valid;          /* sample_epoch_ms 是否已通过 SNTP 校准 */
    bool     upper_triggered;     /* power_w > 采样时的上限 */
    bool     lower_triggered;     /* power_w < 采样时的下限 */
} power_sample_t;

/** 启动独立采样任务；不依赖 Wi-Fi 或 MQTT。 */
esp_err_t power_monitor_start(void);

/** 获取最新样本；首个样本产生前返回 ESP_ERR_NOT_FOUND。 */
esp_err_t power_monitor_get_latest(power_sample_t *out);

#ifdef __cplusplus
}
#endif
