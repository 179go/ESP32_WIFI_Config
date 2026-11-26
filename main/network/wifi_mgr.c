/*
 * ============================================================================
 * wifi_mgr.c - WiFi 管理模块实现
 * ============================================================================
 *
 * 【设计说明】见 wifi_mgr.h 文件头。本文件实现细节按下列顺序组织:
 *   1. 模块级静态数据(状态、锁、历史缓存);
 *   2. 历史记录管理(NVS 读写,最多 5 条);
 *   3. WiFi 事件回调(状态机推进);
 *   4. 连接看护任务(超时)与自动重连任务;
 *   5. 扫描实现;
 *   6. 对外接口实现。
 */

#include <stdio.h>               /* snprintf 等字符串格式化 */
#include <string.h>              /* strncmp/strlcpy/memset 等字符串操作 */
#include <stdlib.h>              /* qsort 排序 */
#include "freertos/FreeRTOS.h"   /* FreeRTOS 基础 API */
#include "freertos/task.h"       /* 任务 API:xTaskCreate/vTaskDelete */
#include "freertos/event_groups.h" /* 事件组:连接结果同步 */
#include "esp_log.h"             /* 日志宏 */
#include "esp_mac.h"             /* esp_read_mac:生成唯一 AP 后缀 */
#include "esp_wifi.h"            /* WiFi 驱动 API */
#include "esp_eap_client.h"      /* 企业级认证(802.1X)EAP 客户端 API */
#include "esp_event.h"           /* 事件循环 API */
#include "esp_netif.h"           /* 网络接口 API(NAPT/DNS/DHCP) */
#include "nvs.h"                 /* 非易失存储:保存历史 WiFi */
#include "nvs_flash.h"           /* NVS 初始化 */
#include "wifi_mgr.h"            /* 本模块对外接口 */

static const char *TAG = "wifi_mgr";   /* 日志标签 */

/* ---------------- 1. 模块级静态数据 ---------------- */

/* 事件组位定义:wait 任务等待连接结果用 */
#define EVT_CONNECTED  BIT0    /* 已连上(GOT_IP) */
#define EVT_FAILED     BIT1    /* 已失败(重试耗尽/致命错误) */

static EventGroupHandle_t s_evt;          /* 连接结果事件组 */
static esp_netif_t *s_ap_netif;           /* 热点网络接口(用于 NAPT/DNS) */
static esp_netif_t *s_sta_netif;          /* 站点网络接口(用于取 IP) */
static char s_ap_ssid[WIFI_MGR_AP_NAME_LEN]; /* 实际 AP 名称:前缀+完整 MAC */

static SemaphoreHandle_t s_lock;          /* 状态互斥锁:保护下方所有 s_ 变量 */

static wifi_mgr_state_t s_state = WIFI_MGR_IDLE;   /* 当前状态(状态机) */
static char   s_ssid[WIFI_MGR_AP_NAME_LEN];        /* 当前连接的 WiFi 名 */
static char   s_ip[16];                            /* 当前 STA 的 IP 字符串 */
static const char *s_error = NULL;                 /* 最近失败原因(指向静态字符串) */

/* 连接来源决定失败策略:手动连接快速报错;开机恢复允许后台重试 */
typedef enum {
    CONNECT_ORIGIN_MANUAL = 0,
    CONNECT_ORIGIN_BOOT,
    CONNECT_ORIGIN_RECONNECT,
} connect_origin_t;

static connect_origin_t s_connect_origin;  /* 当前/最近一次连接的来源 */
static bool s_auto_reconnect;              /* 自动重连任务是否存活,全部访问均需持锁 */
static bool s_switching;                   /* 是否正在"主动断开旧连接以切换网络" */
static int  s_retries;                     /* 当前连接的重试计数 */
static uint32_t s_connect_seq;             /* 连接代次:每次发起连接自增,
                                            * 看护任务只处理自己那一代的结果 */
static char s_pending_ssid[WIFI_MGR_AP_NAME_LEN];  /* 连接中的目标 SSID */
static char s_pending_pass[WIFI_MGR_PASS_LEN];     /* 连接中的目标密码 */
static char s_pending_user[WIFI_MGR_USER_LEN];     /* 连接中的企业认证用户名 */
static bool s_pending_enterprise;                  /* 连接中的目标是否为企业网络 */
static bool s_eap_enabled;                         /* EAP 客户端当前是否已启用 */
static volatile bool s_scan_busy;          /* 扫描防重入标志 */

/* ---------------- 2. 历史记录管理(NVS) ---------------- */

#define HIST_NAMESPACE   "wifi"            /* NVS 命名空间 */
#define HIST_KEY         "hist"            /* NVS 键名 */
#define HIST_MAGIC       0x57494832u       /* blob 魔数 'WIH2',防读到脏数据
                                            * (v2:新增企业网络用户名/标志位,旧版 v1 数据按无效丢弃) */

/* 历史记录 blob 格式:魔数 + 条数 + 条目数组 */
typedef struct {
    uint32_t magic;                                        /* 校验魔数 */
    uint8_t  count;                                        /* 有效条数 */
    struct {
        char ssid[WIFI_MGR_AP_NAME_LEN];                   /* WiFi 名 */
        char pass[WIFI_MGR_PASS_LEN];                      /* WiFi 密码 */
        char user[WIFI_MGR_USER_LEN];                      /* 企业认证用户名(个人网络为空) */
        uint8_t enterprise;                                /* 1=企业网络(802.1X) */
    } entries[WIFI_MGR_HIST_MAX];                          /* 最多 5 条 */
} wifi_hist_blob_t;

static wifi_hist_blob_t s_hist;   /* 历史记录的内存缓存(上电从 NVS 加载) */

