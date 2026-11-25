#include "time_service.h"

#include <stdio.h>
#include <sys/time.h>
#include <time.h>
#include "esp_log.h"
#include "esp_event.h"
#include "esp_netif.h"        /* IP_EVENT / IP_EVENT_STA_GOT_IP */
#include "esp_sntp.h"
#include "esp_timer.h"
#include "wifi_mgr.h"

static const char *TAG = "time_service";
static bool s_sntp_started;

static void time_sync_notification(struct timeval *tv)
{
    (void)tv;
    ESP_LOGI(TAG, "system time synchronized");
}

static void start_sntp_once(void)
{
    if (s_sntp_started) {
        return;
    }
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_set_time_sync_notification_cb(time_sync_notification);
    esp_sntp_init();
    s_sntp_started = true;
    ESP_LOGI(TAG, "SNTP started");
}

static void ip_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)data;
    if (id == IP_EVENT_STA_GOT_IP) {
        start_sntp_once();
    }
}

esp_err_t time_service_init(void)
{
    esp_err_t err = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                               ip_event_handler, NULL);
    if (err != ESP_OK) {
        return err;
    }

    wifi_mgr_status_t status;
    if (wifi_mgr_status_get(&status) == ESP_OK && status.state == WIFI_MGR_CONNECTED) {
        start_sntp_once();
    }
    return ESP_OK;
}

void time_service_capture(int64_t *epoch_ms, uint64_t *uptime_ms, bool *time_valid)
{
    struct timeval now;
    gettimeofday(&now, NULL);

    if (epoch_ms) {
        *epoch_ms = (int64_t)now.tv_sec * 1000 + now.tv_usec / 1000;
    }
    if (uptime_ms) {
        *uptime_ms = (uint64_t)(esp_timer_get_time() / 1000);
    }
    if (time_valid) {
        /* 2020-01-01 之后的时间才视为可信,避免把上电默认时间当成真实时间 */
        *time_valid = now.tv_sec >= 1577836800;
    }
}

bool time_service_format_iso8601(int64_t epoch_ms, char *out, size_t out_size)
{
    if (out == NULL || out_size < 25) {
        return false;
    }

    time_t seconds = (time_t)(epoch_ms / 1000);
    int milliseconds = (int)(epoch_ms % 1000);
    struct tm utc;
    if (gmtime_r(&seconds, &utc) == NULL) {
        return false;
    }

    char base[24];
    if (strftime(base, sizeof(base), "%Y-%m-%dT%H:%M:%S", &utc) == 0) {
        return false;
    }
    return snprintf(out, out_size, "%s.%03dZ", base, milliseconds) > 0;
}
