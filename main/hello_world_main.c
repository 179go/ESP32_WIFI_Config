#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_spiffs.h"
#include "esp_wifi.h"
#include "esp_http_server.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "uart_bus.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"

#define WIFI_UP BIT0
#define WIFI_FAIL BIT1
#define MAX_RETRIES 6
static const char *TAG = "wifi_setup";
static EventGroupHandle_t wifi_events;
static volatile bool connect_pending;
static int retries;
static char pending_ssid[33], pending_password[65];
static volatile bool scan_busy;

static esp_err_t reply(httpd_req_t *r, const char *status, const char *json);

static esp_err_t scan_get(httpd_req_t *r)
{
    if (scan_busy) return reply(r, "503 Service Unavailable", "{\"error\":\"scan_busy\"}");
    scan_busy = true;
    wifi_scan_config_t cfg = {.show_hidden = false, .scan_type = WIFI_SCAN_TYPE_ACTIVE};
    esp_err_t err = esp_wifi_scan_start(&cfg, true);
    uint16_t count = 0;
    if (err == ESP_OK) err = esp_wifi_scan_get_ap_num(&count);
    if (err != ESP_OK) { scan_busy = false; return reply(r, "503 Service Unavailable", "{\"error\":\"scan_failed\"}"); }
    if (count > 40) count = 40;
    wifi_ap_record_t records[40];
    if (count && esp_wifi_scan_get_ap_records(&count, records) != ESP_OK) { scan_busy = false; return reply(r, "503 Service Unavailable", "{\"error\":\"scan_failed\"}"); }
    char json[4096]; size_t used = 0;
    used += snprintf(json + used, sizeof(json) - used, "{\"networks\":[");
    for (int i = 0; i < count && used < sizeof(json) - 100; i++) {
        char name[33]; size_t k = 0;
        for (; k < 32 && records[i].ssid[k]; k++) {
            unsigned char c = records[i].ssid[k];
            name[k] = (c == '"' || c == '\\' || c < 32) ? '_' : (char)c;
        }
        name[k] = 0;
        used += snprintf(json + used, sizeof(json) - used,
            "%s{\"ssid\":\"%s\",\"rssi\":%d,\"secure\":%s}",
            i ? "," : "", name, records[i].rssi,
            records[i].authmode == WIFI_AUTH_OPEN ? "false" : "true");
    }
    snprintf(json + used, sizeof(json) - used, "]}");
    scan_busy = false;
    return reply(r, "200 OK", json);
}

static bool decode(const char *src, char *dst, size_t cap)
{
    size_t n = 0;
    while (*src && *src != '&') {
        unsigned char c;
        if (*src == '+') { c = ' '; src++; }
        else if (*src == '%') {
            int a = isdigit((unsigned char)src[1]) ? src[1]-'0' : tolower((unsigned char)src[1])-'a'+10;
            int b = isdigit((unsigned char)src[2]) ? src[2]-'0' : tolower((unsigned char)src[2])-'a'+10;
            if (a < 0 || a > 15 || b < 0 || b > 15) return false;
            c = (a << 4) | b; src += 3;
        } else c = (unsigned char)*src++;
        if (!c || n + 1 >= cap) return false;
        dst[n++] = (char)c;
    }
    dst[n] = 0; return true;
}

static bool field(const char *body, const char *name, char *out, size_t cap)
{
    char key[20]; snprintf(key, sizeof(key), "%s=", name);
    const char *p = body;
    while (*p) {
        if (!strncmp(p, key, strlen(key))) return decode(p + strlen(key), out, cap);
        p = strchr(p, '&'); if (!p) break; p++;
    }
    return false;
}

static esp_err_t reply(httpd_req_t *r, const char *status, const char *json)
{
    httpd_resp_set_status(r, status); httpd_resp_set_type(r, "application/json; charset=utf-8");
    return httpd_resp_sendstr(r, json);
}