/**
 * @brief 把内存中的历史记录写入 NVS(持久化)。
 * @note  调用者必须已持有 s_lock。
 */
static esp_err_t hist_save_locked(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(HIST_NAMESPACE, NVS_READWRITE, &h);
    /* ↑ 打开命名空间,不存在则自动创建 */
    if (err != ESP_OK) return err;

    err = nvs_set_blob(h, HIST_KEY, &s_hist, sizeof(s_hist));
    /* ↑ 整个结构作为二进制 blob 写入;SSID/密码是文本,blob 足够且简单 */
    if (err == ESP_OK) {
        err = nvs_commit(h);   /* NVS 修改需 commit 才会真正落盘 */
    }
    nvs_close(h);              /* 关闭句柄释放资源 */
    return err;
}

/**
 * @brief 从 NVS 加载历史记录到内存(上电时调用一次)。
 */
static void hist_load(void)
{
    memset(&s_hist, 0, sizeof(s_hist));   /* 先清零,避免读到半截旧数据 */

    nvs_handle_t h;
    if (nvs_open(HIST_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return;   /* 命名空间不存在(全新设备),视为空历史 */
    }

    size_t len = sizeof(s_hist);
    esp_err_t err = nvs_get_blob(h, HIST_KEY, &s_hist, &len);
    nvs_close(h);

    if (err != ESP_OK || len != sizeof(s_hist) ||
        s_hist.magic != HIST_MAGIC || s_hist.count > WIFI_MGR_HIST_MAX) {
        /* 读取失败/魔数不符/条数越界:一律按空历史处理,防止脏数据引发越界 */
        memset(&s_hist, 0, sizeof(s_hist));
        ESP_LOGW(TAG, "history load failed (err=%s), start with empty",
                 esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "history loaded: %u entries", (unsigned)s_hist.count);
}

/**
 * @brief 把某个 WiFi 提升到历史最前(无则插入,有则前移)。
 * @note  调用者必须已持有 s_lock;成功连接后才调用。
 */
static esp_err_t hist_touch_locked(const char *ssid, const char *pass,
                                   const char *user, bool enterprise)
{
    wifi_hist_blob_t next;
    memset(&next, 0, sizeof(next));
    next.magic = HIST_MAGIC;
    next.count = 0;

    /* 第一条放新记录(最近连接的在最前) */
    strlcpy(next.entries[0].ssid, ssid, sizeof(next.entries[0].ssid));
    strlcpy(next.entries[0].pass, pass ? pass : "", sizeof(next.entries[0].pass));
    strlcpy(next.entries[0].user, user ? user : "", sizeof(next.entries[0].user));
    next.entries[0].enterprise = enterprise ? 1 : 0;
    next.count = 1;

    /* 其余条目按原有顺序依次填入,跳过同名项(去重) */
    for (int i = 0; i < s_hist.count && next.count < WIFI_MGR_HIST_MAX; i++) {
        if (strncmp(s_hist.entries[i].ssid, ssid, sizeof(s_hist.entries[i].ssid)) == 0) {
            continue;   /* 同名旧记录丢弃(新记录已在最前) */
        }
        next.entries[next.count] = s_hist.entries[i];   /* 整条复制,含用户名/企业标志 */
        next.count++;
    }

    s_hist = next;                      /* 整结构赋值:更新内存缓存 */
    return hist_save_locked();          /* 立即落盘;失败必须让调用方知晓 */
}

/**
 * @brief 从历史记录中查找 WiFi,输出其密码与企业认证信息。
 * @return true 找到;false 不存在。
 * @note  调用者必须已持有 s_lock。
 */
static bool hist_find_locked(const char *ssid, char *pass_out, size_t pass_cap,
                             char *user_out, size_t user_cap, bool *enterprise_out)
{
    for (int i = 0; i < s_hist.count; i++) {
        if (strncmp(s_hist.entries[i].ssid, ssid, sizeof(s_hist.entries[i].ssid)) == 0) {
            if (pass_out) strlcpy(pass_out, s_hist.entries[i].pass, pass_cap);
            if (user_out) strlcpy(user_out, s_hist.entries[i].user, user_cap);
            if (enterprise_out) *enterprise_out = (s_hist.entries[i].enterprise != 0);
            return true;
        }
    }
    return false;
}

/**
 * @brief 从历史记录中删除一条。
 * @note  调用者必须已持有 s_lock。
 */
static esp_err_t hist_remove_locked(const char *ssid)
{
    wifi_hist_blob_t next;
    memset(&next, 0, sizeof(next));
    next.magic = HIST_MAGIC;

    for (int i = 0; i < s_hist.count; i++) {
        if (strncmp(s_hist.entries[i].ssid, ssid, sizeof(s_hist.entries[i].ssid)) == 0) {
            continue;   /* 跳过要删除的条目 */
        }
        next.entries[next.count] = s_hist.entries[i];
        next.count++;
    }
    s_hist = next;
    return hist_save_locked();
}

/* ---------------- 3. 事件回调:状态机推进 ---------------- */

/* 前置声明:自动重连任务定义在第 4 节(事件回调中需要引用它) */
static void auto_reconnect_task(void *arg);

/**
 * @brief 把 WiFi 断开原因码翻译成用户可读的中文提示。
 * @note  这里只列常见原因,其余走"原因码"兜底,前端会展示给用户。
 */
static const char *reason_to_str(wifi_err_reason_t reason)
{
    switch (reason) {
    case WIFI_REASON_NO_AP_FOUND:            return "未找到该 WiFi,请确认名称或信号范围";
    case WIFI_REASON_AUTH_FAIL:              return "认证失败:密码或账号错误";
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT: return "密码错误";
    case WIFI_REASON_HANDSHAKE_TIMEOUT:      return "路由器无响应(握手超时)";
    case WIFI_REASON_ASSOC_FAIL:             return "路由器拒绝了连接";
    case WIFI_REASON_ASSOC_LEAVE:            return "连接被路由器断开";
    case WIFI_REASON_NOT_AUTHED:             return "路由器未认证设备";
    case WIFI_REASON_AUTH_EXPIRE:            return "认证过期,请重新输入密码";
    default:                                 break;   /* 其余原因走统一兜底 */
    }
    static char buf[48];
    snprintf(buf, sizeof(buf), "连接失败(原因码 %d)", (int)reason);
    return buf;   /* 静态缓冲复用:单线程事件回调 + 锁内使用,安全 */
}

/**
 * @brief 判断断开原因是否属于"密码/身份"类致命错误。
 *        这类错误重试毫无意义,应立即失败并把原因告诉用户。
 */
static bool reason_is_fatal(wifi_err_reason_t reason)
{
    return reason == WIFI_REASON_NO_AP_FOUND ||
           reason == WIFI_REASON_AUTH_FAIL ||
           reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT ||
           reason == WIFI_REASON_HANDSHAKE_TIMEOUT ||
           reason == WIFI_REASON_NOT_AUTHED ||
           reason == WIFI_REASON_AUTH_EXPIRE;
}

/**
 * @brief 进入自动重连状态并创建唯一的后台重连任务。
 * @note  调用者必须已持有 s_lock。连接代次递增后,旧的超时任务会自动失效。
 */
static esp_err_t start_auto_reconnect_locked(const char *message)
{
    if (s_auto_reconnect) {
        return ESP_OK;
    }

    s_state = WIFI_MGR_RECONNECTING;
    s_connect_origin = CONNECT_ORIGIN_RECONNECT;
    s_switching = false;
    s_retries = 0;
    s_ip[0] = '\0';
    s_error = message;
    s_auto_reconnect = true;

    uint32_t seq = ++s_connect_seq;
    /* 唤醒可能仍在等待本次连接结果的 watchdog;代次已变化,它只会退出 */
    xEventGroupSetBits(s_evt, EVT_FAILED);

    if (xTaskCreate(auto_reconnect_task, "wifi_rc", 4096,
                    (void *)(uintptr_t)seq, 4, NULL) != pdPASS) {
        s_auto_reconnect = false;
        s_state = WIFI_MGR_FAILED;
        s_error = "系统繁忙,无法启动自动重连";
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "auto reconnect scheduled for '%s'", s_pending_ssid);
    return ESP_OK;
}

/**
 * @brief WiFi/IP 事件回调(在 esp_event 任务上下文执行)。
 * @note  回调内只做状态更新与重连决策,绝不阻塞;
 *        共享状态全部在 s_lock 保护下修改。
 */
static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;

    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        /* ================= 断开事件 ================= */
        wifi_event_sta_disconnected_t *ev =
            (wifi_event_sta_disconnected_t *)data;   /* 内含断开原因码 */

        xSemaphoreTake(s_lock, portMAX_DELAY);       /* 进入临界区 */

        if (s_switching) {
            /* ---- 主动断开旧连接以切换网络 ----
             * 这不是故障:忽略本次断开,改用刚下发的新配置发起连接。
             * 状态保持 CONNECTING,由 wait 任务继续看护结果 */
            s_switching = false;
            esp_wifi_connect();
        } else if (s_state == WIFI_MGR_CONNECTING) {
            /* ---- 主动连接过程中断开 ----
             * 开机恢复时 NO_AP_FOUND 往往是路由器尚未就绪,转入后台重连;
             * 手动连接的密码/认证错误仍立即失败,避免无意义地反复认证 */
            if (s_connect_origin == CONNECT_ORIGIN_BOOT &&
                ev->reason == WIFI_REASON_NO_AP_FOUND) {
                start_auto_reconnect_locked(reason_to_str(ev->reason));
            } else if (reason_is_fatal(ev->reason)) {
                s_error = reason_to_str(ev->reason);
                s_state = WIFI_MGR_FAILED;
                s_ip[0] = '\0';
                xEventGroupSetBits(s_evt, EVT_FAILED);   /* 唤醒 wait 任务 */
                ESP_LOGW(TAG, "connect fatal: %s", s_error);
            } else if (++s_retries < WIFI_MGR_MAX_RETRIES) {
                esp_wifi_connect();                     /* 瞬时错误:重试 */
                ESP_LOGW(TAG, "connect retry %d/%d (reason %d)",
                         s_retries, WIFI_MGR_MAX_RETRIES, (int)ev->reason);
            } else if (s_connect_origin == CONNECT_ORIGIN_BOOT) {
                start_auto_reconnect_locked(reason_to_str(ev->reason));
            } else {
                s_error = reason_to_str(ev->reason);
                s_state = WIFI_MGR_FAILED;
                s_ip[0] = '\0';
                xEventGroupSetBits(s_evt, EVT_FAILED);
                ESP_LOGW(TAG, "connect gave up: %s", s_error);
            }
        } else if (s_state == WIFI_MGR_CONNECTED) {
            /* ---- 已连接后意外断开:后台重连,UI 显示 RECONNECTING ---- */
            start_auto_reconnect_locked("网络已断开,正在自动重连…");
        }
        /* RECONNECTING 下的后续断开由常驻重连任务按周期处理 */

        xSemaphoreGive(s_lock);                     /* 退出临界区 */
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        /* ================= 拿到 IP:连接成功 ================= */
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;

        xSemaphoreTake(s_lock, portMAX_DELAY);

        s_retries = 0;                              /* 清重试计数 */
        s_auto_reconnect = false;                   /* 停止自动重连 */
        s_switching = false;                        /* 切网流程已结束 */
        s_state = WIFI_MGR_CONNECTED;               /* 状态:已连接 */
        strlcpy(s_ssid, s_pending_ssid, sizeof(s_ssid));
        esp_ip4addr_ntoa(&ev->ip_info.ip, s_ip, sizeof(s_ip));
        /* ↑ 把 IP 结构转成 "192.168.x.x" 字符串,前端展示。
         *   IDF 5.4 起该函数签名变为 (addr, buf, buflen):
         *   调用方提供缓冲,不再返回内部静态区(线程更安全) */

        /* 连接成功 → 写入历史记录(去重、置顶、持久化) */
        esp_err_t hist_err = hist_touch_locked(s_pending_ssid, s_pending_pass,
                                               s_pending_user, s_pending_enterprise);
        if (hist_err != ESP_OK) {
            /* 不阻断已建立的网络连接,但必须暴露"重启后可能丢失历史"的问题 */
            ESP_LOGW(TAG, "history save failed: %s", esp_err_to_name(hist_err));
        }

        xEventGroupSetBits(s_evt, EVT_CONNECTED);    /* 唤醒 wait 任务 */
        xSemaphoreGive(s_lock);

        ESP_LOGI(TAG, "connected to '%s', ip=%s", s_pending_ssid, s_ip);
    }
}

