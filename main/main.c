/*
 * ============================================================================
 * hello_world_main.c - 主程序(启动编排层)
 * ============================================================================
 *
 * 【程序职责全景】
 *   本程序是一台"配网门户"设备,启动后提供:
 *   1. RS485 半双工总线 UART2(TX GPIO17/RX GPIO16, DIR GPIO33):
 *      接收帧入队,供后续 Modbus 协议层使用;
 *   2. WiFi 热点(ESP32-Setup,永远在线):手机连上热点即进入配网页;
 *   3. 配网页面:扫描 WiFi / 输密码连接 / 历史一键重连 / 显示当前网络;
 *   4. NAPT 网络共享:连接热点的手机可借 ESP 上网。
 *
 * 【分层结构(工程化)】
 *   hello_world_main.c(本文件)  ── 只做"初始化编排",不含业务细节
 *        ├── uart_bus    RS485 总线:UART2 收发与方向控制
 *        ├── spi_bus     HLW8112 计量芯片 SPI 总线
 *        ├── hlw8112     HLW8112 寄存器/功率读取驱动
 *        ├── wifi_mgr    WiFi 管理:AP/STA/NAPT/历史/状态机
 *        └── web_portal  配网页:HTTP 接口(页面在 storage/index.html)
 *
 * 【日志职责约定】
 *   - ESP_LOGx:系统/事件日志(带 TAG、级别、时间戳),本文件的日志 TAG 为 "main";
 *   - printf  :纯内容输出(如启动横幅),无日志格式。
 *
 * 【启动流程】
 *   app_main:
 *     1. 初始化 RS485 总线 UART2(失败即停机);
 *     2. 初始化 NVS(保存历史 WiFi 的存储);
 *     3. 初始化设备配置、HLW8112 SPI 总线/芯片并启动采样任务;
 *     4. 挂载 SPIFFS(配网页面的文件系统);
 *     5. 初始化 WiFi(AP+STA+NAPT+历史自动连接);
 *     6. 初始化 SNTP、MQTT 并启动 HTTP 配网门户;
 *     7. 启动外网连通性巡检(每 30 秒 printf 一次结果);
 *     8. 打印启动横幅(printf 展示)。
 */

#include <stdio.h>               /* printf:启动横幅等纯内容输出 */
#include <string.h>              /* strlen 等字符串操作 */
#include "esp_err.h"             /* 错误码与 ESP_ERROR_CHECK 宏 */
#include "esp_log.h"             /* 日志宏 */
#include "esp_spiffs.h"          /* SPIFFS 文件系统(存放配网页) */
#include "nvs_flash.h"           /* NVS 初始化(存放历史 WiFi) */
#include "uart_bus.h"            /* RS485 总线模块 */
#include "spi_bus.h"             /* HLW8112 SPI 总线 */
#include "wifi_mgr.h"            /* WiFi 管理模块 */
#include "web_portal.h"          /* 配网门户模块 */
#include "net_check.h"           /* 外网连通性巡检模块 */
#include "device_config.h"       /* 设备身份、MQTT 与上下限配置 */
#include "time_service.h"        /* SNTP 与采样时间 */
#include "power_monitor.h"       /* 独立功率采样任务 */
#include "hlw8112.h"             /* HLW8112 计量芯片驱动 */
#include "mqtt_service.h"        /* MQTT 最新样本上报 */

static const char *TAG = "main";   /* 本文件日志标签 */

/**
 * @brief 挂载 SPIFFS 文件系统(配网页面 index.html 的存储分区)。
 * @note  挂载失败按致命错误处理:没有页面,配网门户毫无意义,
 *        与其带病运行不如启动即停(快速暴露问题)。
 */
static void spiffs_mount_or_die(void)
{
    /* 挂载配置:挂载点 /storage、分区标签 storage(见 partitions.csv) */
    esp_vfs_spiffs_conf_t fs = {
        .base_path = WEB_BASE_PATH,          /* 页面经 /storage/index.html 访问 */
        .partition_label = "storage",        /* 对应 partitions.csv 里的分区名 */
        .max_files = 4,                      /* 同时打开文件数上限(页面读取足够) */
        .format_if_mount_failed = false,     /* 挂载失败不自动格式化:
                                               分区内容(页面)是构建时烧入的,
                                               格式化只会掩盖烧录问题 */
    };
    //调用 esp_vfs_spiffs_register(&fs) 完成 SPIFFS 挂载并将其注册进 ESP-IDF 的 VFS 层，之后才能用标准 C 文件接口（如 fopen("/storage/index.html", "r")）读写文件。
    ESP_ERROR_CHECK(esp_vfs_spiffs_register(&fs));
    /* ↑ ESP_ERROR_CHECK:出错时打印错误并重启,启动期配置错误应快速失败 */

    size_t total = 0, used = 0;
    esp_spiffs_info(fs.partition_label, &total, &used);
    ESP_LOGI(TAG, "SPIFFS mounted: %u/%u bytes used", (unsigned)used, (unsigned)total);
    /* ↑ 顺带打印分区用量,便于发现页面体积接近分区上限的问题 */
}

