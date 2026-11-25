/*
 * ============================================================================
 * web_portal.c - 配网门户 HTTP 服务器实现
 * ============================================================================
 *
 * 【接口清单】
 *   GET  /          → 配网页(SPIFFS 的 index.html,流式发送)
 *   GET  /status    → {"state":..., "ssid":..., "ip":..., "error":..., "saved":[...]}
 *   GET  /scan      → {"aps":[{"ssid":..., "rssi":..., "secure":..., "enterprise":...}, ...]}
 *   POST /connect   → 表单 ssid+password(或 saved=1 用历史密码,
 *                     或 enterprise=1&username=xx&password=yy 走 802.1X)发起连接
 *   POST /forget    → 表单 ssid 删除历史记录
 *
 * 【工程化要点】
 *   - JSON 用 IDF 内置 cJSON 生成:自动转义特殊字符,
 *     不会因 SSID 里出现引号/反斜杠而破坏 JSON 结构(防注入);
 *   - 所有响应统一经 reply_json() 输出,格式一致;
 *   - 错误同样以 JSON 返回,前端只需一个解析路径;
 *   - 扫描与连接都有"忙"保护:busy 时返回 503 + 提示,
 *     配合前端按钮禁用,实现"多次点击不卡死"。
 */

#include <stdio.h>               /* snprintf 等 */
#include <string.h>              /* 字符串操作 */
#include "esp_log.h"             /* 日志宏 */
#include "esp_http_server.h"     /* HTTP 服务器 API */
#include "cJSON.h"               /* JSON 构建(防注入的序列化) */
#include "wifi_mgr.h"            /* WiFi 业务接口 */
#include "web_portal.h"          /* 本模块接口 */

static const char *TAG = "web_portal";   /* 日志标签 */

/* ---------------- 通用工具 ---------------- */

/**
 * @brief 统一 JSON 响应出口:序列化 cJSON 对象并按状态码发回。
 * @param r      HTTP 请求上下文
 * @param status HTTP 状态行(如 "200 OK"、"503 Service Unavailable")
 * @param root   要发送的 JSON 对象(函数负责释放,调用方不要再用)
 */
static esp_err_t reply_json(httpd_req_t *r, const char *status, cJSON *root)
{
    httpd_resp_set_status(r, status);                    /* 设置状态行 */
    httpd_resp_set_type(r, "application/json; charset=utf-8"); /* 声明 JSON 编码 */
    httpd_resp_set_hdr(r, "Cache-Control", "no-store"); /* 动态状态禁止浏览器缓存 */

    char *txt = cJSON_PrintUnformatted(root);  /* 紧凑序列化(无空白,省流量) */
    cJSON_Delete(root);                        /* 用完即删,防内存泄漏 */
    if (txt == NULL) {
        /* 序列化失败(极少见,通常内存不足):退化为固定错误 JSON */
        return httpd_resp_sendstr(r, "{\"error\":\"internal\"}");
    }
    esp_err_t err = httpd_resp_sendstr(r, txt); /* 发送响应体 */
    free(txt);                                 /* cJSON 分配的内存需手动释放 */
    return err;
}

/**
 * @brief 输出简单错误 JSON 的快捷方式。
 */
static esp_err_t reply_err(httpd_req_t *r, const char *status, const char *msg)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "error", msg);
    return reply_json(r, status, root);
}

/**
 * @brief URL 编码解码(application/x-www-form-urlencoded 表单)。
 *        'xx' → 字符,'+' → 空格。
 * @param src 待解码指针(就地向前扫描)
 * @param dst 解码输出缓冲
 * @param cap dst 容量
 * @return true 解码成功;false 输入非法或缓冲不足。
 */
