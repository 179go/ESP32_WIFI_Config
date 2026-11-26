#include "mqtt_service.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "device_config.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mqtt_client.h"
#include "power_monitor.h"
#include "time_service.h"
#include "wifi_mgr.h"

#define EVT_NETWORK_UP       BIT0
#define EVT_NETWORK_DOWN     BIT1
#define EVT_MQTT_UP          BIT2
#define EVT_MQTT_DOWN        BIT3
#define EVT_ALL              (EVT_NETWORK_UP | EVT_NETWORK_DOWN | \
                              EVT_MQTT_UP | EVT_MQTT_DOWN)

#define MQTT_TASK_STACK       6144
#define MQTT_TASK_PRIORITY    4
#define MQTT_TOPIC_LEN        96
#define MQTT_STATUS_PAYLOAD_LEN  96

static const char *TAG = "mqtt_service";
static EventGroupHandle_t s_events;
static SemaphoreHandle_t s_status_lock; // 互斥锁保护 s_status和计数
static mqtt_service_status_t s_status;
static char s_telemetry_topic[MQTT_TOPIC_LEN];
static char s_status_topic[MQTT_TOPIC_LEN];
static char s_online_payload[MQTT_STATUS_PAYLOAD_LEN];
static char s_offline_payload[MQTT_STATUS_PAYLOAD_LEN];

static void status_update(mqtt_service_state_t state, const char *error)
{
    xSemaphoreTake(s_status_lock, portMAX_DELAY);
    s_status.state = state;
    if (error != NULL) {
        strlcpy(s_status.last_error, error, sizeof(s_status.last_error));
    }
    xSemaphoreGive(s_status_lock);
}

static void mqtt_event_handler(void *arg, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    (void)arg;
    (void)base;
    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;
    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "MQTT connected");
        xEventGroupSetBits(s_events, EVT_MQTT_UP);
        /* retained 在线状态与 LWT 离线状态配对,测量数据不使用 retain */
        esp_mqtt_client_publish(event->client, s_status_topic,
                                s_online_payload, 0, 1, 1);
        break;
    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "MQTT disconnected");
        xEventGroupSetBits(s_events, EVT_MQTT_DOWN);
        break;
    case MQTT_EVENT_ERROR: {
        char error[64];
        snprintf(error, sizeof(error), "MQTT error type=%d",
                 event->error_handle ? (int)event->error_handle->error_type : -1);
        status_update(MQTT_SERVICE_CONNECTING, error);
        break;
    }
    case MQTT_EVENT_PUBLISHED:
        xSemaphoreTake(s_status_lock, portMAX_DELAY);
        s_status.published_ack++;
        xSemaphoreGive(s_status_lock);
        break;
    default:
        break;
    }
}

static void network_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)data;
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(s_events, EVT_NETWORK_UP);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupSetBits(s_events, EVT_NETWORK_DOWN);
    }
}

/*
* @brief 发布最新功率样本到 MQTT Broker
* @param client 已连接的 MQTT 客户端句柄
* @return ESP_OK 成功, 否则返回错误码
*/
static esp_err_t publish_latest(esp_mqtt_client_handle_t client)
{
    // 判断是否有最新样本可用
    power_sample_t sample;
    esp_err_t err = power_monitor_get_latest(&sample);
    if (err != ESP_OK) {
        return err;
    }

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddStringToObject(root, "device_id", device_config_get_device_id());
    cJSON_AddNumberToObject(root, "power_w", sample.power_w);

    /* sample_time 记录采样时刻而不是 MQTT 实际发送时刻;未校准时为 null */
    if (sample.time_valid) {
        char timestamp[32];
        if (time_service_format_iso8601(sample.sample_epoch_ms,
                                        timestamp, sizeof(timestamp))) {
            cJSON_AddStringToObject(root, "sample_time", timestamp);
        } else {
            cJSON_AddNullToObject(root, "sample_time");
        }
    } else {
        cJSON_AddNullToObject(root, "sample_time");
    }

    const char *limit_status = sample.upper_triggered ? "high" :
                               (sample.lower_triggered ? "low" : "normal");
    cJSON_AddStringToObject(root, "limit_status", limit_status);

    char *payload = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (payload == NULL) {
        return ESP_ERR_NO_MEM;
    }

    int message_id = esp_mqtt_client_publish(client, s_telemetry_topic,
                                              payload, 0, 1, 0);
    free(payload);
    if (message_id < 0) {
        xSemaphoreTake(s_status_lock, portMAX_DELAY);
        s_status.publish_failed++;
        xSemaphoreGive(s_status_lock);
        return ESP_FAIL;
    }
    return ESP_OK;
}

