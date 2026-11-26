/*
 * ============================================================================
 * wifi_mgr.h - WiFi 管理模块(热点配网 + 上网共享)
 * ============================================================================
 *
 * 【模块职责】
 *   管理整机的 WiFi 行为,是"配网"业务的核心:
 *   1. 上电即开热点(softAP,永远在线),手机连上热点打开配网页面;
 *   2. 同时以 STA 身份连接用户路由器;AP+STA 双模并存;
 *   3. 开启 NAPT(NAT):连热点的手机可经 ESP 共享路由器网络上网;
 *   4. 保存用户连过的 WiFi 到 NVS(最多 5 条,含密码/企业用户名),供一键重连;
 *   5. 提供扫描、连接、状态查询等能力给 HTTP 层(web_portal)调用;
 *   6. 支持企业级 WiFi(802.1X / WPA2-Enterprise,PEAP+MSCHAPv2):
 *      扫描结果标记企业网络,连接时使用用户名+密码认证。
 *
 * 【连接状态机】
 *   IDLE(空闲) ──连接请求──> CONNECTING(连接中) ──GOT_IP──> CONNECTED(已连接)
 *                              │                     │
 *                              │                     └──意外断开──> RECONNECTING(重连中)
 *                              ├──失败──> FAILED(失败)                │
 *                              └──临时失败──> RECONNECTING ──GOT_IP──> CONNECTED
 *                                            (仅开机恢复/已连接后的断开)
 *
 * 【线程模型】
 *   - WiFi 事件在 esp_event 的任务上下文回调,只做轻量状态更新;
 *   - 连接超时由独立 FreeRTOS 任务(wait 任务)看护;
 *   - 本模块内部状态用互斥锁保护,HTTP 任务与事件任务并发安全;
 *   - 扫描是阻塞式(2~4 秒),只在 HTTP 请求线程内执行,
 *     由 s_scan_busy 标志保证同一时刻只有一个扫描在进行。
 */
#pragma once

#include <stdbool.h>   /* bool 类型 */
#include <stdint.h>    /* uint8_t 等定宽整型 */
#include "esp_err.h"  /* esp_err_t 错误码 */

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- 常量配置 ---------------- */

#define WIFI_MGR_AP_SSID       "ESP32S3-Setup"  /* 热点前缀,实际名称追加 12 位 MAC */
#define WIFI_MGR_AP_CHANNEL    1                /* 热点信道 */
#define WIFI_MGR_AP_MAX_CONN   4                /* 热点最大接入数 */
#define WIFI_MGR_HIST_MAX      5                /* 历史 WiFi 最多保存条数 */
#define WIFI_MGR_CONNECT_TIMEOUT_S  20          /* 单次连接最长时间(秒) */
#define WIFI_MGR_MAX_RETRIES   2                /* 瞬时错误的重试次数(密码错误不重试) */
#define WIFI_MGR_AP_NAME_LEN   33               /* SSID 最大长度(含结尾 0) */
#define WIFI_MGR_PASS_LEN      65               /* 密码最大长度(含结尾 0) */
#define WIFI_MGR_USER_LEN      65               /* 企业网络用户名最大长度(含结尾 0) */

/* ---------------- 类型定义 ---------------- */

/** 连接状态(见文件头状态机图) */
typedef enum {
    WIFI_MGR_IDLE = 0,       /* 空闲:未连接也未在连接中 */
    WIFI_MGR_CONNECTING,     /* 连接中:已发起连接,等待结果 */
    WIFI_MGR_CONNECTED,      /* 已连接:拿到 IP,可正常上网 */
    WIFI_MGR_RECONNECTING,   /* 重连中:开机恢复或意外断开后,后台自动重试 */
    WIFI_MGR_FAILED,         /* 失败:最近一次手动连接失败(含认证错误) */
} wifi_mgr_state_t;

/** 扫描结果里的一条 AP 信息(轻量结构,便于 JSON 序列化) */
typedef struct {
    char   ssid[WIFI_MGR_AP_NAME_LEN]; /* AP 名称 */
    int8_t rssi;                       /* 信号强度(dBm,越接近 0 越强) */
    bool   secure;                     /* 是否加密(false=开放网络) */
    bool   enterprise;                 /* 是否企业级网络(802.1X,需用户名+密码) */
} wifi_mgr_ap_t;