static bool url_decode(const char *src, char *dst, size_t cap)
{
    size_t n = 0;                                  /* 已写入 dst 的字节数 */
    while (*src && *src != '&') {                  /* '&' 是字段分隔符,不在此解码 */
        unsigned char c;
        if (*src == '+') {                         /* 表单里 '+' 代表空格 */
            c = ' '; src++;
        } else if (*src == '%') {                  /* '%XX' 十六进制转义 */
            if (!src[1] || !src[2]) return false;  /* 缺字符,格式非法 */
            /* 两个十六进制字符 → 数值(大小写都兼容) */
            int a = (src[1] >= '0' && src[1] <= '9') ? src[1]-'0'
                  : (src[1] >= 'a' && src[1] <= 'f') ? src[1]-'a'+10
                  : (src[1] >= 'A' && src[1] <= 'F') ? src[1]-'A'+10 : -1;
            int b = (src[2] >= '0' && src[2] <= '9') ? src[2]-'0'
                  : (src[2] >= 'a' && src[2] <= 'f') ? src[2]-'a'+10
                  : (src[2] >= 'A' && src[2] <= 'F') ? src[2]-'A'+10 : -1;
            if (a < 0 || b < 0) return false;      /* 非十六进制字符 */
            c = (unsigned char)((a << 4) | b);
            src += 3;                              /* 跳过 %XX */
        } else {
            c = (unsigned char)*src++;             /* 普通字符原样 */
        }
        if (c == 0 || n + 1 >= cap) return false;  /* 空字符/越界拒绝 */
        dst[n++] = (char)c;
    }
    dst[n] = '\0';   /* 补结尾,保证 C 字符串合法 */
    return true;
}

/**
 * @brief 从表单 body 中提取指定字段的值。
 * @param body 表单原文(如 "ssid=a&password=b&saved=1")
 * @param name 字段名
 * @param out  输出缓冲
 * @param cap  输出缓冲容量
 * @return true 找到并解码成功。
 */
static bool form_field(const char *body, const char *name, char *out, size_t cap)
{
    char key[24];
    snprintf(key, sizeof(key), "%s=", name);      /* 构造 "name=" 前缀 */

    const char *p = body;
    while (*p) {
        if (strncmp(p, key, strlen(key)) == 0) {   /* 前缀匹配成功 */
            return url_decode(p + strlen(key), out, cap);
        }
        p = strchr(p, '&');                        /* 跳到下一个字段 */
        if (!p) break;
        p++;
    }
    return false;   /* 表单中没有该字段 */
}

/* ---------------- 各接口 handler ---------------- */

/**
 * @brief GET / —— 配网页面(SPIFFS 文件流式发送)。
 *        用分块传输,不把整个 HTML 一次性读进内存(页面可能上百 KB)。
 */
static esp_err_t root_handler(httpd_req_t *r)
{
    FILE *f = fopen(WEB_INDEX, "r");   /* 打开 SPIFFS 中的页面文件 */
    if (!f) {
        /* 页面文件丢失(分区没烧/构建配置错):给用户一个可读提示 */
        return httpd_resp_send_err(r, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "index.html missing, check SPIFFS partition");
    }

    httpd_resp_set_type(r, "text/html; charset=utf-8");   /* 声明页面编码 */
    httpd_resp_set_hdr(r, "Cache-Control", "no-cache");   /* 使用缓存页面前先重新验证 */

    char buf[1024];   /* 分块缓冲:每次读 1KB */
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        if (httpd_resp_send_chunk(r, buf, n) != ESP_OK) {
            fclose(f);                 /* 客户端中断:直接终止 */
            return ESP_FAIL;
        }
    }
    fclose(f);
    httpd_resp_send_chunk(r, NULL, 0);  /* 长度 0 表示分块结束 */
    return ESP_OK;
}

/* 状态枚举只在这里转换一次,/status 与 /connect 的响应保持一致 */
static const char *wifi_state_to_str(wifi_mgr_state_t state)
{
    switch (state) {
    case WIFI_MGR_CONNECTING:   return "connecting";
    case WIFI_MGR_CONNECTED:    return "connected";
    case WIFI_MGR_RECONNECTING: return "reconnecting";
    case WIFI_MGR_FAILED:       return "failed";
    default:                    return "idle";
    }
}

/**
 * @brief GET /status —— 返回连接状态与历史 WiFi 列表。
 *        前端加载页面和轮询(2.5 秒一次)都调它。
 */
static esp_err_t status_handler(httpd_req_t *r)
{
    wifi_mgr_status_t st;
    if (wifi_mgr_status_get(&st) != ESP_OK) {
        return reply_err(r, "500 Internal Server Error", "状态读取失败");
    }

    cJSON *root = cJSON_CreateObject();

    cJSON_AddStringToObject(root, "state", wifi_state_to_str(st.state));
    cJSON_AddStringToObject(root, "ssid", st.ssid);   /* 当前 WiFi(未连接时为空串) */
    cJSON_AddStringToObject(root, "ip", st.ip);       /* 当前 IP(未连接时为空串) */
    if (st.error[0]) {
        cJSON_AddStringToObject(root, "error", st.error);  /* 失败原因(无错则为 null) */
    } else {
        cJSON_AddNullToObject(root, "error");
    }

    /* 历史 WiFi 名数组(不含密码,前端一键重连只用名字) */
    cJSON *saved = cJSON_AddArrayToObject(root, "saved");
    for (int i = 0; i < st.saved_count; i++) {
        cJSON_AddItemToArray(saved, cJSON_CreateString(st.saved[i]));
    }

    return reply_json(r, "200 OK", root);
}

