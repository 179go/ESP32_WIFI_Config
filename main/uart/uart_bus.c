/*
 * ============================================================================
 * uart_bus.c - RS485 半双工总线实现(UART2)
 * ============================================================================
 *
 * 【数据流】
 *   RS485 A/B --(隔离器)--> UART2 RX --(驱动ISR)--> 软件环形缓冲
 *     --(UART_DATA 空闲事件)--> 接收任务切成整帧 --> s_rx_queue
 *     --> 上层 Modbus 协议 uart_bus_receive()
 *
 *   上层 uart_bus_send() --> DIR 拉高 --> UART2 TX --> 等发送完成 --> DIR 拉低
 *
 * 【方向控制】
 *   TPT75176 的 DE 与 /RE 在板上并联,由同一个 DIR 信号控制:
 *     DIR=1:驱动器使能,发送;DIR=0:接收器使能,接收。
 *   这里用普通 GPIO33 软件控制,不启用 ESP-IDF 的硬件 RS485 模式,
 *   时序直观、便于以后按 Modbus 需求调整。
 *
 * 【日志职责约定】(与主程序一致)
 *   - ESP_LOGx:事件/状态/错误等系统日志(带 TAG、级别、时间戳);
 *   - 接收帧默认只输出 debug 日志,避免 Modbus 周期报文刷屏。
 */

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"

#include "driver/uart.h"
#include "esp_log.h"

#include "uart_bus.h"

static const char *TAG = "uart_bus";

/* 接收帧队列的元素:长度 + 数据。固定大小,避免动态分配。 */
typedef struct {
    uint16_t len;
    uint8_t  data[UART_BUS_MAX_FRAME];
} uart_bus_frame_t;

static QueueHandle_t     s_evt_queue;   /* UART 驱动事件队列 */
static QueueHandle_t     s_rx_queue;    /* 接收帧队列(供上层协议读取) */
static SemaphoreHandle_t s_tx_lock;     /* 串行化发送与 DIR 切换 */
static bool              s_initialized;

/**
 * @brief 接收任务:阻塞等待 UART 事件,按空闲超时把数据切成帧入队。
 */
static void uart_bus_task(void *arg)
{
    (void)arg;

    uart_event_t evt;
    uint8_t chunk[UART_BUS_MAX_FRAME];
    uart_bus_frame_t frame;

    ESP_LOGI(TAG, "RS485 task started (UART%d, TX GPIO%d, RX GPIO%d, DIR GPIO%d, %d baud)",
             UART_BUS_PORT, UART_BUS_TX_GPIO, UART_BUS_RX_GPIO,
             UART_BUS_DIR_GPIO, UART_BUS_BAUD_RATE);

    for (;;) {
        if (xQueueReceive(s_evt_queue, &evt, portMAX_DELAY) != pdPASS) {
            continue;
        }

        switch (evt.type) {
        case UART_DATA: {
            /* 空闲超时后,环形缓冲里至少有一帧;可能累计多帧,循环读完。 */
            for (;;) {
                size_t buffered = 0;
                uart_get_buffered_data_len(UART_BUS_PORT, &buffered);
                if (buffered == 0) {
                    break;
                }

                size_t want = buffered > sizeof(chunk) ? sizeof(chunk) : buffered;
                int n = uart_read_bytes(UART_BUS_PORT, chunk, want, pdMS_TO_TICKS(20));
                if (n <= 0) {
                    ESP_LOGW(TAG, "read timeout with %u bytes buffered",
                             (unsigned)buffered);
                    break;
                }

                frame.len = (uint16_t)n;
                memcpy(frame.data, chunk, (size_t)n);

                if (xQueueSend(s_rx_queue, &frame, 0) != pdTRUE) {
                    ESP_LOGW(TAG, "rx queue full, drop %d bytes", n);
                } else {
                    ESP_LOGD(TAG, "rx frame %d bytes", n);
                }
            }
            break;
        }

        case UART_BUFFER_FULL:
            ESP_LOGW(TAG, "rx ring buffer full, flushing");
            uart_flush_input(UART_BUS_PORT);
            xQueueReset(s_evt_queue);
            break;

        case UART_FIFO_OVF:
            ESP_LOGW(TAG, "hardware fifo overflow, flushing");
            uart_flush_input(UART_BUS_PORT);
            xQueueReset(s_evt_queue);
            break;

        case UART_FRAME_ERR:
            ESP_LOGW(TAG, "frame error detected");
            break;

        case UART_PARITY_ERR:
            ESP_LOGW(TAG, "parity error detected");
            break;

        case UART_BREAK:
            ESP_LOGW(TAG, "break signal received, flushing");
            uart_flush_input(UART_BUS_PORT);
            break;

        default:
            ESP_LOGD(TAG, "unhandled uart event: %d", (int)evt.type);
            break;
        }
    }
}

