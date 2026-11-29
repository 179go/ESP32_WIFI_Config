/*
 * ============================================================================
 * uart_bus.c - UART1 业务串口模块实现
 * ============================================================================
 *
 * 【日志职责约定】(与主程序一致)
 *   - ESP_LOGx:事件/状态/错误等"系统日志"(带 TAG、级别、时间戳);
 *   - printf  :业务数据原文展示(无日志格式,内容与串口收到的字节一致)。
 *
 * 【接收模型说明】(对应 STM32 概念,便于熟悉 STM32 的开发者理解)
 *   - ESP 的 UART 驱动自带 ISR + 128 字节硬件 FIFO + 软件环形缓冲,
 *     上层无需写中断服务函数;
 *   - uart_set_rx_timeout() + UART_DATA 事件 = STM32 的 IDLE 空闲中断,
 *     总线静默 N 个符号时间后,驱动自动把已收到的字节作为一帧上报;
 *   - UART_BUFFER_FULL/UART_FIFO_OVF/FRAME_ERR 等错误事件驱动错误恢复。
 *
 * 【数据流全景】
 *   外部设备 --(线上字节)--> 硬件FIFO --(ISR)--> 软件环形缓冲
 *     --(UART_DATA事件)--> 本任务取出帧 --> [printf 展示] + [原样回显]
 */

#include <stdio.h>                       /* printf/putchar:业务数据原文展示 */
#include <string.h>                      /* memcpy 等(本文件当前未直接使用,保留备用) */
#include "freertos/FreeRTOS.h"           /* FreeRTOS 基础 API:任务、队列、延时 */
#include "freertos/task.h"               /* 任务 API:xTaskCreate */
#include "esp_log.h"                     /* ESP_LOGI/ESP_LOGW 等日志宏 */
#include "uart_bus.h"                    /* 本模块对外接口与配置宏 */

static const char *TAG = "uart_bus";
/* ↑ 日志标签:监控口里所有本模块日志都带 [uart_bus] 前缀,方便过滤 */

static QueueHandle_t s_evt_queue;   /* UART 驱动事件队列句柄(uart_driver_install 时获得) */
static bool s_initialized;          /* 幂等标记:避免 uart_bus_init 被重复执行 */

/* ---------------- 内部实现 ---------------- */

/**
 * @brief 接收/回显任务:永久阻塞等待 UART 事件,逐帧回显。
 *
 * 本任务是模块的核心工作循环:
 *   1. 阻塞在事件队列上(不收帧时不占 CPU 时间片);
 *   2. 收到 UART_DATA 事件(空闲超时)后,把环形缓冲里的整帧读出来;
 *   3. 用 ESP_LOG 记录事件、用 printf 展示原文、再原样写回 UART1 实现回显;
 *   4. 收到错误事件时执行对应的恢复动作,保证异常不卡死。
 */