/** 状态快照:HTTP 层 /status 接口的数据来源 */
typedef struct {
    wifi_mgr_state_t state;                    /* 当前状态 */
    char   ssid[WIFI_MGR_AP_NAME_LEN];         /* 当前连接的 WiFi 名(CONNECTED 时有效) */
    char   ip[16];                             /* STA 的 IP 地址(CONNECTED 时有效) */
    char   error[64];                          /* 最近一次失败原因(FAILED 时有效;空串=无错误)
                                                * 锁内拷入结构,出锁后可安全序列化 */
    char   saved[WIFI_MGR_HIST_MAX][WIFI_MGR_AP_NAME_LEN]; /* 历史 WiFi 名(不含密码!) */
    uint8_t saved_count;                       /* 历史 WiFi 条数 */
} wifi_mgr_status_t;

/* ---------------- 对外接口 ---------------- */

/**
 * @brief 初始化 WiFi:AP+STA 双模、事件注册、历史加载、NAPT 使能。
 *        若历史中有保存过的 WiFi,会自动发起连接(上电即恢复联网)。
 * @return ESP_OK 成功。
 */
esp_err_t wifi_mgr_init(void);

/** 获取带唯一 MAC 后缀的实际 AP 名称,例如 ESP32S3-Setup-A4CF12E89A10。 */
const char *wifi_mgr_ap_ssid_get(void);

/**
 * @brief 扫描周边 WiFi(阻塞 2~4 秒,内部防重入)。
 * @param aps   输出数组,存放扫描结果
 * @param max   aps 数组容量
 * @param count 输出实际条数(按信号强度从强到弱排序,同名去重)
 * @return ESP_OK 成功;ESP_ERR_INVALID_STATE 表示上一次扫描尚未结束。
 */
esp_err_t wifi_mgr_scan(wifi_mgr_ap_t *aps, int max, int *count);

/**
 * @brief 用指定 SSID+密码发起连接(异步,立即返回)。
 * @param ssid     WiFi 名称
 * @param password 密码(开放网络传 NULL 或空串)
 * @return ESP_OK 已受理;ESP_ERR_INVALID_STATE 表示已有连接在进行中。
 */
esp_err_t wifi_mgr_connect(const char *ssid, const char *password);

/**
 * @brief 用企业级认证(802.1X / WPA2-Enterprise)连接 WiFi(异步,立即返回)。
 *        采用企业网络最常见的 PEAP + MSCHAPv2:只需用户名与密码,无需证书。
 * @param ssid     WiFi 名称
 * @param username 认证用户名(即企业账号,同时用作 EAP identity)
 * @param password 认证密码(不可为空)
 * @return ESP_OK 已受理;ESP_ERR_INVALID_ARG 参数缺失;
 *         ESP_ERR_INVALID_STATE 表示已有连接在进行中。
 */
esp_err_t wifi_mgr_connect_enterprise(const char *ssid, const char *username,
                                      const char *password);

/**
 * @brief 用历史保存的凭据连接指定 WiFi(一键重连)。
 *        个人网络用保存的密码,企业网络自动带上保存的用户名走 802.1X。
 * @param ssid 历史记录中的 WiFi 名
 * @return ESP_OK 已受理;ESP_ERR_NOT_FOUND 历史中无此 WiFi;
 *         ESP_ERR_INVALID_STATE 表示已有连接在进行中。
 */
esp_err_t wifi_mgr_connect_saved(const char *ssid);

/**
 * @brief 删除一条历史记录。
 * @param ssid 要删除的 WiFi 名
 * @return ESP_OK 成功(记录不存在也返回成功,幂等)。
 */
esp_err_t wifi_mgr_forget(const char *ssid);

/**
 * @brief 获取当前状态快照(线程安全)。
 * @param out 输出结构,由调用方提供内存
 * @return ESP_OK 成功。
 */
esp_err_t wifi_mgr_status_get(wifi_mgr_status_t *out);

#ifdef __cplusplus
}
#endif
