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
#include "esp_wifi.h"            /* WiFi 驱动 API */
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

static SemaphoreHandle_t s_lock;          /* 状态互斥锁:保护下方所有 s_ 变量 */

static wifi_mgr_state_t s_state = WIFI_MGR_IDLE;   /* 当前状态(状态机) */
static char   s_ssid[WIFI_MGR_AP_NAME_LEN];        /* 当前连接的 WiFi 名 */
static char   s_ip[16];                            /* 当前 STA 的 IP 字符串 */
static const char *s_error = NULL;                 /* 最近失败原因(指向静态字符串) */

static volatile bool s_connect_pending;    /* 是否处于"用户发起的连接"过程中 */
static volatile bool s_auto_reconnect;     /* 是否处于"意外断开自动重连"过程中 */
static bool s_switching;                   /* 是否正在"主动断开旧连接以切换网络" */
static int  s_retries;                     /* 当前连接的重试计数 */
static char s_pending_ssid[WIFI_MGR_AP_NAME_LEN];  /* 连接中的目标 SSID */
static char s_pending_pass[WIFI_MGR_PASS_LEN];     /* 连接中的目标密码 */
static volatile bool s_scan_busy;          /* 扫描防重入标志 */

/* ---------------- 2. 历史记录管理(NVS) ---------------- */

#define HIST_NAMESPACE   "wifi"            /* NVS 命名空间 */
#define HIST_KEY         "hist"            /* NVS 键名 */
#define HIST_MAGIC       0x57494648u       /* blob 魔数 'WIFH',防读到脏数据 */