esp_err_t uart_bus_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }

    /* ---- 1. UART2 参数:115200 8N1,无流控 ---- */
    const uart_config_t cfg = {
        .baud_rate = UART_BUS_BAUD_RATE,
        .data_bits = UART_DATA_8_BITS,
        .parity    = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    esp_err_t err = uart_param_config(UART_BUS_PORT, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "param config failed: %s", esp_err_to_name(err));
        return err;
    }

    /* ---- 2. 引脚绑定:TX=GPIO17, RX=GPIO16, RTS=GPIO33(DIR) ----
     * RS485 半双工模式下,UART 硬件用 RTS 控制收发方向:
     * 空闲时 RTS 为低(接收),发送期间拉高(发送)。 */
    err = uart_set_pin(UART_BUS_PORT, UART_BUS_TX_GPIO, UART_BUS_RX_GPIO,
                       UART_BUS_DIR_GPIO, UART_PIN_NO_CHANGE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set pin failed: %s", esp_err_to_name(err));
        return err;
    }

    /* ---- 3. 安装驱动:接收环形缓冲 + 事件队列;发送缓冲为 0 ----
     * 发送缓冲为 0 时 uart_write_bytes() 会阻塞到数据进入硬件 FIFO,
     * 这样硬件 RS485 能在最后一个字节移出后才释放 DIR,不会截断帧。 */
    err = uart_driver_install(UART_BUS_PORT, UART_BUS_RX_BUF_SIZE, UART_BUS_TX_BUF_SIZE,
                              UART_BUS_EVT_QUEUE_LEN, &s_evt_queue, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "driver install failed: %s", esp_err_to_name(err));
        return err;
    }

    /* ---- 4. 切换到 RS485 半双工模式(硬件自动控制 RTS/DIR) ---- */
    err = uart_set_mode(UART_BUS_PORT, UART_MODE_RS485_HALF_DUPLEX);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set RS485 mode failed: %s", esp_err_to_name(err));
        uart_driver_delete(UART_BUS_PORT);
        return err;
    }

    /* ---- 5. 接收空闲超时:总线静默 3 个符号时间后上报一帧 ---- */
    err = uart_set_rx_timeout(UART_BUS_PORT, UART_BUS_RX_TOUT_SYM);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set rx timeout failed: %s", esp_err_to_name(err));
        uart_driver_delete(UART_BUS_PORT);
        return err;
    }

    /* ---- 6. 发送锁与接收帧队列 ---- */
    s_tx_lock = xSemaphoreCreateMutex();
    s_rx_queue = xQueueCreate(UART_BUS_RX_QUEUE_LEN, sizeof(uart_bus_frame_t));
    if (s_tx_lock == NULL || s_rx_queue == NULL) {
        ESP_LOGE(TAG, "queue/mutex allocation failed");
        if (s_tx_lock != NULL) {
            vSemaphoreDelete(s_tx_lock);
            s_tx_lock = NULL;
        }
        if (s_rx_queue != NULL) {
            vQueueDelete(s_rx_queue);
            s_rx_queue = NULL;
        }
        uart_driver_delete(UART_BUS_PORT);
        return ESP_ERR_NO_MEM;
    }

    /* ---- 7. 接收任务 ---- */
    if (xTaskCreate(uart_bus_task, "uart_bus", UART_BUS_TASK_STACK,
                    NULL, UART_BUS_TASK_PRIO, NULL) != pdPASS) {
        ESP_LOGE(TAG, "task create failed");
        vSemaphoreDelete(s_tx_lock);
        s_tx_lock = NULL;
        vQueueDelete(s_rx_queue);
        s_rx_queue = NULL;
        uart_driver_delete(UART_BUS_PORT);
        return ESP_ERR_NO_MEM;
    }

    s_initialized = true;
    ESP_LOGI(TAG, "RS485 ready: UART%d @%d baud, TX=GPIO%d, RX=GPIO%d, DIR=GPIO%d",
             UART_BUS_PORT, UART_BUS_BAUD_RATE, UART_BUS_TX_GPIO,
             UART_BUS_RX_GPIO, UART_BUS_DIR_GPIO);
    return ESP_OK;
}

int uart_bus_send(const void *data, size_t len)
{
    if (!s_initialized || data == NULL || len == 0) {
        return -1;
    }

    if (xSemaphoreTake(s_tx_lock, pdMS_TO_TICKS(UART_BUS_TX_TIMEOUT_MS)) != pdTRUE) {
        ESP_LOGW(TAG, "tx lock timeout");
        return -1;
    }

    /* 发送期间由 UART 硬件自动拉高 RTS/DIR;这里只等最后一位移出,
     * 保证函数返回时总线已经释放,可以立刻接收对方的应答。 */
    int written = uart_write_bytes(UART_BUS_PORT, data, len);
    if (written == (int)len) {
        esp_err_t err = uart_wait_tx_done(UART_BUS_PORT,
                                          pdMS_TO_TICKS(UART_BUS_TX_TIMEOUT_MS));
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "tx done timeout");
        }
    } else {
        ESP_LOGW(TAG, "tx buffered %d/%u bytes", written, (unsigned)len);
    }

    xSemaphoreGive(s_tx_lock);
    return written;
}

int uart_bus_receive(uint8_t *buf, size_t cap, uint32_t timeout_ms)
{
    if (!s_initialized || buf == NULL || cap == 0) {
        return -1;
    }

    TickType_t ticks = (timeout_ms == UINT32_MAX)
                           ? portMAX_DELAY
                           : pdMS_TO_TICKS(timeout_ms);

    uart_bus_frame_t frame;
    if (xQueueReceive(s_rx_queue, &frame, ticks) != pdTRUE) {
        return 0;
    }

    size_t n = frame.len < cap ? frame.len : cap;
    memcpy(buf, frame.data, n);
    if (n < frame.len) {
        ESP_LOGW(TAG, "rx frame truncated: %u -> %u bytes",
                 (unsigned)frame.len, (unsigned)n);
    }
    return (int)n;
}
