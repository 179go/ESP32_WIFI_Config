/* MQTT 服务：Wi-Fi 就绪后连接 Broker，按周期发布最新功率样本。 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MQTT_SERVICE_DISABLED = 0, /* 未配置 Broker URI */
    MQTT_SERVICE_OFFLINE,      /* Wi-Fi 未就绪 */
    MQTT_SERVICE_CONNECTING,   /* 已配置并等待 Broker/自动重连 */
    MQTT_SERVICE_CONNECTED,    /* 可以发布数据 */
} mqtt_service_state_t;

typedef struct {
    mqtt_service_state_t state;
    char     last_error[64];
    uint32_t published_ack;   /* 收到 Broker QoS1 确认的数量 */
    uint32_t publish_failed;  /* 本地发布失败数量 */
} mqtt_service_status_t;

/** 初始化 MQTT 管理任务并订阅网络事件。 */
esp_err_t mqtt_service_init(void);

/** 获取线程安全的状态快照，不返回 MQTT 密码。 */
esp_err_t mqtt_service_status_get(mqtt_service_status_t *out);

#ifdef __cplusplus
}
#endif