static void uart_bus_task(void *arg)
{
    (void)arg;   /* 显式声明不使用任务参数,消除编译器警告 */

    uart_event_t evt;                       /* 从事件队列取出的 UART 事件结构 */
    uint8_t frame[UART_BUS_MAX_FRAME];      /* 帧缓冲:一次最多处理 256 字节 */

    ESP_LOGI(TAG, "echo task started (GPIO%d/GPIO%d, %d baud)",
             UART_BUS_TX_GPIO, UART_BUS_RX_GPIO, UART_BUS_BAUD_RATE);
    /* ↑ 任务启动日志:包含引脚与波特率,便于核对接线是否正确 */

    for (;;) {
        /* ---- 永久阻塞等待事件:队列空时任务睡眠,CPU 占用为零 ---- */
        if (xQueueReceive(s_evt_queue, &evt, portMAX_DELAY) != pdPASS) {
            continue;   /* 理论上不会发生(超时设为永久等待);防御性继续 */
        }

        /* ---- 按事件类型分派处理 ---- */
        switch (evt.type) {
        case UART_DATA: {
            /* ============================================================
             * 收帧事件(等价 STM32 的 IDLE 空闲中断):
             * 总线静默超过 rx_timeout 后驱动上报,此时环形缓冲里是
             * "一帧"的完整字节。
             * ============================================================ */
            size_t buffered = 0;
            /* ↑ 环形缓冲中待读的字节总数 */

            uart_get_buffered_data_len(UART_BUS_PORT, &buffered);
            /* ↑ 先查询长度再读:一次事件可能累计了多帧数据 */

            while (buffered > 0) {
                /* ---- 分批读取:每批不超过 frame 缓冲区大小 ---- */
                size_t chunk = buffered > sizeof(frame) ? sizeof(frame) : buffered;
                /* ↑ chunk = 本次要读的字节数(取"剩余"与"缓冲上限"的较小值) */

                int n = uart_read_bytes(UART_BUS_PORT, frame, chunk, pdMS_TO_TICKS(20));
                /* ↑ 从环形缓冲读出 chunk 字节,最多等 20ms;
                 *   数据在事件时已在缓冲中,正常瞬间返回 n == chunk */

                if (n <= 0) {
                    /* ---- 防御:查询到有数据却读不到,记警告并退出内层循环 ---- */
                    ESP_LOGW(TAG, "read timeout with %d bytes buffered", (int)buffered);
                    break;
                }

                /* ---- 【系统日志】记录接收事件(帧长) ---- */
                ESP_LOGI(TAG, "recv frame %d bytes", n);

                /* ---- 【业务数据】原文打印到 console(无 TAG/级别,与线上字节一致)。
                 * 注意 console 目前双通道输出,USB1 与 USB2 均可见 ---- */
                printf("[uart1] ");
                for (int i = 0; i < n; i++) {
                    unsigned char c = frame[i];
                    /* 逐字节打印策略:
                     *  - 可打印字符(0x20~0x7E)原样输出,肉眼可读;
                     *  - 回车/换行原样输出(保留对端文本的排版);
                     *  - 其余控制字符/二进制以 \xHH 形式转义展示,
                     *    避免 ESC 等字符扰乱监控终端 */
                    if (c >= 0x20 && c < 0x7F) {
                        putchar(c);                          /* 可打印字符:直接输出 */
                    } else if (c == '\r' || c == '\n') {
                        putchar(c);                          /* 回车换行:原样输出 */
                    } else {
                        printf("\\x%02X", c);                /* 其他:十六进制转义 */
                    }
                }
                printf("\n");   /* 帧结束换行,与下一帧日志分隔 */

                /* ---- 【回显】把收到的字节原样发回 UART1 ----
                 * 这就是业务串口的核心功能:对端发什么,这里回什么 */
                int sent = uart_bus_send(frame, n);
                if (sent != n) {
                    /* 发送缓冲可能暂时写不下(如对端不发流控且缓冲满),
                     * 记录警告但不清数据,保证问题可观测 */
                    ESP_LOGW(TAG, "echo incomplete: %d/%d bytes", sent, n);
                }

                /* ---- 更新剩余字节数,继续下一批 ---- */
                buffered = buffered > (size_t)n ? buffered - (size_t)n : 0;
            }
            break;
        }

        case UART_BUFFER_FULL:
            /* ============================================================
             * 软件环形缓冲满:上层任务消费速度跟不上接收速度。
             * 处理策略:清空输入缓冲 + 重置事件队列,丢弃旧数据重新同步。
             * 理由:旧数据已失去时效,继续排队只会越来越慢;
             *      清空后至少保证后续新帧能正常处理(通信自愈)。
             * ============================================================ */
            ESP_LOGW(TAG, "rx ring buffer full, flushing");
            uart_flush_input(UART_BUS_PORT);   /* 丢弃环形缓冲中全部未读数据 */
            xQueueReset(s_evt_queue);          /* 清掉积压的事件,重新开始 */
            break;

        case UART_FIFO_OVF:
            /* ============================================================
             * 硬件 128 字节 FIFO 溢出:同一帧内 ISR 搬运不及。
             * 意味着线上数据在硬件层已经丢失,处理同"缓冲满":
             * 清空重同步,保证后续通信恢复正常。
             * ============================================================ */
            ESP_LOGW(TAG, "hardware fifo overflow, flushing");
            uart_flush_input(UART_BUS_PORT);   /* 丢弃残留的错误数据 */
            xQueueReset(s_evt_queue);          /* 清掉积压的事件 */
            break;

        case UART_FRAME_ERR:
            /* 帧错误:起始/停止位不符合 8N1 约定(常见于波特率不匹配或线路干扰)。
             * 只记录不清理:错误字节驱动会丢弃,数据流仍可继续 */
            ESP_LOGW(TAG, "frame error detected");
            break;

        case UART_PARITY_ERR:
            /* 奇偶校验错误:双方校验设置不一致或线路干扰(本工程未开校验,
             * 此事件在开启校验的配置下才可能出现) */
            ESP_LOGW(TAG, "parity error detected");
            break;

        case UART_BREAK:
            /* 对端发出 break 信号(线上持续低电平):通常表示对端异常复位,
             * 清空输入缓冲以丢弃半截帧 */
            ESP_LOGW(TAG, "break signal received, flushing");
            uart_flush_input(UART_BUS_PORT);
            break;

        default:
            /* 其余事件(如 UART_PATTERN_DET 模式检测)当前未启用,
             * 记录 debug 日志,避免未知事件被静默吞掉 */
            ESP_LOGD(TAG, "unhandled uart event: %d", (int)evt.type);
            break;
        }
    }
}

/* ---------------- 对外接口 ---------------- */

/**
 * @brief 初始化 UART1(115200 8N1 无流控)并启动回显任务。
 *
 * 初始化按固定顺序执行,每步失败立即返回错误码并记录日志,
 * 由调用方(主程序)用 ESP_ERROR_CHECK 决定是否中止启动。
 */