static void destroy_client(esp_mqtt_client_handle_t *client)
{
    if (*client != NULL) {
        esp_mqtt_client_stop(*client);
        esp_mqtt_client_destroy(*client);
        *client = NULL;
    }
}

static esp_mqtt_client_handle_t create_client(const device_config_t *config)
{
    esp_mqtt_client_config_t mqtt_config = {
        .broker.address.uri = config->mqtt_uri,
        .credentials.client_id = device_config_get_device_id(),
        .credentials.username = config->mqtt_username[0] ? config->mqtt_username : NULL,
        .credentials.authentication.password =
            config->mqtt_password[0] ? config->mqtt_password : NULL,
        .session.last_will.topic = s_status_topic,
        .session.last_will.msg = s_offline_payload,
        .session.last_will.qos = 1,
        .session.last_will.retain = 1,
        /* 默认 120s 会让异常离线检测可能等待约 180s。
         * 显式设为 10s,便于验证 LWT;Broker 通常约 15s 后判定异常断开。 */
        .session.keepalive = 10,
    };

    esp_mqtt_client_handle_t client = esp_mqtt_client_init(&mqtt_config);
    if (client == NULL) {
        return NULL;
    }
    if (esp_mqtt_client_register_event(client, ESP_EVENT_ANY_ID,
                                       mqtt_event_handler, NULL) != ESP_OK) {
        esp_mqtt_client_destroy(client);
        return NULL;
    }
    return client;
}

/**
 * @brief MQTT 服务管理任务:统一负责客户端生命周期和周期上报。
 *
 * 该任务是一个长期运行的"状态协调器",不在网络事件回调中直接执行耗时操作:
 *   1. 接收 Wi-Fi 和 MQTT 事件位;
 *   2. 根据网络与只读配置决定是否创建/销毁 MQTT 客户端;
 *   3. 等待 ESP-MQTT 异步连接成功,而不是把 start 返回当作已连接;
 *   4. 连接成功后按 report_interval_ms 周期发布最新功率样本;
 *   5. Wi-Fi 断开时销毁客户端,Broker 断开时保留客户端并等待自动重连。
 *
 * 事件来源:
 *   EVT_NETWORK_UP/DOWN : network_event_handler() 在获得 IP/断开 Wi-Fi 时设置;
 *   EVT_MQTT_UP/DOWN    : mqtt_event_handler() 在 Broker 连接/断开时设置。
 */