/* ---------------- 4. 连接看护任务与自动重连 ---------------- */

/**
 * @brief 连接等待任务:看护一次连接的最终结果。
 *        等待 CONNECTED|FAILED 事件,超时则判失败。
 *        作用:即使用户一直不看界面,连接流程也能在 20 秒内收敛,
 *        避免 connect_pending 永远卡死导致后续连接被拒绝。
 */
static void wait_connection(void *arg)
{
    /* 连接代次由 connect_locked 通过 arg 传入:只有"自己这一代"的看护任务
     * 才允许判超时,避免旧任务把后来发起的新连接误判/误断开 */
    uint32_t my_seq = (uint32_t)(uintptr_t)arg;

    EventBits_t bits = xEventGroupWaitBits(s_evt, EVT_CONNECTED | EVT_FAILED,
                                           pdTRUE, pdFALSE,
                                           pdMS_TO_TICKS(WIFI_MGR_CONNECT_TIMEOUT_S * 1000));
    /* ↑ pdTRUE=退出时清位:事件位跨次连接复用,不清会残留旧结果,
     *   导致下一次连接的看护任务"立刻返回",失去超时保护 */
    /* ↑ 等待任一结果位,最多等 20 秒 */

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_state == WIFI_MGR_CONNECTING && s_connect_seq == my_seq &&
        !(bits & (EVT_CONNECTED | EVT_FAILED))) {
        /* 超时:事件位没等到、代次仍是自己、且仍在连接中 */
        esp_wifi_disconnect();      /* 停止底层连接动作,后续断开事件不会误判 */
        if (s_connect_origin == CONNECT_ORIGIN_BOOT) {
            /* 开机时路由器可能尚未就绪,恢复任务不能因为一次超时就永久停止 */
            start_auto_reconnect_locked("首次连接超时,正在后台重试…");
        } else {
            s_switching = false;
            s_state = WIFI_MGR_FAILED;
            s_ip[0] = '\0';
            s_error = "连接超时,请检查路由器状态后重试";
            ESP_LOGW(TAG, "connect timeout after %ds", WIFI_MGR_CONNECT_TIMEOUT_S);
        }
    }
    xSemaphoreGive(s_lock);
    vTaskDelete(NULL);   /* 任务自杀:本任务仅执行一次 */
}