esp_err_t uart_bus_init(void)
{
    if (s_initialized) {
        /* ---- 幂等保护:重复初始化直接返回成功,防止重复分配资源 ---- */
        ESP_LOGW(TAG, "already initialized, skip");
        return ESP_OK;
    }

    /* ---- 第 1 步:参数配置(115200 8N1,禁用流控)----
     * 禁用流控的原因:排针只引出 TX/RX,回显业务也不需要流控。
     * 注意经典 ESP32 的 UART1 默认引脚 GPIO9/10 接片内 SPI Flash,
     * 所以引脚必须显式改到空闲的 GPIO4/5(见下面 uart_set_pin)。 */
    const uart_config_t cfg = {
        .baud_rate = UART_BUS_BAUD_RATE,     /* 波特率 115200 */
        .data_bits = UART_DATA_8_BITS,       /* 8 数据位 */
        .parity    = UART_PARITY_DISABLE,    /* 无校验 */
        .stop_bits = UART_STOP_BITS_1,       /* 1 停止位 */
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE, /* 禁用 RTS/CTS 硬件流控 */
        .source_clk = UART_SCLK_DEFAULT,     /* 时钟源由驱动按波特率自动选择 */
    };
    /* ↑ const 限定:配置对象初始化后不再修改,防止误改 */

    esp_err_t err = uart_param_config(UART_BUS_PORT, &cfg);
    /* ↑ 把配置写入 UART1 硬件寄存器 */
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "param config failed: %s", esp_err_to_name(err));
        /* ↑ esp_err_to_name() 把错误码转成可读字符串,便于定位问题 */
        return err;
    }

    /* ---- 第 2 步:引脚绑定 ----
     * uart_set_pin(端口, TX脚, RX脚, RTS脚, CTS脚);
     * CTS/RTS 传 UART_PIN_NO_CHANGE(-1) 表示不连接。
     * 这一步通过 GPIO 矩阵把 UART1 的信号路由到 GPIO4/5 */
    err = uart_set_pin(UART_BUS_PORT, UART_BUS_TX_GPIO, UART_BUS_RX_GPIO,
                       UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set pin failed: %s", esp_err_to_name(err));
        return err;
    }

    /* ---- 第 3 步:安装驱动 ----
     * 分配收发环形缓冲、创建事件队列、注册中断服务函数。
     * 参数:端口, 接收缓冲, 发送缓冲, 事件队列深度, 队列句柄输出, 中断分配标志(0=默认) */
    err = uart_driver_install(UART_BUS_PORT, UART_BUS_RX_BUF_SIZE, UART_BUS_TX_BUF_SIZE,
                              UART_BUS_EVT_QUEUE_LEN, &s_evt_queue, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "driver install failed: %s", esp_err_to_name(err));
        return err;
    }

    /* ---- 第 4 步:配置接收空闲超时(等价 STM32 空闲中断的阈值)----
     * 总线静默 3 个符号时间后,驱动触发 UART_DATA 事件上报一帧。
     * 注意:必须先 install 再设置,否则驱动不存在 */
    err = uart_set_rx_timeout(UART_BUS_PORT, UART_BUS_RX_TOUT_SYM);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set rx timeout failed: %s", esp_err_to_name(err));
        return err;
    }

    /* ---- 第 5 步:创建回显任务 ----
     * 任务名(监控器可见)、栈大小、参数(无)、优先级、句柄(不保存) */
    if (xTaskCreate(uart_bus_task, "uart_bus", UART_BUS_TASK_STACK,
                    NULL, UART_BUS_TASK_PRIO, NULL) != pdPASS) {
        ESP_LOGE(TAG, "task create failed");
        return ESP_ERR_NO_MEM;   /* 任务创建失败通常是堆内存不足 */
    }

    s_initialized = true;   /* 全部成功后才置位,保证失败时可重试 */

    ESP_LOGI(TAG, "initialized: UART1 @%d baud, GPIO%d(TX)/GPIO%d(RX), echo enabled",
             UART_BUS_BAUD_RATE, UART_BUS_TX_GPIO, UART_BUS_RX_GPIO);
    return ESP_OK;
}

/**
 * @brief 向业务串口发送数据。
 *
 * 线程安全性:uart_write_bytes() 内部持有驱动互斥锁,
 * 任何任务(HTTP 任务、主任务、本模块任务)并发调用都安全。
 */
int uart_bus_send(const void *data, size_t len)
{
    if (!s_initialized || data == NULL || len == 0) {
        return -1;   /* 参数防御:未初始化/空指针/零长度一律拒绝 */
    }
    /* uart_write_bytes 先把数据复制进发送环形缓冲立即返回,
     * 底层中断再逐步搬到线上,因此本函数不会长时间阻塞 */
    return uart_write_bytes(UART_BUS_PORT, data, len);
}