static void mqtt_task(void *arg)
{
    (void)arg;

    /* client 只由本任务创建、启动和销毁,避免多个任务同时操作客户端生命周期。
     * MQTT 事件回调只修改事件位,不直接访问这个局部句柄。 */
    esp_mqtt_client_handle_t client = NULL;

    /* network_up:STA 是否已获得 IP,不是简单的 Wi-Fi 已关联。
     * mqtt_connected:Broker 是否已返回 CONNACK,由 MQTT_EVENT_CONNECTED 驱动。
     * 两者必须同时满足,才允许发布遥测数据。 */
    bool network_up = false;
    bool mqtt_connected = false;

    /* 上一次尝试上报的单调时间(微秒)。0 表示下一轮应立即上报:
     * 初始化、重新获得 IP 或 MQTT 重连后都会被重置为 0。 */
    int64_t last_report_us = 0;

    for (;;) {
        /* 等待任一事件,最多睡眠 50ms:
         *   pdTRUE :返回后清除本次取到的事件位,避免同一事件被重复处理;
         *   pdFALSE:任意一个事件发生即可返回,不要求所有事件同时到达;
         *   50ms 超时:同时提供周期上报的节拍,没有事件时也会醒来检查发送时间。
         * 若没有事件,bits=0,本轮只执行配置检查和上报时间判断。 */
        EventBits_t bits = xEventGroupWaitBits(s_events, EVT_ALL, pdTRUE, pdFALSE,
                                               pdMS_TO_TICKS(50));

        /* ---- 1. Wi-Fi 断开:网络底层已失效,完整销毁 MQTT 客户端 ----
         * 旧客户端中的 socket、地址解析结果和连接状态都不能继续使用。
         * Wi-Fi 重连由 wifi_mgr 负责;重新获得 IP 后会收到 EVT_NETWORK_UP。 */
        if (bits & EVT_NETWORK_DOWN) {
            network_up = false;
            mqtt_connected = false;
            last_report_us = 0;
            destroy_client(&client);
        }

        /* ---- 2. STA 获得 IP:允许根据配置创建新的 MQTT 客户端 ----
         * 此处只更新网络状态,真正的客户端创建放在本任务后面的统一路径中。 */
        if (bits & EVT_NETWORK_UP) {
            network_up = true;
            last_report_us = 0;
        }

        /* ---- 3. Broker 连接成功:ESP-MQTT 已收到 CONNACK ----
         * esp_mqtt_client_start() 是异步接口,只有该事件才代表可以发布数据。
         * last_report_us=0 使本轮后面的发布逻辑立即发送最新样本。 */
        if (bits & EVT_MQTT_UP) {
            mqtt_connected = true;
            last_report_us = 0;
            status_update(MQTT_SERVICE_CONNECTED, "");
        }

        /* ---- 4. Broker 断开,但 Wi-Fi 可能仍正常:保留客户端 ----
         * client != NULL 且 network_up=true 时,不销毁客户端,由 ESP-MQTT 自动重连。
         * 这与 Wi-Fi 断开时的"完整销毁重建"是两条不同的恢复路径。 */
        if (bits & EVT_MQTT_DOWN) {
            mqtt_connected = false;
            last_report_us = 0;
            if (client != NULL && network_up) {
                status_update(MQTT_SERVICE_CONNECTING, "Broker disconnected, retrying");
            }
        }

        /* ---- 5. 读取只读配置副本 ----
         * 配置在 device_config.c 中直接初始化,不经过 NVS,也不支持运行时修改。 */
        device_config_t current_config;
        if (device_config_get(&current_config) != ESP_OK) {
            continue;
        }

        /* ---- 6. 网络不可用或未配置 Broker:保持客户端关闭 ----
         * URI 为空:DISABLED,表示功能未启用;
         * URI 非空但无 IP:OFFLINE,表示已配置但暂时无法联网。
         * 每次进入该分支都调用幂等的 destroy_client(),确保状态变化后没有残留客户端。 */
        if (!network_up || current_config.mqtt_uri[0] == '\0') {
            destroy_client(&client);
            mqtt_connected = false;
            status_update(current_config.mqtt_uri[0] ? MQTT_SERVICE_OFFLINE
                                                     : MQTT_SERVICE_DISABLED, NULL);
            continue;
        }

        /* ---- 7. 网络和配置均有效,但客户端不存在:创建并异步启动 ----
         * create_client() 设置 URI、唯一 Client ID、可选账号密码以及 retained LWT。 */
        if (client == NULL) {
            client = create_client(&current_config);
            if (client == NULL) {
                /* 创建失败通常是内存不足;等待 1 秒后重试,避免失败时空转占用 CPU。 */
                status_update(MQTT_SERVICE_CONNECTING, "MQTT client allocation failed");
                vTaskDelay(pdMS_TO_TICKS(1000));
                continue;
            }

            status_update(MQTT_SERVICE_CONNECTING, NULL);
            if (esp_mqtt_client_start(client) != ESP_OK) {
                /* start 返回失败表示客户端未能启动;销毁后等待 1 秒再完整重建。
                 * start 返回成功也只代表异步流程启动,仍需等待 EVT_MQTT_UP。 */
                status_update(MQTT_SERVICE_CONNECTING, "MQTT client start failed");
                destroy_client(&client);
                vTaskDelay(pdMS_TO_TICKS(1000));
                continue;
            }
        }

        /* ---- 8. 仅在 Broker 已连接时,按周期发布最新样本 ----
         * esp_timer_get_time() 是单调时钟,不受 SNTP 修改系统时间影响,适合计算发送周期。
         * 当前采用"最新值覆盖"语义:断网或未到发送周期的样本不会排队补发。 */
        if (mqtt_connected) {
            int64_t now_us = esp_timer_get_time();
            int64_t interval_us = (int64_t)current_config.report_interval_ms * 1000;
            if (last_report_us == 0 || now_us - last_report_us >= interval_us) {
                esp_err_t err = publish_latest(client);
                if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
                    /* ESP_ERR_NOT_FOUND 只是首个样本尚未产生,不作为错误打印;
                     * 其他失败记录日志,客户端仍保留,下一周期继续尝试。 */
                    ESP_LOGW(TAG, "telemetry publish failed: %s", esp_err_to_name(err));
                }

                /* 无论本次成功、暂时没有样本还是发布失败,都记录本次尝试时间,
                 * 防止错误时每 50ms 高频重试。 */
                last_report_us = now_us;
            }
        }
    }
}