/**
 * @brief 自动重连任务:已连接后意外断开时,每隔 5 秒尝试一次。
 *        连接成功(GOT_IP)会清除 s_auto_reconnect,本任务随之退出。
 */
static void auto_reconnect_task(void *arg)
{
    const uint32_t my_seq = (uint32_t)(uintptr_t)arg;
    ESP_LOGI(TAG, "auto reconnect loop started");

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(5000));   /* 间隔 5 秒,避免高频打路由器 */

        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (!s_auto_reconnect || s_state != WIFI_MGR_RECONNECTING ||
            s_connect_seq != my_seq) {
            /* 已连上,或用户发起了新连接:本任务不得再操作新的 STA 配置 */
            xSemaphoreGive(s_lock);
            break;
        }

        char ssid[WIFI_MGR_AP_NAME_LEN];
        strlcpy(ssid, s_pending_ssid, sizeof(ssid));
        /* 与 connect_locked() 共用同一把锁,避免旧重连任务和新连接交叉调用驱动 */
        esp_err_t err = esp_wifi_connect();
        xSemaphoreGive(s_lock);

        if (err != ESP_OK) {
            ESP_LOGW(TAG, "auto reconnect attempt -> %s failed: %s",
                     ssid, esp_err_to_name(err));
        } else {
            ESP_LOGI(TAG, "auto reconnect attempt -> %s", ssid);
        }
    }
    vTaskDelete(NULL);
}

/* ---------------- 5. 扫描实现 ---------------- */

/**
 * @brief 判断认证方式是否属于企业级(802.1X)网络。
 *        这类网络没有共享密码,必须提供用户名+密码(EAP)才能连接。
 */
static bool authmode_is_enterprise(wifi_auth_mode_t mode)
{
    return mode == WIFI_AUTH_WPA2_ENTERPRISE ||   /* WPA2 企业版(最常见) */
           mode == WIFI_AUTH_WPA3_ENTERPRISE ||   /* WPA3 企业版 */
           mode == WIFI_AUTH_WPA2_WPA3_ENTERPRISE ||
           mode == WIFI_AUTH_WPA_ENTERPRISE ||
           mode == WIFI_AUTH_WPA3_ENT_192;
}

