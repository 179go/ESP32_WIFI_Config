/*
 * 设备只读配置与唯一身份。
 *
 * MQTT、上报周期和功率上下限在 device_config.c 中直接初始化，不使用 NVS；
 * Wi-Fi 历史仍由 wifi_mgr 独立管理。校准参数不属于本模块。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DEVICE_CONFIG_MQTT_URI_LEN       128
#define DEVICE_CONFIG_MQTT_USERNAME_LEN  64
#define DEVICE_CONFIG_MQTT_PASSWORD_LEN  64

typedef struct {
    char     mqtt_uri[DEVICE_CONFIG_MQTT_URI_LEN]; /* mqtt://host:1883 或 mqtts://...;空=停用 */
    char     mqtt_username[DEVICE_CONFIG_MQTT_USERNAME_LEN];
    char     mqtt_password[DEVICE_CONFIG_MQTT_PASSWORD_LEN];
    uint32_t report_interval_ms;                  /* 最新功率上报周期 */
    float    power_upper_w;                       /* 高于此值触发上限 */
    float    power_lower_w;                       /* 低于此值触发下限 */
    bool     limits_enabled;                      /* 是否启用上下限判断 */
} device_config_t;

/** 初始化设备唯一 ID；MQTT 等业务配置使用文件内的只读默认值。 */
esp_err_t device_config_init(void);

/** 获取只读配置副本。 */
esp_err_t device_config_get(device_config_t *out);

/** 基于 eFuse MAC 的稳定设备 ID，例如 PWR-A4CF12E89A10。 */
const char *device_config_get_device_id(void);

#ifdef __cplusplus
}
#endif