esp_err_t mqtt_service_init(void)
{
    if (s_events != NULL) {
        return ESP_OK;
    }

    // 创建互斥锁和事件组
    s_status_lock = xSemaphoreCreateMutex();
    s_events = xEventGroupCreate();
    if (s_status_lock == NULL || s_events == NULL) {
        return ESP_ERR_NO_MEM;
    }

    // 组装 MQTT 主题和在线/离线负载
    snprintf(s_telemetry_topic, sizeof(s_telemetry_topic), "power/v1/%s/telemetry",
             device_config_get_device_id());
    snprintf(s_status_topic, sizeof(s_status_topic), "power/v1/%s/status",
             device_config_get_device_id());
    snprintf(s_online_payload, sizeof(s_online_payload),
             "{\"device_id\":\"%s\",\"online\":true}", device_config_get_device_id());
    snprintf(s_offline_payload, sizeof(s_offline_payload),
             "{\"device_id\":\"%s\",\"online\":false}", device_config_get_device_id());

    // 注册网络事件处理函数,以便在获得 IP 或 Wi-Fi 断开时更新状态。
    esp_err_t err = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                               network_event_handler, NULL);
    if (err == ESP_OK) {
        err = esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
                                         network_event_handler, NULL);
    }
    if (err != ESP_OK) {
        return err;
    }

    // 检查当前 Wi-Fi 状态,如果已连接则设置 EVT_NETWORK_UP 事件位。
    wifi_mgr_status_t wifi_status;
    if (wifi_mgr_status_get(&wifi_status) == ESP_OK &&
        wifi_status.state == WIFI_MGR_CONNECTED) {
        xEventGroupSetBits(s_events, EVT_NETWORK_UP);
    }

    // 创建 MQTT 服务任务
    if (xTaskCreate(mqtt_task, "mqtt_svc", MQTT_TASK_STACK, NULL,
                    MQTT_TASK_PRIORITY, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t mqtt_service_status_get(mqtt_service_status_t *out)
{
    if (out == NULL || s_status_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_status_lock, portMAX_DELAY);
    *out = s_status;
    xSemaphoreGive(s_status_lock);
    return ESP_OK;
}