/**
 * @brief 扫描结果比较函数(qsort 用):信号强(RSSI 大)的排前面。
 */
static int ap_cmp(const void *a, const void *b)
{
    const wifi_mgr_ap_t *pa = a, *pb = b;
    return (int)pb->rssi - (int)pa->rssi;   /* 降序:rssi 越接近 0 越强 */
}

/**
 * @brief 执行一次 WiFi 扫描(阻塞式)。
 * @note  静态缓冲 + s_scan_busy 防重入,保证同一时刻只有一个扫描;
 *        esp_http_server 是单线程处理请求,天然串行,此设计已足够。
 */
esp_err_t wifi_mgr_scan(wifi_mgr_ap_t *aps, int max, int *count)
{
    /* ---- 参数与重入防御 ---- */
    if (aps == NULL || count == NULL || max <= 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_scan_busy) {
        /* 上一次扫描未完成:直接拒绝,前端会提示"请稍后再试" */
        return ESP_ERR_INVALID_STATE;
    }

    /* 连接过程中禁止扫描:主动扫描会占用射频 2~4 秒,
     * 可能打断握手(尤其企业 802.1X)导致连接超时 */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool connecting_now = (s_state == WIFI_MGR_CONNECTING ||
                           s_state == WIFI_MGR_RECONNECTING);
    xSemaphoreGive(s_lock);
    if (connecting_now) {
        return ESP_ERR_INVALID_STATE;
    }

    s_scan_busy = true;

    /* 原始扫描记录用静态数组:避免大数组(约 60*172B≈10KB)压在任务栈上 */
    static wifi_ap_record_t records[40];

    esp_err_t err = ESP_OK;
    *count = 0;

    /* ---- 发起扫描(阻塞模式:函数返回即扫描完成)----
     * 缩短各信道停留时间(100~300ms),整轮扫描约 2~4 秒 */
    wifi_scan_config_t cfg = {
        .show_hidden = false,                        /* 不扫描隐藏网络 */
        .scan_type   = WIFI_SCAN_TYPE_ACTIVE,        /* 主动扫描(发探测帧,结果更全) */
        .scan_time.active.min = 100,                 /* 每信道最短停留 100ms */
        .scan_time.active.max = 300,                 /* 每信道最长停留 300ms */
    };
    err = esp_wifi_scan_start(&cfg, true);           /* true=阻塞等待完成 */
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "scan start failed: %s", esp_err_to_name(err));
        s_scan_busy = false;
        return err;
    }

    /* ---- 取结果:先问数量,再一次性读回 ---- */
    uint16_t num = 0;
    if (esp_wifi_scan_get_ap_num(&num) != ESP_OK) {
        s_scan_busy = false;
        return ESP_FAIL;
    }
    if (num > sizeof(records) / sizeof(records[0])) {
        num = sizeof(records) / sizeof(records[0]);  /* 截断到缓冲容量 */
    }
    if (num > 0) {
        if (esp_wifi_scan_get_ap_records(&num, records) != ESP_OK) {
            s_scan_busy = false;
            return ESP_FAIL;
        }
    }

    /* ---- 转换 + 同名去重(保留信号最强的一条)---- */
    int out = 0;   /* 输出条数 */
    for (int i = 0; i < num && out < max; i++) {
        const wifi_ap_record_t *r = &records[i];

        /* SSID 为空串的路由器跳过(没意义,前端也无法显示) */
        if (r->ssid[0] == '\0') continue;

        bool dup = false;   /* 是否与已输出条目同名 */
        for (int j = 0; j < out; j++) {
            if (strncmp(aps[j].ssid, (const char *)r->ssid, sizeof(aps[j].ssid)) == 0) {
                dup = true;
                break;
            }
        }
        if (dup) continue;   /* 同名已收录(驱动一般按信号排序,先到者强) */

        strlcpy(aps[out].ssid, (const char *)r->ssid, sizeof(aps[out].ssid));
        aps[out].rssi       = r->rssi;
        aps[out].secure     = (r->authmode != WIFI_AUTH_OPEN);  /* 非开放即加密 */
        aps[out].enterprise = authmode_is_enterprise(r->authmode);
        out++;
    }
    *count = out;

    /* ---- 按信号强度从强到弱排序,前端直接展示即可 ---- */
    qsort(aps, out, sizeof(aps[0]), ap_cmp);

    s_scan_busy = false;
    ESP_LOGI(TAG, "scan done: %d APs", out);
    return ESP_OK;
}

/* ---------------- 6. 对外接口实现 ---------------- */

/**
 * @brief 配置并启用企业级认证(PEAP + MSCHAPv2)。
 *        使用企业网络最通用的组合:只需用户名/密码,不需要服务器证书,
 *        连公司 WiFi 这类"账号+密码"的 802.1X 网络可直接使用。
 * @note  调用者必须已持有 s_lock,且已把目标 SSID 写入 STA 配置。
 */
