#include "power_monitor.h"

#include "device_config.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "hlw8112.h"
#include "time_service.h"

#define POWER_SAMPLE_INTERVAL_MS  200
#define POWER_TASK_STACK          4096
#define POWER_TASK_PRIORITY       5

static const char *TAG = "power_monitor";
static SemaphoreHandle_t s_lock;
static power_sample_t s_latest;
static bool s_have_sample;

/**
 * @brief 读取 A 通道有功功率(工程值 W)。
 *
 * 真实采样源就是 HLW8112;如果芯片未初始化或 SPI 读失败,
 * 返回错误,任务保留上一帧有效值,不会把功率误写成 0。
 *
 * @param[out] power_w 输出 A 通道有功功率,单位 W;反向功率为负。
 * @return ESP_OK 成功;
 *         ESP_ERR_INVALID_ARG power_w 为空;
 *         ESP_ERR_INVALID_STATE HLW8112 未初始化或 A 通道未使能;
 *         其余为 SPI 传输错误码。
 * @note 这是一个薄封装,保留原任务中“采样源可替换”的调用点。
 */
static esp_err_t read_power_w(float *power_w)
{
    return hlw8112_read_power_w(HLW8112_CHANNEL_A, power_w);
}

/**
 * @brief 功率采样任务主循环。
 *
 * 每 POWER_SAMPLE_INTERVAL_MS 执行一次:
 *   1) 读取 A 通道有功功率;
 *   2) 读失败时保留上一帧有效值,并按固定间隔打印错误;
 *   3) 读一次 B 通道,只打 debug 日志(本版硬件 B 未接);
 *   4) 抓取采样时间,按 device_config 的上下限做越限判断;
 *   5) 在互斥锁内更新 s_latest 快照。
 *
 * @param[in] arg 任务参数,未使用。
 * @return 无(任务永不返回)。
 * @note 任务不依赖 Wi-Fi/MQTT;MQTT 只通过 power_monitor_get_latest() 取快照。
 */
static void power_monitor_task(void *arg)
{
    (void)arg;
    TickType_t last_wake = xTaskGetTickCount();
    uint32_t read_fail_count = 0;

    for (;;) {
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(POWER_SAMPLE_INTERVAL_MS));

        float power_w = 0.0f;
        esp_err_t err = read_power_w(&power_w);
        if (err != ESP_OK) {
            /* 芯片未焊/SPI 异常时每 50 次(约 10 秒)打印一次,避免刷屏。 */
            if ((read_fail_count++ % 50U) == 0U) {
                ESP_LOGW(TAG, "HLW8112 read failed: %s", esp_err_to_name(err));
            }
            continue;
        }
        read_fail_count = 0;

        /* B 通道已在 hlw8112_init() 中打开。本版硬件 IBP/IBN 悬空,
         * B 读数接近 0/噪声,这里只打 debug 日志,暂不进入上报协议;
         * 以后需要上报双通道时,再给 power_sample_t 和 MQTT JSON 加字段。 */
        float power_w_b = 0.0f;
        if (hlw8112_read_power_w(HLW8112_CHANNEL_B, &power_w_b) == ESP_OK) {
            ESP_LOGD(TAG, "P_A=%.3f W, P_B=%.3f W", power_w, power_w_b);
        }

        power_sample_t sample = {0};
        sample.power_w = power_w;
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

/**
 * @brief 启动功率采样任务。
 *
 * 创建互斥锁和采样任务。任务只负责从 HLW8112 取数、打时间戳、
 * 判断上下限并保存最新快照;不依赖 Wi-Fi/MQTT。
 *
  * @return ESP_OK 启动成功;
 *         ESP_ERR_NO_MEM 互斥锁或任务创建失败;
 *         ESP_OK(重复调用) 已启动时直接返回成功。
 * @note 必须在 spi_bus_init() 和 hlw8112_init() 之后调用。
 */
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
    ESP_LOGI(TAG, "HLW8112 sampling started, interval=%dms", POWER_SAMPLE_INTERVAL_MS);
    return ESP_OK;
}

/**
 * @brief 获取最新功率样本快照。
 *
 * 在互斥锁内复制 s_latest,调用者拿到的是独立副本,
 * 出锁后可以安全序列化到 MQTT/HTTP。
 *
 * @param[out] out 输出样本;必须由调用者提供内存。
 * @return ESP_OK 成功;
 *         ESP_ERR_NOT_FOUND 还没有产生第一个有效样本;
 *         ESP_ERR_INVALID_STATE out 为空或采样任务尚未启动。
 * @note 线程安全;MQTT 任务和 HTTP 任务可以并发调用。
 */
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