static esp_err_t root(httpd_req_t *r)
{
    FILE *f = fopen("/storage/index.html", "r");
    if (!f) return httpd_resp_send_err(r, HTTPD_500_INTERNAL_SERVER_ERROR, "storage/index.html missing");
    httpd_resp_set_type(r, "text/html; charset=utf-8");
    char buf[1024]; size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
        if (httpd_resp_send_chunk(r, buf, n) != ESP_OK) { fclose(f); return ESP_FAIL; }
    fclose(f); return httpd_resp_send_chunk(r, NULL, 0);
}

static esp_err_t status(httpd_req_t *r)
{
    EventBits_t b = xEventGroupGetBits(wifi_events);
    if (b & WIFI_UP) return reply(r, "200 OK", "{\"connected\":true}");
    if (b & WIFI_FAIL) return reply(r, "200 OK", "{\"connected\":false,\"failed\":true}");
    return reply(r, "200 OK", "{\"connected\":false,\"connecting\":true}");
}

static void wait_connection(void *arg)
{
    (void)arg;
    EventBits_t b = xEventGroupWaitBits(wifi_events, WIFI_UP|WIFI_FAIL, pdFALSE, pdFALSE, pdMS_TO_TICKS(30000));
    connect_pending = false;
    if (b & WIFI_UP) {
        nvs_handle_t h;
        if (nvs_open("wifi", NVS_READWRITE, &h) == ESP_OK) {
            esp_err_t e = nvs_set_str(h,"ssid",pending_ssid);
            if (e == ESP_OK) e = nvs_set_str(h,"password",pending_password);
            if (e == ESP_OK) e = nvs_commit(h);
            if (e != ESP_OK) ESP_LOGE(TAG,"Unable to persist credentials: %s",esp_err_to_name(e));
            nvs_close(h);
        }
        ESP_LOGI(TAG,"Wi-Fi connected; normal function can start now");
    } else { xEventGroupSetBits(wifi_events,WIFI_FAIL); ESP_LOGW(TAG,"Wi-Fi failed; old saved credentials retained"); }
    vTaskDelete(NULL);
}

static esp_err_t connect_post(httpd_req_t *r)
{
    if (connect_pending) return reply(r,"503 Service Unavailable","{\"message\":\"正在连接，请稍候\"}");
    if (r->content_len <= 0 || r->content_len >= 256) return reply(r,"400 Bad Request","{\"message\":\"表单数据无效\"}");
    char body[256]={0}; int got=0;
    while (got < r->content_len) { int n=httpd_req_recv(r,body+got,r->content_len-got); if(n<=0)return ESP_FAIL; got+=n; }
    if (!field(body,"ssid",pending_ssid,sizeof(pending_ssid)) || !pending_ssid[0] ||
        !field(body,"password",pending_password,sizeof(pending_password)))
        return reply(r,"400 Bad Request","{\"message\":\"SSID 或密码格式无效\"}");
    wifi_config_t cfg={0}; strlcpy((char*)cfg.sta.ssid,pending_ssid,sizeof(cfg.sta.ssid));
    strlcpy((char*)cfg.sta.password,pending_password,sizeof(cfg.sta.password));
    xEventGroupClearBits(wifi_events,WIFI_UP|WIFI_FAIL); retries=0; connect_pending=true;
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA,&cfg)); ESP_ERROR_CHECK(esp_wifi_connect());
    if(xTaskCreate(wait_connection,"wifi_wait",4096,NULL,5,NULL)!=pdPASS){connect_pending=false;return reply(r,"503 Service Unavailable","{\"message\":\"系统繁忙\"}");}
    return reply(r,"200 OK","{\"message\":\"正在连接\"}");
}

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;(void)data;
    if(base==WIFI_EVENT && id==WIFI_EVENT_STA_DISCONNECTED){
        if(retries++ < MAX_RETRIES) esp_wifi_connect();
        else {xEventGroupSetBits(wifi_events,WIFI_FAIL); if(!connect_pending) ESP_LOGW(TAG,"Saved network unavailable; setup portal remains available");}
    } else if(base==IP_EVENT && id==IP_EVENT_STA_GOT_IP){retries=0;xEventGroupClearBits(wifi_events,WIFI_FAIL);xEventGroupSetBits(wifi_events,WIFI_UP);}
}