static esp_err_t eap_apply_locked(const char *user, const char *pass)
{
    esp_err_t err;

    /* identity 与 username 都用企业账号:PEAP 外层身份与内层身份一致,
     * 这是大多数公司网络(如 AD 域认证)的通用做法 */
    err = esp_eap_client_set_identity((const unsigned char *)user, strlen(user));
    if (err == ESP_OK) {
        err = esp_eap_client_set_username((const unsigned char *)user, strlen(user));
    }
    if (err == ESP_OK) {
        err = esp_eap_client_set_password((const unsigned char *)pass, strlen(pass));
    }
    if (err == ESP_OK) {
        /* 企业 WiFi 最常用 PEAP;内层认证 Microsoft 服务器多为 MSCHAPv2,
         * 驱动在 PEAP 下默认走 MSCHAPv2,无需额外指定 phase2 */
        err = esp_eap_client_set_eap_methods(ESP_EAP_TYPE_PEAP);
    }
    if (err == ESP_OK) {
        err = esp_wifi_sta_enterprise_enable();
    }
    if (err == ESP_OK) {
        s_eap_enabled = true;
    }
    return err;
}

/**
 * @brief 发起连接(个人密码版 / 企业用户名版 / 历史记录版共用的内部实现)。
 * @param ssid       WiFi 名称
 * @param pass       密码(企业网络为认证密码)
 * @param user       企业认证用户名(个人网络传 NULL)
 * @param enterprise 是否企业级网络(802.1X)
 * @param origin     手动连接或开机恢复,决定临时失败后的重试策略
 * @note  调用者必须已持有 s_lock。
 */
static esp_err_t connect_locked(const char *ssid, const char *pass,
                                const char *user, bool enterprise,
                                connect_origin_t origin)
{
    const char *user_str = user ? user : "";

    if (s_state == WIFI_MGR_CONNECTING) {
        /* 已有连接在进行中:拒绝新请求;RECONNECTING 允许用户手动切换网络 */
        return ESP_ERR_INVALID_STATE;
    }

    /* ---- 已连在该 WiFi 上:直接返回成功,不重复连接 ----
     * 用户在配网页再次选择"当前正在用的 WiFi"时,底层已处于连接状态:
     * esp_wifi_connect() 会被驱动拒绝或静默忽略,而状态机却已置为
     * CONNECTING,于是 20 秒后被判"超时失败"——实际链路仍在线,
     * 出现"页面显示失败但手机还能上网"的错乱;更严重的是状态离开
     * CONNECTED 后,后续意外断开不会再触发自动重连。
     * 因此 SSID、密码、认证方式都一致时直接短路,保持 CONNECTED 不动 */
    if (s_state == WIFI_MGR_CONNECTED &&
        s_pending_enterprise == enterprise &&
        strncmp(s_pending_ssid, ssid, sizeof(s_pending_ssid)) == 0 &&
        strncmp(s_pending_pass, pass ? pass : "", sizeof(s_pending_pass)) == 0 &&
        strncmp(s_pending_user, user_str, sizeof(s_pending_user)) == 0) {
        ESP_LOGI(TAG, "already connected to '%s', skip reconnect", ssid);
        return ESP_OK;
    }

    bool was_connected = (s_state == WIFI_MGR_CONNECTED);
    /* ↑ 已连接但换了 WiFi/密码:必须先断开旧连接,否则 esp_wifi_connect()
     *   在已连接状态下同样会被驱动拒绝(下方走 s_switching 分支) */

    /* ---- 保存目标与密码(供事件回调/重连任务使用)---- */
    strlcpy(s_pending_ssid, ssid, sizeof(s_pending_ssid));
    strlcpy(s_pending_pass, pass ? pass : "", sizeof(s_pending_pass));
    strlcpy(s_pending_user, user_str, sizeof(s_pending_user));
    s_pending_enterprise = enterprise;
    s_connect_origin = origin;
    strlcpy(s_ssid, ssid, sizeof(s_ssid));   /* 前端状态可显示"正在连接 xxx" */
    s_ip[0] = '\0';                          /* 新连接未获得 IP,不能展示旧地址 */

    /* ---- 切回个人网络时关闭 EAP,清除残留的 802.1X 配置 ---- */
    if (!enterprise && s_eap_enabled) {
        esp_wifi_sta_enterprise_disable();
        s_eap_enabled = false;
    }

    /* ---- 应用 STA 配置并连接 ---- */
    wifi_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));                        /* 必须清零,避免残留配置 */
    strlcpy((char *)cfg.sta.ssid, ssid, sizeof(cfg.sta.ssid));
    if (!enterprise && pass && pass[0]) {
        strlcpy((char *)cfg.sta.password, pass, sizeof(cfg.sta.password));
    }
    /* ↑ 个人网络密码为空 → 按开放网络处理(ESP 要求开放网络密码留空);
     *   企业网络的密码由 EAP 客户端管理,STA 配置里必须留空 */

    s_auto_reconnect = false;   /* 新连接取代旧的自动重连(其任务会自行退出) */
    s_retries = 0;              /* 重试计数清零 */
    s_error = NULL;             /* 清除旧错误 */
    /* 推进连接代次并清掉上一次遗留的结果位:自动重连成功的 GOT_IP 也会置位,
     * 但没有看护任务去消费,残留会让本次看护任务"立刻返回",失去超时保护。
     * 必须在真正下发驱动动作之前清,避免漏掉本次连接的早期事件 */
    uint32_t seq = ++s_connect_seq;
    xEventGroupClearBits(s_evt, EVT_CONNECTED | EVT_FAILED);
    s_state = WIFI_MGR_CONNECTING;   /* 状态机:进入连接中 */

    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &cfg);
    if (err == ESP_OK && enterprise) {
        /* 企业网络:配置 EAP 凭据并启用 802.1X(必须在 connect 之前) */
        err = eap_apply_locked(user_str, pass ? pass : "");
    }
    if (err == ESP_OK) {
        if (was_connected) {
            /* 切网:先断开旧连接,真正的 esp_wifi_connect() 由断开事件发起
             * (此时驱动才处于可连接状态,避免直接调用被拒绝) */
            s_switching = true;
            err = esp_wifi_disconnect();
        } else {
            err = esp_wifi_connect();
        }
    }
    if (err != ESP_OK) {
        /* 底层连接动作都失败:立即回滚状态并报告 */
        s_switching = false;
        s_state = WIFI_MGR_FAILED;
        s_error = enterprise ? "企业认证配置失败,请检查账号密码" : "WiFi 驱动繁忙,请稍后再试";
        ESP_LOGE(TAG, "connect start failed: %s", esp_err_to_name(err));
        return err;
    }

    /* ---- 启动看护任务:20 秒内没有结果就判超时失败 ----
     * 连接代次作为参数传入,看护任务只处理自己这一代的结果 */
    if (xTaskCreate(wait_connection, "wifi_wait", 4096,
                    (void *)(uintptr_t)seq, 5, NULL) != pdPASS) {
        /* 任务创建失败(内存不足):主动回滚,避免状态永远卡在 CONNECTING */
        s_switching = false;
        s_state = WIFI_MGR_FAILED;
        s_error = "系统繁忙,请稍后再试";
        ESP_LOGE(TAG, "wait task create failed");
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "connecting to '%s'...", ssid);
    return ESP_OK;
}

