/*
 * ============================================================================
 * web_portal.h - 配网门户 HTTP 服务器(接口层)
 * ============================================================================
 *
 * 【模块职责】
 *   承载配网 Web 页面与 JSON 接口:
 *   - 静态页面:GET /            → SPIFFS 里的 index.html
 *   - 配网接口:GET  /status     → 连接状态 + 历史 WiFi 列表(JSON)
 *              GET  /scan       → 周边 WiFi 列表(JSON,按需扫描)
 *              POST /connect    → 发起连接(表单:ssid + password / saved)
 *              POST /forget     → 删除历史记录(表单:ssid)
 *
 * 【与 wifi_mgr 的关系】
 *   本模块是"搬运工":HTTP 参数 ↔ wifi_mgr 接口调用,不掺业务状态;
 *   所有 WiFi 逻辑都在 wifi_mgr 内,保持分层清晰。
 *
 * 【线程与健壮性】
 *   - esp_http_server 单任务轮询所有会话,handler 内禁止长时间阻塞;
 *     扫描(2~4 秒)是唯一的长操作,前端在扫描期间会禁用按钮,
 *     后端用 s_scan_busy(在 wifi_mgr 内)拒绝并发扫描;
 *   - 所有接口返回 JSON,前端统一解析,错误也走 JSON 格式便于提示。
 */
#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 配网页面的 SPIFFS 挂载点与文件名 */
#define WEB_BASE_PATH  "/storage"
#define WEB_INDEX      "/storage/index.html"

/**
 * @brief 启动配网 HTTP 服务器(端口 80)。
 * @return ESP_OK 成功。
 */
esp_err_t web_portal_start(void);

#ifdef __cplusplus
}
#endif
