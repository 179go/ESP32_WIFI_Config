#include "device_config.h"

#include <stdio.h>
#include "esp_log.h"
#include "esp_mac.h"          /* esp_read_mac / ESP_MAC_WIFI_STA */

/* ---------------- MQTT 演示配置:按实际 Broker 修改这里 ---------------- */
#define DEMO_MQTT_URI        "mqtt://10.16.7.14:1884"
#define DEMO_MQTT_USERNAME   "LCH"
#define DEMO_MQTT_PASSWORD   "909610@Lch"
#define DEMO_REPORT_INTERVAL_MS  30000

/* 功率上下限同样直接初始化,不保存到 NVS */
#define DEMO_POWER_UPPER_W   1000.0f
#define DEMO_POWER_LOWER_W   0.0f

static const char *TAG = "device_config";
static char s_device_id[18];

/* 只读配置:device_config_init() 后直接使用,不进行 NVS 加载或保存 */
static const device_config_t s_config = {
    .mqtt_uri = DEMO_MQTT_URI,
    .mqtt_username = DEMO_MQTT_USERNAME,
    .mqtt_password = DEMO_MQTT_PASSWORD,
    .report_interval_ms = DEMO_REPORT_INTERVAL_MS,
    .power_upper_w = DEMO_POWER_UPPER_W,
    .power_lower_w = DEMO_POWER_LOWER_W,
    .limits_enabled = true,
};

esp_err_t device_config_init(void)
{
    uint8_t mac[6];
    esp_err_t err = esp_read_mac(mac, ESP_MAC_WIFI_STA);
    if (err != ESP_OK) {
        return err;
    }

    snprintf(s_device_id, sizeof(s_device_id), "PWR-%02X%02X%02X%02X%02X%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    ESP_LOGI(TAG, "device id: %s", s_device_id);
    ESP_LOGI(TAG, "MQTT demo broker: %s, report interval: %ums",
             s_config.mqtt_uri, (unsigned)s_config.report_interval_ms);
    return ESP_OK;
}

esp_err_t device_config_get(device_config_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = s_config;   /* 配置只读,直接复制即可,无需互斥锁 */
    return ESP_OK;
}

const char *device_config_get_device_id(void)
{
    return s_device_id;
}