esp_err_t wifi_mgr_connect(const char *ssid, const char *password)
{
    if (ssid == NULL || ssid[0] == '\0') {
        return ESP_ERR_INVALID_ARG;   /* 空 SSID 直接拒绝 */
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);   /* 进入临界区 */
    esp_err_t err = connect_locked(ssid, password, NULL, false, CONNECT_ORIGIN_MANUAL);
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t wifi_mgr_connect_enterprise(const char *ssid, const char *username,
                                      const char *password)
{
    if (ssid == NULL || ssid[0] == '\0' ||
        username == NULL || username[0] == '\0' ||
        password == NULL || password[0] == '\0') {
        return ESP_ERR_INVALID_ARG;   /* 企业网络必须提供 SSID + 用户名 + 密码 */
    }
    if (strlen(username) >= WIFI_MGR_USER_LEN ||
        strlen(password) >= WIFI_MGR_PASS_LEN) {
        return ESP_ERR_INVALID_ARG;   /* 超长凭据拒绝,避免静默截断 */
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = connect_locked(ssid, password, username, true, CONNECT_ORIGIN_MANUAL);
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t wifi_mgr_connect_saved(const char *ssid)
{
    if (ssid == NULL || ssid[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    char pass[WIFI_MGR_PASS_LEN];
    char user[WIFI_MGR_USER_LEN];
    bool enterprise = false;
    esp_err_t err;
    if (!hist_find_locked(ssid, pass, sizeof(pass), user, sizeof(user), &enterprise)) {
        err = ESP_ERR_NOT_FOUND;   /* 历史中无此 WiFi(可能已被删除) */
    } else {
        /* 用保存的凭据走正常连接流程(企业网络会带上用户名) */
        err = connect_locked(ssid, pass, enterprise ? user : NULL, enterprise,
                             CONNECT_ORIGIN_MANUAL);
    }
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t wifi_mgr_forget(const char *ssid)
{
    if (ssid == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = hist_remove_locked(ssid);   /* 不存在也幂等(空操作) */
    xSemaphoreGive(s_lock);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "forgot '%s'", ssid);
    } else {
        ESP_LOGW(TAG, "forget '%s' save failed: %s", ssid, esp_err_to_name(err));
    }
    return err;
}

esp_err_t wifi_mgr_status_get(wifi_mgr_status_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    /* ---- 拷贝状态快照:锁内复制,锁外使用,避免竞态 ---- */
    memset(out, 0, sizeof(*out));
    out->state = s_state;
    strlcpy(out->ssid, s_ssid, sizeof(out->ssid));
    strlcpy(out->ip, s_ip, sizeof(out->ip));
    if (s_error) {
        /* 锁内把错误文案拷进快照:出锁后即使 s_error 指向的静态缓冲
         * 被下一次失败改写,HTTP 层拿到的也是完整一致的文本 */
        strlcpy(out->error, s_error, sizeof(out->error));
    }
    out->saved_count = s_hist.count;
    for (int i = 0; i < s_hist.count; i++) {
        strlcpy(out->saved[i], s_hist.entries[i].ssid, sizeof(out->saved[i]));
    }
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

const char *wifi_mgr_ap_ssid_get(void)
{
    return s_ap_ssid;
}

/**
 * @brief WiFi 管理模块初始化:网络栈、AP+STA、事件、NAPT、历史加载。
 *        上电时若历史非空,自动用最近一条记录发起连接。
 */
esp_err_t wifi_mgr_init(void)
{
    /* ---- 1. 初始化底层网络组件 ---- */
    // esp_netif_init()：初始化 TCP/IP 协议栈（lwIP）与 esp_netif 网络接口抽象层
    ESP_ERROR_CHECK(esp_netif_init());           /* esp_netif 全局初始化 */
    // esp_event_loop_create_default()：创建系统默认事件循环，后续 Wi-Fi 状态变化、获取 IP 等事件都会投递到这里并触发回调。
    ESP_ERROR_CHECK(esp_event_loop_create_default()); /* 默认事件循环(事件回调的载体) */

    /* ---- 2. 创建 AP 与 STA 两个网络接口(双模并存)---- */
    s_ap_netif  = esp_netif_create_default_wifi_ap();   /* 热点接口 */
    s_sta_netif = esp_netif_create_default_wifi_sta();  /* 站点接口 */

    /* ---- 3. 初始化 WiFi 底层并用事件组/锁 ---- */
    // WIFI_INIT_CONFIG_DEFAULT() 填充 Wi-Fi 驱动默认配置（DMA、缓冲区、任务优先级等），随后调用 esp_wifi_init() 初始化 Wi-Fi 驱动。
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));

    // s_evt（事件组）用于等待连接成功/失败等异步结果；s_lock（互斥锁）用于保护连接状态和 connect_locked() 等共享数据/状态机操作。
    s_evt  = xEventGroupCreate();               /* 连接结果事件组 */
    s_lock = xSemaphoreCreateMutex();           /* 状态互斥锁 */

    /* ---- 4. 注册事件回调(断开/GOT_IP 驱动整个状态机)---- */
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL));

    /* ---- 5. 配置热点:固定前缀 + 12 位 STA MAC,开放网络 ----
     * 与 device_config 的 device_id 使用同一个 MAC,便于热点和 MQTT 数据对应。
     * 例:ESP32S3-Setup-A4CF12E89A10,总长度 26 字节,小于 SSID 上限。 */
    uint8_t mac[6];
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_STA));
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), "%s-%02X%02X%02X%02X%02X%02X",
             WIFI_MGR_AP_SSID, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    wifi_config_t ap = {0};
    strlcpy((char *)ap.ap.ssid, s_ap_ssid, sizeof(ap.ap.ssid));
    ap.ap.ssid_len      = strlen((char *)ap.ap.ssid);  /* 明确指定长度,避免按 \0 截断 */
    ap.ap.channel       = WIFI_MGR_AP_CHANNEL;         /* 信道 1 */
    ap.ap.max_connection = WIFI_MGR_AP_MAX_CONN;       /* 最多 4 台手机 */
    ap.ap.authmode      = WIFI_AUTH_OPEN;              /* 开放热点:配网入口要方便 */

    /* ---- 6. 配置 STA 初始为空(等待用户配网或历史自动连接)---- */
    wifi_config_t sta = {0};

    /* ---- 7. 启动 AP+STA 双模 ---- */
    //顺序很关键：先设模式为 WIFI_MODE_APSTA，再分别写入 WIFI_IF_AP 和 WIFI_IF_STA 的配置，最后 esp_wifi_start() 真正启动 Wi-Fi 硬件和协议栈。
    // 注意：AP+STA 共用同一套射频信道（在 ESP32 上常见规则是 STA 连上路由器后，AP 的工作信道会跟随 STA 所在信道调整）
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta));
    ESP_ERROR_CHECK(esp_wifi_start());

    /* ---- 8. 开启 NAPT(NAT 上网共享)----
     * 效果:手机连热点后,手机的流量经 ESP 转发到路由器,
     * 实现"通过热点上网"。前提:menuconfig 已开
     * CONFIG_LWIP_IP_FORWARD + CONFIG_LWIP_IPV4_NAPT(已写入 sdkconfig) */
    esp_err_t napt_err = esp_netif_napt_enable(s_ap_netif);
    if (napt_err != ESP_OK) {
        /* 配置未开启时返回 ESP_ERR_NOT_SUPPORTED:
         * 此时热点仍可用(配网不受影响),只是手机无法借热点上网,
         * 因此只记录警告、不阻断启动(需求 1 依赖此项) */
        ESP_LOGW(TAG, "NAPT not enabled (%s): hotspot users cannot share internet",
                 esp_err_to_name(napt_err));
    }
    /* ↑ NAPT 使能:连热点的手机可借 ESP 上网。
     *   注意:必须在 menuconfig/sdkconfig 开启
     *   CONFIG_LWIP_IP_FORWARD + CONFIG_LWIP_IPV4_NAPT 才真正生效,
     *   未开启时此调用返回 ESP_ERR_NOT_SUPPORTED(上方已记录警告) */

    /* ---- 9. 热点 DHCP 下发公网 DNS ----
     * 手机拿到的 DNS 是 8.8.8.8/114.114.114.114,经 NAPT 转发可达,
     * 保证热点用户能正常解析域名(仅内网 IP 时手机无法上网) */
    esp_netif_dns_info_t dns1 = {
        .ip = {.type = ESP_IPADDR_TYPE_V4, .u_addr.ip4 = {.addr = ESP_IP4TOADDR(8, 8, 8, 8)}},
    };
    esp_netif_dns_info_t dns2 = {
        .ip = {.type = ESP_IPADDR_TYPE_V4, .u_addr.ip4 = {.addr = ESP_IP4TOADDR(114, 114, 114, 114)}},
    };
    esp_netif_set_dns_info(s_ap_netif, ESP_NETIF_DNS_MAIN, &dns1);
    esp_netif_set_dns_info(s_ap_netif, ESP_NETIF_DNS_BACKUP, &dns2);

    /* ---- 10. 加载历史记录并自动连接最近一条 ---- */
    hist_load();
    if (s_hist.count > 0) {
        /* 上电自动恢复联网(需求:历史 WiFi 存在则尝试连接) */
        const char *ssid = s_hist.entries[0].ssid;
        const char *pass = s_hist.entries[0].pass;
        bool ent = (s_hist.entries[0].enterprise != 0);
        ESP_LOGI(TAG, "auto connect to last known '%s'%s", ssid, ent ? " (enterprise)" : "");
        xSemaphoreTake(s_lock, portMAX_DELAY);
        esp_err_t err = connect_locked(ssid, pass, ent ? s_hist.entries[0].user : NULL,
                                       ent, CONNECT_ORIGIN_BOOT);
        xSemaphoreGive(s_lock);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "auto connect rejected: %s", esp_err_to_name(err));
        }
    }

    ESP_LOGI(TAG, "initialized: AP='%s' always on, STA+NAPT ready", s_ap_ssid);
    return ESP_OK;
}
