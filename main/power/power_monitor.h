/*
 * 功率采集与上下限判断。
 *
 * 采样源为 HLW8112(hlw8112.c),通过 SPI 读取 A 通道有功功率;
 * B 通道在驱动初始化时已打开,power_monitor 读取后只打 debug 日志,
 * 暂不进入 MQTT 协议。MQTT 和配置模块不需要知道芯片细节。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 一条功率采样快照。
 *
 * 由采样任务在互斥锁内更新,power_monitor_get_latest() 复制给
 * MQTT/HTTP 调用者,避免多任务直接共享同一份数据。
 */
typedef struct {
    float    power_w;             /**< 当前 A 通道有功功率,单位 W。 */
    int64_t  sample_epoch_ms;     /**< 采样时刻的 Unix 时间戳(ms)。 */
    bool     time_valid;          /**< sample_epoch_ms 是否已通过 SNTP 校准。 */
    bool     upper_triggered;     /**< power_w > 采样时的上限。 */
    bool     lower_triggered;     /**< power_w < 采样时的下限。 */
} power_sample_t;

/**
 * @brief 启动功率采样任务。
 *
 * 任务从 HLW8112 读取 A 通道功率,打时间戳、判断上下限并保存最新快照;
 * 不依赖 Wi-Fi 或 MQTT。
 *
  * @return ESP_OK 启动成功;ESP_ERR_NO_MEM 互斥锁或任务创建失败。
 * @note 必须在 spi_bus_init() 和 hlw8112_init() 之后调用。
 */
esp_err_t power_monitor_start(void);

/**
 * @brief 获取最新功率样本。
 *
 * @param[out] out 输出样本;必须由调用者提供内存。
 * @return ESP_OK 成功;
 *         ESP_ERR_NOT_FOUND 还没有产生第一个有效样本;
 *         ESP_ERR_INVALID_STATE out 为空或采样任务尚未启动。
 * @note 线程安全,可在 MQTT/HTTP 任务中调用。
 */
esp_err_t power_monitor_get_latest(power_sample_t *out);

#ifdef __cplusplus
}
#endif