/* 历史记录 blob 格式:魔数 + 条数 + 条目数组 */
typedef struct {
    uint32_t magic;                                        /* 校验魔数 */
    uint8_t  count;                                        /* 有效条数 */
    struct {
        char ssid[WIFI_MGR_AP_NAME_LEN];                   /* WiFi 名 */
        char pass[WIFI_MGR_PASS_LEN];                      /* WiFi 密码 */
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

    if (err != ESP_OK || s_hist.magic != HIST_MAGIC || s_hist.count > WIFI_MGR_HIST_MAX) {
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
static void hist_touch_locked(const char *ssid, const char *pass)
{
    wifi_hist_blob_t next;
    memset(&next, 0, sizeof(next));
    next.magic = HIST_MAGIC;
    next.count = 0;

    /* 第一条放新记录(最近连接的在最前) */
    strlcpy(next.entries[0].ssid, ssid, sizeof(next.entries[0].ssid));
    strlcpy(next.entries[0].pass, pass ? pass : "", sizeof(next.entries[0].pass));
    next.count = 1;

    /* 其余条目按原有顺序依次填入,跳过同名项(去重) */
    for (int i = 0; i < s_hist.count && next.count < WIFI_MGR_HIST_MAX; i++) {
        if (strncmp(s_hist.entries[i].ssid, ssid, sizeof(s_hist.entries[i].ssid)) == 0) {
            continue;   /* 同名旧记录丢弃(新记录已在最前) */
        }
        strlcpy(next.entries[next.count].ssid, s_hist.entries[i].ssid,
                sizeof(next.entries[next.count].ssid));
        strlcpy(next.entries[next.count].pass, s_hist.entries[i].pass,
                sizeof(next.entries[next.count].pass));
        next.count++;
    }

    s_hist = next;                      /* 整结构赋值:更新内存缓存 */
    hist_save_locked();                 /* 立即落盘,掉电不丢 */
}

/**
 * @brief 从历史记录中查找 WiFi,输出其密码。
 * @return true 找到;false 不存在。
 * @note  调用者必须已持有 s_lock。
 */
static bool hist_find_locked(const char *ssid, char *pass_out, size_t pass_cap)
{
    for (int i = 0; i < s_hist.count; i++) {
        if (strncmp(s_hist.entries[i].ssid, ssid, sizeof(s_hist.entries[i].ssid)) == 0) {
            if (pass_out) strlcpy(pass_out, s_hist.entries[i].pass, pass_cap);
            return true;
        }
    }
    return false;
}

/**
 * @brief 从历史记录中删除一条。
 * @note  调用者必须已持有 s_lock。
 */
static void hist_remove_locked(const char *ssid)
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
    hist_save_locked();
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
    case WIFI_REASON_AUTH_FAIL:              return "密码错误";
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
        } else if (s_connect_pending) {
            /* ---- 用户主动连接过程中断开 ----
             * 致命错误(密码错/找不到)立即失败;
             * 瞬时错误重试,超过上限才失败 */
            if (reason_is_fatal(ev->reason)) {
                s_error = reason_to_str(ev->reason);
                s_connect_pending = false;
                s_state = WIFI_MGR_FAILED;
                xEventGroupSetBits(s_evt, EVT_FAILED);   /* 唤醒 wait 任务 */
                ESP_LOGW(TAG, "connect fatal: %s", s_error);
            } else if (++s_retries < WIFI_MGR_MAX_RETRIES) {
                esp_wifi_connect();                     /* 瞬时错误:重试 */
                ESP_LOGW(TAG, "connect retry %d/%d (reason %d)",
                         s_retries, WIFI_MGR_MAX_RETRIES, (int)ev->reason);
            } else {
                s_error = reason_to_str(ev->reason);
                s_connect_pending = false;
                s_state = WIFI_MGR_FAILED;
                xEventGroupSetBits(s_evt, EVT_FAILED);
                ESP_LOGW(TAG, "connect gave up: %s", s_error);
            }
        } else if (s_state == WIFI_MGR_CONNECTED) {
            /* ---- 已连接后意外断开:启动自动重连 ----
             * 状态先置 FAILED 让前端立刻感知,后台默默重连,
             * 重连成功(GOT_IP)后状态自然恢复 CONNECTED */
            s_state = WIFI_MGR_FAILED;
            s_error = "网络已断开,正在自动重连…";
            if (!s_auto_reconnect) {
                s_auto_reconnect = true;    /* 防止重复创建任务 */
                xTaskCreate(auto_reconnect_task, "wifi_rc", 4096, NULL, 4, NULL);
            }
        }
        /* 其余状态(如 IDLE 下的事件)无需处理 */

        xSemaphoreGive(s_lock);                     /* 退出临界区 */
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        /* ================= 拿到 IP:连接成功 ================= */
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;

        xSemaphoreTake(s_lock, portMAX_DELAY);

        s_retries = 0;                              /* 清重试计数 */
        s_auto_reconnect = false;                   /* 停止自动重连 */
        s_switching = false;                        /* 切网流程已结束 */
        s_connect_pending = false;                  /* 结束连接流程 */
        s_state = WIFI_MGR_CONNECTED;               /* 状态:已连接 */
        esp_ip4addr_ntoa(&ev->ip_info.ip, s_ip, sizeof(s_ip));
        /* ↑ 把 IP 结构转成 "192.168.x.x" 字符串,前端展示。
         *   IDF 5.4 起该函数签名变为 (addr, buf, buflen):
         *   调用方提供缓冲,不再返回内部静态区(线程更安全) */

        /* 连接成功 → 写入历史记录(去重、置顶、持久化) */
        hist_touch_locked(s_pending_ssid, s_pending_pass);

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
    (void)arg;
    EventBits_t bits = xEventGroupWaitBits(s_evt, EVT_CONNECTED | EVT_FAILED,
                                           pdTRUE, pdFALSE,
                                           pdMS_TO_TICKS(WIFI_MGR_CONNECT_TIMEOUT_S * 1000));
    /* ↑ pdTRUE=退出时清位:事件位跨次连接复用,不清会残留旧结果,
     *   导致下一次连接的看护任务"立刻返回",失去超时保护 */
    /* ↑ 等待任一结果位,最多等 20 秒 */

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_connect_pending && !(bits & (EVT_CONNECTED | EVT_FAILED))) {
        /* 超时:事件位没等到且仍在连接中 → 判定失败 */
        s_connect_pending = false;
        s_switching = false;        /* 切网标志一并复位,避免影响下次断开事件 */
        s_state = WIFI_MGR_FAILED;
        s_error = "连接超时,请检查路由器状态后重试";
        esp_wifi_disconnect();      /* 停止底层连接动作,回到干净状态 */
        ESP_LOGW(TAG, "connect timeout after %ds", WIFI_MGR_CONNECT_TIMEOUT_S);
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
    (void)arg;
    ESP_LOGI(TAG, "auto reconnect loop started");

    while (s_auto_reconnect) {
        vTaskDelay(pdMS_TO_TICKS(5000));   /* 间隔 5 秒,避免高频打路由器 */

        if (!s_auto_reconnect) break;      /* 期间可能已连上/被新连接打断 */

        /* 锁内取目标 SSID 快照:避免与新连接并发修改字符串 */
        xSemaphoreTake(s_lock, portMAX_DELAY);
        char ssid[WIFI_MGR_AP_NAME_LEN];
        strlcpy(ssid, s_pending_ssid, sizeof(ssid));
        xSemaphoreGive(s_lock);

        ESP_LOGI(TAG, "auto reconnect attempt -> %s", ssid);
        esp_wifi_connect();                /* 使用当前保存的配置重连 */
    }
    vTaskDelete(NULL);
}

/* ---------------- 5. 扫描实现 ---------------- */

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
        aps[out].rssi   = r->rssi;
        aps[out].secure = (r->authmode != WIFI_AUTH_OPEN);  /* 非开放即加密 */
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
 * @brief 发起连接(用户密码版与历史密码版共用的内部实现)。
 * @note  调用者必须已持有 s_lock。
 */
static esp_err_t connect_locked(const char *ssid, const char *pass)
{
    if (s_connect_pending) {
        /* 已有连接在进行中:拒绝新请求,保证状态机不被并发请求打乱 */
        return ESP_ERR_INVALID_STATE;
    }

    /* ---- 已连在该 WiFi 上:直接返回成功,不重复连接 ----
     * 用户在配网页再次选择"当前正在用的 WiFi"时,底层已处于连接状态:
     * esp_wifi_connect() 会被驱动拒绝或静默忽略,而状态机却已置为
     * CONNECTING,于是 20 秒后被判"超时失败"——实际链路仍在线,
     * 出现"页面显示失败但手机还能上网"的错乱;更严重的是状态离开
     * CONNECTED 后,后续意外断开不会再触发自动重连。
     * 因此 SSID 与密码都一致时直接短路,保持 CONNECTED 不动 */
    if (s_state == WIFI_MGR_CONNECTED &&
        strncmp(s_pending_ssid, ssid, sizeof(s_pending_ssid)) == 0 &&
        strncmp(s_pending_pass, pass ? pass : "", sizeof(s_pending_pass)) == 0) {
        ESP_LOGI(TAG, "already connected to '%s', skip reconnect", ssid);
        return ESP_OK;
    }

    bool was_connected = (s_state == WIFI_MGR_CONNECTED);
    /* ↑ 已连接但换了 WiFi/密码:必须先断开旧连接,否则 esp_wifi_connect()
     *   在已连接状态下同样会被驱动拒绝(下方走 s_switching 分支) */

    /* ---- 保存目标与密码(供事件回调/重连任务使用)---- */
    strlcpy(s_pending_ssid, ssid, sizeof(s_pending_ssid));
    strlcpy(s_pending_pass, pass ? pass : "", sizeof(s_pending_pass));
    strlcpy(s_ssid, ssid, sizeof(s_ssid));   /* 前端状态可显示"正在连接 xxx" */

    /* ---- 应用 STA 配置并连接 ---- */
    wifi_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));                        /* 必须清零,避免残留配置 */
    strlcpy((char *)cfg.sta.ssid, ssid, sizeof(cfg.sta.ssid));
    if (pass && pass[0]) {
        strlcpy((char *)cfg.sta.password, pass, sizeof(cfg.sta.password));
    }
    /* ↑ 密码为空 → 按开放网络处理(ESP 要求开放网络密码留空) */

    s_auto_reconnect = false;   /* 新连接取代旧的自动重连(其任务会自行退出) */
    s_retries = 0;              /* 重试计数清零 */
    s_error = NULL;             /* 清除旧错误 */
    s_state = WIFI_MGR_CONNECTING;   /* 状态机:进入连接中 */
    s_connect_pending = true;

    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &cfg);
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
        s_connect_pending = false;
        s_state = WIFI_MGR_FAILED;
        s_error = "WiFi 驱动繁忙,请稍后再试";
        ESP_LOGE(TAG, "connect start failed: %s", esp_err_to_name(err));
        return err;
    }

    /* ---- 启动看护任务:20 秒内没有结果就判超时失败 ---- */
    if (xTaskCreate(wait_connection, "wifi_wait", 4096, NULL, 5, NULL) != pdPASS) {
        /* 任务创建失败(内存不足):主动回滚,避免状态永远卡在 CONNECTING */
        s_connect_pending = false;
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
    esp_err_t err = connect_locked(ssid, password);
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
    esp_err_t err;
    if (!hist_find_locked(ssid, pass, sizeof(pass))) {
        err = ESP_ERR_NOT_FOUND;   /* 历史中无此 WiFi(可能已被删除) */
    } else {
        err = connect_locked(ssid, pass);   /* 用保存的密码走正常连接流程 */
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
    hist_remove_locked(ssid);   /* 不存在也幂等(空操作) */
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "forgot '%s'", ssid);
    return ESP_OK;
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
    out->error = s_error;   /* 指向静态字符串,锁释放后依然有效 */
    out->saved_count = s_hist.count;
    for (int i = 0; i < s_hist.count; i++) {
        strlcpy(out->saved[i], s_hist.entries[i].ssid, sizeof(out->saved[i]));
    }
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

/**
 * @brief WiFi 管理模块初始化:网络栈、AP+STA、事件、NAPT、历史加载。
 *        上电时若历史非空,自动用最近一条记录发起连接。
 */
esp_err_t wifi_mgr_init(void)
{
    /* ---- 1. 初始化底层网络组件 ---- */
    ESP_ERROR_CHECK(esp_netif_init());           /* esp_netif 全局初始化 */
    ESP_ERROR_CHECK(esp_event_loop_create_default()); /* 默认事件循环(事件回调的载体) */

    /* ---- 2. 创建 AP 与 STA 两个网络接口(双模并存)---- */
    s_ap_netif  = esp_netif_create_default_wifi_ap();   /* 热点接口 */
    s_sta_netif = esp_netif_create_default_wifi_sta();  /* 站点接口 */

    /* ---- 3. 初始化 WiFi 底层并用事件组/锁 ---- */
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));

    s_evt  = xEventGroupCreate();               /* 连接结果事件组 */
    s_lock = xSemaphoreCreateMutex();           /* 状态互斥锁 */

    /* ---- 4. 注册事件回调(断开/GOT_IP 驱动整个状态机)---- */
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL));

    /* ---- 5. 配置热点:固定名称,开放网络(密码在配网页面上输,不在热点上)---- */
    wifi_config_t ap = {0};
    strlcpy((char *)ap.ap.ssid, WIFI_MGR_AP_SSID, sizeof(ap.ap.ssid));
    ap.ap.ssid_len      = strlen((char *)ap.ap.ssid);  /* 明确指定长度,避免按 \0 截断 */
    ap.ap.channel       = WIFI_MGR_AP_CHANNEL;         /* 信道 1 */
    ap.ap.max_connection = WIFI_MGR_AP_MAX_CONN;       /* 最多 4 台手机 */
    ap.ap.authmode      = WIFI_AUTH_OPEN;              /* 开放热点:配网入口要方便 */

    /* ---- 6. 配置 STA 初始为空(等待用户配网或历史自动连接)---- */
    wifi_config_t sta = {0};

    /* ---- 7. 启动 AP+STA 双模 ---- */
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
        ESP_LOGI(TAG, "auto connect to last known '%s'", ssid);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        esp_err_t err = connect_locked(ssid, pass);
        xSemaphoreGive(s_lock);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "auto connect rejected: %s", esp_err_to_name(err));
        }
    }

    ESP_LOGI(TAG, "initialized: AP='%s' always on, STA+NAPT ready", WIFI_MGR_AP_SSID);
    return ESP_OK;
}