/**
 * @brief 程序入口:按依赖顺序编排各模块初始化。
 */
void app_main(void)
{
    // 只把 "wifi" 标签的日志级别提升到 WARN，抑制其 Info 输出
    esp_log_level_set("wifi", ESP_LOG_WARN);

    /* ================= 1. RS485 半双工总线 ================= */
    /* UART2:TX=GPIO17、RX=GPIO16、DIR=GPIO33(对应原理图隔离 RS485)。
     * 默认 R34/R35/R56 不焊时总线未接通,但外设初始化本身仍可正常完成。
     * 该模块独立于配网业务,放在最前面,后续模块失败也能通过日志报错 */
    ESP_ERROR_CHECK(uart_bus_init()); // 串口初始化函数返回类型必须是 esp_err_t，如果错误会打印信息，然后esp重启

    /* ================= 2. NVS 存储 ================= */
    /* NVS 用于保存历史 WiFi 列表(最多 5 条,含密码),必须最先初始化。
     * 注意:NVS 分区损坏(无空闲页)或版本升级时需擦除重建——
     * 这里按官方推荐做法处理:擦除后重新初始化 */
    esp_err_t err = nvs_flash_init();
    // ESP_ERR_NVS_NEW_VERSION_FOUND标识当前nvs的数据格式与当前固件的nvs驱动不匹配，所以直接情况数据重新初始化
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) 
    {
        ESP_LOGW(TAG, "NVS damaged, erasing and retrying...");
        ESP_ERROR_CHECK(nvs_flash_erase());   /* 擦除整个 NVS 分区 */
        ESP_ERROR_CHECK(nvs_flash_init());    /* 重新初始化 */
    } 
    else 
    {
        ESP_ERROR_CHECK(err);                 /* 其他错误直接致命 */
    }

    /* ================= 3. 设备配置、HLW8112 与独立采样 ================= */
    /* 顺序:SPI 总线 → HLW8112 初始化 → 采样任务。
     * 芯片初始化失败不致命:配网门户和 MQTT 仍可工作,
     * 采样任务会持续报读失败,便于现场判断是接线还是芯片问题。 */
    ESP_ERROR_CHECK(device_config_init());
    ESP_ERROR_CHECK(spi_bus_init());
    esp_err_t hlw_err = hlw8112_init();
    if (hlw_err != ESP_OK) {
        ESP_LOGW(TAG, "HLW8112 init failed: %s (portal/MQTT continue)",
                 esp_err_to_name(hlw_err));
    }
    ESP_ERROR_CHECK(power_monitor_start());

    /* ================= 4. SPIFFS(配网页面) ================= */
    spiffs_mount_or_die();

    /* ================= 5. WiFi(AP+STA+NAPT+历史自动连接) ================= */
    /* wifi_mgr_init 内部完成:
     *   - 热点 ESP32-Setup 上线(永远在线);
     *   - STA 空配置待命;
     *   - 若历史有记录,自动连接最近一条;
     *   - 开启 NAPT,热点用户可借 ESP 上网 */
    ESP_ERROR_CHECK(wifi_mgr_init());

    /* ================= 6. 时间、MQTT 与 HTTP 服务 ================= */
    ESP_ERROR_CHECK(time_service_init());
    ESP_ERROR_CHECK(mqtt_service_init());
    ESP_ERROR_CHECK(web_portal_start());

    /* ================= 7. 外网连通性巡检 ================= */
    /* 每 30 秒探测一次外网,printf 输出成功/失败,常驻后台任务 */
    ESP_ERROR_CHECK(net_check_start());

    /* ================= 8. 启动横幅 ================= */
    /* 纯内容输出,无 TAG/级别/时间戳,用 printf 而非 ESP_LOG。
     * console 走 UART0(GPIO1/GPIO3,经 H1 排针外接 USB-TTL);
     * 经典 ESP32 没有 USB-Serial-JTAG 通道,烧录/日志都走这一路 */
    ESP_LOGI(TAG, "setup portal ready at http://192.168.4.1");

    printf("\n"
           "========================================\n"
           " ESP32 Wi-Fi Setup Portal\n"
           " AP : %s (http://192.168.4.1)\n"
           " BUS: RS485 UART2 GPIO17(TX)/GPIO16(RX), DIR GPIO33 @115200\n"
           " SPI: HLW8112 SCLK18/MOSI23/MISO19/CS25 @500kHz\n"
           " PWR: HLW8112 A+B channels, PGA A/B=8, U=1\n"
           "========================================\n\n",
           wifi_mgr_ap_ssid_get());

    printf(" Open OCD exame\n");
}