/**
 * @brief GET /scan —— 按需扫描周边 WiFi(前端点击"扫描"才调用)。
 *        扫描期间重复点击:后端拒绝(503),前端按钮也已禁用,双保险。
 */
static esp_err_t scan_handler(httpd_req_t *r)
{
    wifi_mgr_ap_t aps[40];   /* 最多 40 条(轻量结构,栈上安全) */
    int count = 0;

    esp_err_t err = wifi_mgr_scan(aps, 40, &count);
    if (err == ESP_ERR_INVALID_STATE) {
        /* 可能是"扫描进行中",也可能是"正在连接"(连接期间禁止扫描) */
        return reply_err(r, "503 Service Unavailable", "正在连接或扫描中,请稍候");
    }
    if (err != ESP_OK) {
        return reply_err(r, "500 Internal Server Error", "扫描失败,请重试");
    }

    cJSON *root = cJSON_CreateObject(); // 创建根，一般是一个对象{}
    cJSON *list = cJSON_AddArrayToObject(root, "aps"); // 创建数组，添加到根对象中[]
    for (int i = 0; i < count; i++) {
        cJSON *item = cJSON_CreateObject(); // 创建对象
        cJSON_AddStringToObject(item, "ssid", aps[i].ssid); // 添加字符串字段
        cJSON_AddNumberToObject(item, "rssi", aps[i].rssi);
        cJSON_AddBoolToObject(item, "secure", aps[i].secure);
        cJSON_AddBoolToObject(item, "enterprise", aps[i].enterprise);  /* 前端据此弹出用户名+密码 */
        cJSON_AddItemToArray(list, item); // 添加到数组中
    }
    return reply_json(r, "200 OK", root);
}

/**
 * @brief POST /connect —— 发起连接。
 *        三种模式:
 *         1. 手输模式:表单 ssid + password;
 *         2. 一键重连:表单 ssid + saved=1(用历史保存的凭据);
 *         3. 企业网络:表单 ssid + enterprise=1 + username + password。
 */
static esp_err_t connect_handler(httpd_req_t *r)
{
    /* ---- 读取表单 body(限定 768 字节:含 SSID+用户名+密码,URL 编码后可能超过 512)---- */
    if (r->content_len <= 0 || r->content_len >= 768) {
        return reply_err(r, "400 Bad Request", "表单数据无效");
    }
    char body[768] = {0};
    int got = 0;
    while (got < r->content_len) {
        int n = httpd_req_recv(r, body + got, r->content_len - got);
        if (n <= 0) {
            return reply_err(r, "400 Bad Request", "请求体不完整");
        }
        got += n;
    }

    /* ---- 提取 ssid 字段(必填)---- */
    char ssid[WIFI_MGR_AP_NAME_LEN];
    if (!form_field(body, "ssid", ssid, sizeof(ssid)) || !ssid[0]) {
        return reply_err(r, "400 Bad Request", "SSID 无效");
    }

    /* ---- 提取 enterprise 标志:企业网络需要用户名+密码 ---- */
    char ent[4];
    bool is_ent = form_field(body, "enterprise", ent, sizeof(ent))
                  && ent[0] == '1';

    /* ---- 提取 saved 标志:决定用历史凭据还是表单凭据 ---- */
    char saved[4];
    bool use_saved = form_field(body, "saved", saved, sizeof(saved))
                     && saved[0] == '1';   /* saved=1 才启用历史凭据模式 */

    esp_err_t err;
    if (is_ent) {
        char user[WIFI_MGR_USER_LEN];
        char pass[WIFI_MGR_PASS_LEN];
        if (!form_field(body, "username", user, sizeof(user)) || !user[0]) {
            return reply_err(r, "400 Bad Request", "请填写企业网络用户名");
        }
        if (!form_field(body, "password", pass, sizeof(pass)) || !pass[0]) {
            return reply_err(r, "400 Bad Request", "请填写企业网络密码");
        }
        err = wifi_mgr_connect_enterprise(ssid, user, pass);
    } else if (use_saved) {
        err = wifi_mgr_connect_saved(ssid);   /* 一键重连历史 WiFi */
    } else {
        char pass[WIFI_MGR_PASS_LEN] = {0};   /* 必须清零:字段缺失时 form_field 不写 out,
                                               * 否则会把栈上的垃圾数据当成密码传下去 */
        form_field(body, "password", pass, sizeof(pass)); /* 开放网络可无此字段 */
        err = wifi_mgr_connect(ssid, pass);
    }

    /* ---- 结果映射为 HTTP 响应 ----
     * busy 用 503:前端收到后提示"正在连接,请稍候",
     * 且不打断已有连接流程(多次点击不会卡死/叠加) */
    if (err == ESP_ERR_INVALID_STATE) {
        return reply_err(r, "503 Service Unavailable", "正在连接,请稍候");
    }
    if (err == ESP_ERR_NOT_FOUND) {
        return reply_err(r, "404 Not Found", "历史记录中无此 WiFi");
    }
    if (err == ESP_ERR_INVALID_ARG) {
        return reply_err(r, "400 Bad Request", "用户名或密码格式不正确");
    }
    if (err != ESP_OK) {
        return reply_err(r, "500 Internal Server Error", "连接失败,请重试");
    }

    /* 相同 SSID+凭据的重复请求会在 wifi_mgr 内幂等返回。
     * 读取真实快照,不能把这种情况误报成 connecting */
    wifi_mgr_status_t st;
    const char *state = "connecting";
    bool already_connected = false;
    if (wifi_mgr_status_get(&st) == ESP_OK) {
        state = wifi_state_to_str(st.state);
        already_connected = (st.state == WIFI_MGR_CONNECTED);
    }

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "state", state);
    cJSON_AddBoolToObject(root, "already_connected", already_connected);
    return reply_json(r, "200 OK", root);
}

