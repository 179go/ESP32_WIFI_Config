/*
 * ============================================================================
 * net_check.c - 外网连通性巡检实现
 * ============================================================================
 *
 * 【探测方式】
 *   DNS 解析 + TCP 三次握手:
 *     1. getaddrinfo("www.baidu.com", 80):验证 DNS 与外网路由是否正常;
 *     2. 非阻塞 connect + select 超时:验证目标端口能否建立连接。
 *   两步都通过才算"外网连接成功"。
 *
 * 【为什么用 TCP 探测而不是 ping】
 *   ICMP 在很多网络/路由器上被丢弃,容易误报;TCP 80 是配网页同款
 *   的常用出口,能同时验证 DNS、路由、NAT 与目标服务可达性。
 *
 * 【输出约定】
 *   按需求使用 printf(纯内容输出,无 TAG/时间戳),成功与失败各一行。
 */

#include <stdio.h>               /* printf/snprintf */
#include <string.h>              /* memset */
#include <stdbool.h>             /* bool */
#include <errno.h>               /* errno/EINPROGRESS */
#include "freertos/FreeRTOS.h"   /* FreeRTOS 基础 API */
#include "freertos/task.h"       /* 任务与延时 */
#include "esp_log.h"             /* 仅用于内部调试日志 */
#include "lwip/sockets.h"        /* socket/connect/select/fcntl */
#include "lwip/netdb.h"          /* getaddrinfo */
#include "net_check.h"           /* 本模块接口 */

static const char *TAG = "net_check";   /* 内部调试日志标签 */

#define NET_CHECK_INTERVAL_MS         30000   /* 巡检周期:30 秒 */
#define NET_CHECK_CONNECT_TIMEOUT_MS  5000    /* 单次 TCP 连接超时:5 秒 */
#define NET_CHECK_HOST                "www.baidu.com"  /* 探测目标域名 */
#define NET_CHECK_PORT                80               /* 探测目标端口 */

static uint32_t g_net_disconnect = 0;

/**
 * @brief 执行一次外网探测(DNS + TCP 连接)。
 * @return true 外网可达;false 解析失败/连接失败/超时。
 * @note  全过程有 5 秒上限,不会长时间占用任务。
 */
static bool probe_once(void)
{
    /* ---- 1. 域名解析:能拿到公网 IP 说明 DNS 与路由基本正常 ---- */
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_INET;      /* 只取 IPv4(工程配置为纯 IPv4) */
    hints.ai_socktype = SOCK_STREAM;  /* TCP */

    char port[8];
    snprintf(port, sizeof(port), "%d", NET_CHECK_PORT);

    struct addrinfo *res = NULL;
    int gai = getaddrinfo(NET_CHECK_HOST, port, &hints, &res);
    if (gai != 0 || res == NULL) {
        ESP_LOGD(TAG, "DNS resolve '%s' failed: %d", NET_CHECK_HOST, gai);
        if (res) {
            freeaddrinfo(res);
        }
        return false;
    }

    /* ---- 2. 建立 TCP 连接(非阻塞 + select 限时)---- */
    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        ESP_LOGD(TAG, "socket failed, errno=%d", errno);
        freeaddrinfo(res);
        return false;
    }

    /* 设为非阻塞:connect 立即返回,再交给 select 等待,避免卡死任务 */
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    bool ok = false;
    int ret = connect(fd, res->ai_addr, res->ai_addrlen);
    if (ret == 0) {
        ok = true;   /* 立即连接成功(同网段/极快响应) */
    } else if (errno == EINPROGRESS) {
        /* 连接进行中:等待可写事件,最多 5 秒 */
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);

        struct timeval tv = {
            .tv_sec  = NET_CHECK_CONNECT_TIMEOUT_MS / 1000,
            .tv_usec = (NET_CHECK_CONNECT_TIMEOUT_MS % 1000) * 1000,
        };
        if (select(fd + 1, NULL, &wfds, NULL, &tv) > 0) {
            /* 可写不代表成功(可能是异步错误),需读 SO_ERROR 确认 */
            int so_err = 0;
            socklen_t len = sizeof(so_err);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &len) == 0) {
                ok = (so_err == 0);
            }
        } else {
            ESP_LOGD(TAG, "connect timeout (%d ms)", NET_CHECK_CONNECT_TIMEOUT_MS);
        }
    }

    close(fd);          /* 关闭套接字,释放资源 */
    freeaddrinfo(res);  /* 释放解析结果 */
    return ok;
}

/**
 * @brief 巡检任务主体:每 30 秒探测一次并打印结果。
 */
static void net_check_task(void *arg)
{
    (void)arg;

    while (true) {
        /* 先等 30 秒再探测:给上电后的 STA 连接流程留出建立时间,
         * 避免刚启动就把"尚未连上"误报成失败 */
        vTaskDelay(pdMS_TO_TICKS(NET_CHECK_INTERVAL_MS));

        if (probe_once()) {
            printf("[NET] connect net success (%s:%d)\n", NET_CHECK_HOST, NET_CHECK_PORT);
        } else {
            g_net_disconnect++;
            printf("[NET] connect net fail (%s:%d), disconnect timers: %u \n", NET_CHECK_HOST, NET_CHECK_PORT, (unsigned int)g_net_disconnect);
        }
    }
}

esp_err_t net_check_start(void)
{
    if (xTaskCreate(net_check_task, "net_check", 4096, NULL, 3, NULL) != pdPASS) {
        ESP_LOGE(TAG, "task create failed");
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "internet probe started: every %d s -> %s:%d",
             NET_CHECK_INTERVAL_MS / 1000, NET_CHECK_HOST, NET_CHECK_PORT);
    return ESP_OK;
}