void app_main(void)
{
    /* 业务串口 UART1(排针 J1:Pin3=GPIO4(TX), Pin4=GPIO5(RX)):接收外部消息并回显,
     * 独立模块,失败即中止启动,避免带病运行 */
    ESP_ERROR_CHECK(uart_bus_init());

    esp_err_t e=nvs_flash_init();
    if(e==ESP_ERR_NVS_NO_FREE_PAGES||e==ESP_ERR_NVS_NEW_VERSION_FOUND){ESP_ERROR_CHECK(nvs_flash_erase());ESP_ERROR_CHECK(nvs_flash_init());}else ESP_ERROR_CHECK(e);
    wifi_events=xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_ap();esp_netif_create_default_wifi_sta();
    wifi_init_config_t init=WIFI_INIT_CONFIG_DEFAULT();ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT,ESP_EVENT_ANY_ID,wifi_event,NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT,IP_EVENT_STA_GOT_IP,wifi_event,NULL));

    esp_vfs_spiffs_conf_t fs={.base_path="/storage",.partition_label="storage",.max_files=4,.format_if_mount_failed=false};
    ESP_ERROR_CHECK(esp_vfs_spiffs_register(&fs));
    wifi_config_t ap={0};strlcpy((char*)ap.ap.ssid,"ESP32S3-Setup",sizeof(ap.ap.ssid));
    ap.ap.ssid_len=strlen((char*)ap.ap.ssid);ap.ap.channel=1;ap.ap.max_connection=4;ap.ap.authmode=WIFI_AUTH_OPEN;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP,&ap));
    ESP_ERROR_CHECK(esp_wifi_start());

    httpd_config_t hc=HTTPD_DEFAULT_CONFIG();httpd_handle_t server;ESP_ERROR_CHECK(httpd_start(&server,&hc));
    httpd_uri_t u1={.uri="/",.method=HTTP_GET,.handler=root};
    httpd_uri_t u2={.uri="/connect",.method=HTTP_POST,.handler=connect_post};
    httpd_uri_t u3={.uri="/status",.method=HTTP_GET,.handler=status};
    httpd_uri_t u4={.uri="/scan",.method=HTTP_GET,.handler=scan_get};
    ESP_ERROR_CHECK(httpd_register_uri_handler(server,&u1));ESP_ERROR_CHECK(httpd_register_uri_handler(server,&u2));ESP_ERROR_CHECK(httpd_register_uri_handler(server,&u3));ESP_ERROR_CHECK(httpd_register_uri_handler(server,&u4));

    char ssid[33]={0},pass[65]={0};size_t sl=sizeof(ssid),pl=sizeof(pass);nvs_handle_t h;
    if(nvs_open("wifi",NVS_READONLY,&h)==ESP_OK){
        if(nvs_get_str(h,"ssid",ssid,&sl)==ESP_OK && nvs_get_str(h,"password",pass,&pl)==ESP_OK && ssid[0]){
            wifi_config_t sta={0};strlcpy((char*)sta.sta.ssid,ssid,sizeof(sta.sta.ssid));strlcpy((char*)sta.sta.password,pass,sizeof(sta.sta.password));
            ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA,&sta));ESP_ERROR_CHECK(esp_wifi_connect());ESP_LOGI(TAG,"Trying saved Wi-Fi credentials");
        }
        nvs_close(h);
    }
    ESP_LOGI(TAG,"Connect to ESP32S3-Setup and open http://192.168.4.1");

    /* 业务信息横幅:纯内容展示,无 TAG/级别/时间戳,用 printf 而非 ESP_LOG。
     * console 当前双通道输出(USB1=UART0, USB2=USB-Serial-JTAG),两边均可见 */
    printf("\n========================================\n"
           " ESP32-S3 Wi-Fi Setup Portal\n"
           " AP : ESP32S3-Setup (http://192.168.4.1)\n"
           " BUS: UART1 GPIO4(TX)/GPIO5(RX) @115200 (J1 Pin3/Pin4)\n"
           "========================================\n\n");
}
