#include "power_monitor.h"

#include <math.h>
#include "device_config.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "time_service.h"

#define POWER_SAMPLE_INTERVAL_MS  200
#define POWER_TASK_STACK          4096
#define POWER_TASK_PRIORITY       5

static const char *TAG = "power_monitor";
static SemaphoreHandle_t s_lock;
static power_sample_t s_latest;
static bool s_have_sample;

/**
 * 软件模拟采样源：只用于打通配置、阈值和 MQTT 软件链路。
 * 后续功率芯片驱动完成时，将此函数替换为驱动读取，不改变任务其余部分。
 */
static float read_power_source_w(void)
{
    /* 直接使用单调运行时间生成波形,不维护采样序号 */
    const float phase = (float)(esp_timer_get_time() / 1000000) * 0.25f;
    return 500.0f + 400.0f * sinf(phase);  /* 约 100~900W,便于上下限联调 */
}

static void power_monitor_task(void *arg)
{
    (void)arg;
    TickType_t last_wake = xTaskGetTickCount();

    for (;;) {
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(POWER_SAMPLE_INTERVAL_MS));

        power_sample_t sample = {0};
        sample.power_w = read_power_source_w();
        time_service_capture(&sample.sample_epoch_ms, NULL, &sample.time_valid);

        device_config_t config;
        if (device_config_get(&config) == ESP_OK && config.limits_enabled) {
            sample.upper_triggered = sample.power_w > config.power_upper_w;
            sample.lower_triggered = sample.power_w < config.power_lower_w;
        }

        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_latest = sample;
        s_have_sample = true;
        xSemaphoreGive(s_lock);
    }
}

esp_err_t power_monitor_start(void)
{
    if (s_lock != NULL) {
        return ESP_OK;
    }
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(power_monitor_task, "power_mon", POWER_TASK_STACK, NULL,
                    POWER_TASK_PRIORITY, NULL) != pdPASS) {
        vSemaphoreDelete(s_lock);
        s_lock = NULL;
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "software sample source started, interval=%dms", POWER_SAMPLE_INTERVAL_MS);
    return ESP_OK;
}

esp_err_t power_monitor_get_latest(power_sample_t *out)
{
    if (out == NULL || s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool have_sample = s_have_sample;
    if (have_sample) {
        *out = s_latest;
    }
    xSemaphoreGive(s_lock);
    return have_sample ? ESP_OK : ESP_ERR_NOT_FOUND;
}