/**
 * @brief POST /forget —— 删除一条历史记录(幂等)。
 */
static esp_err_t forget_handler(httpd_req_t *r)
{
    if (r->content_len <= 0 || r->content_len >= 128) {
        return reply_err(r, "400 Bad Request", "表单数据无效");
    }
    char body[128] = {0};
    int got = 0;
    while (got < r->content_len) {
        int n = httpd_req_recv(r, body + got, r->content_len - got);
        if (n <= 0) {
            return reply_err(r, "400 Bad Request", "请求体不完整");
        }
        got += n;
    }

    char ssid[WIFI_MGR_AP_NAME_LEN];
    if (!form_field(body, "ssid", ssid, sizeof(ssid)) || !ssid[0]) {
        return reply_err(r, "400 Bad Request", "SSID 无效");
    }

    esp_err_t err = wifi_mgr_forget(ssid);
    if (err != ESP_OK) {
        return reply_err(r, "500 Internal Server Error", "历史记录保存失败,请重试");
    }

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    return reply_json(r, "200 OK", root);
}

/* ---------------- 服务器启动 ---------------- */

/**
 * @brief 启动 HTTP 服务器并注册全部路由。
 */
esp_err_t web_portal_start(void)
{
    /* HTTP 服务器默认配置:端口 80、栈 4KB 等 */
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 8;   /* 路由数量上限(默认 8,够用) */

    httpd_handle_t server = NULL;
    esp_err_t err = httpd_start(&server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        return err;
    }

    /* ---- 路由表:uri + 方法 + handler ---- */
    const httpd_uri_t uri_root   = {.uri = "/",        .method = HTTP_GET,  .handler = root_handler};
    const httpd_uri_t uri_status = {.uri = "/status",  .method = HTTP_GET,  .handler = status_handler};
    const httpd_uri_t uri_scan   = {.uri = "/scan",    .method = HTTP_GET,  .handler = scan_handler};
    const httpd_uri_t uri_conn   = {.uri = "/connect", .method = HTTP_POST, .handler = connect_handler};
    const httpd_uri_t uri_forget = {.uri = "/forget",  .method = HTTP_POST, .handler = forget_handler};

    const httpd_uri_t *uris[] = {&uri_root, &uri_status, &uri_scan, &uri_conn, &uri_forget};
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        err = httpd_register_uri_handler(server, uris[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "register %s failed: %s", uris[i]->uri, esp_err_to_name(err));
            return err;
        }
    }

    ESP_LOGI(TAG, "portal started on port 80");
    return ESP_OK;
}
