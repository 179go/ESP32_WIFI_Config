/*
 * ============================================================================
 * uart_bus.h - RS485 半双工总线模块(UART2)
 * ============================================================================
 *
 * 【模块职责】
 *   按功率检测 demo 板原理图,把原来的 UART1 回显口改为板载隔离 RS485:
 *     1. 初始化 UART2:TX=GPIO17、RX=GPIO16、115200 8N1、无硬件流控;
 *     2. DIR=GPIO33 由 UART 硬件 RS485 半双工模式(RTS 信号)自动控制;
 *     3. 接收任务按空闲超时切帧,把整帧放进队列供后续 Modbus 协议层读取;
 *     4. uart_bus_send() 只在发送期间持有串口,方向切换由硬件完成。
 *
 * 【重要:默认不焊接的电阻】
 *   原理图第 2 页备注“默认不焊接 R34,R35,R57”(图中 DIR 串联电阻实际标为
 *   R56,备注与位号不一致,按 R56 理解)。这三颗 22Ω 不焊时:
 *     - ESP32 的 GPIO16/17/33 仍然可以正常初始化;
 *     - 但信号不会到达 U1x 隔离器和 TPT75176 收发器,RS485 总线不通。
 *   需要真正使用 RS485 时,补焊 R34(RX)、R35(TX)、R56(DIR)。
 *
 * 【为什么不再回显】
 *   RS485 是半双工总线,回显会占用总线并破坏后续 Modbus 帧;
 *   因此本模块只接收和入队,是否回复完全由上层协议决定。
 *
 * 【引脚说明(对应原理图)】
 *   - GPIO17 = ESP32_TX2 → R35(22Ω, DNP) → 隔离器 U14 → U11 DI;
 *   - GPIO16 = ESP32_RX2 ← R34(22Ω, DNP) ← 隔离器 U12 ← U11 RO;
 *   - GPIO33 = ESP32_IO33 → R56(22Ω, DNP) → 隔离器 U13 → U11 DE/RE。
 *   注意 GPIO16/17 同时也被 HLW8112 的 UART 备用通道(R28/R29, DNP)占用;
 *   本工程默认 HLW8112 走 SPI,所以两者不冲突。
 *
 * 【日志职责约定】
 *   - ESP_LOGx:事件/状态/错误日志(带 TAG、级别、时间戳);
 *   - 数据帧默认只打 debug 日志,避免总线报文刷屏。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "driver/uart.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- 可配置参数(集中管理,改这里即可调整串口行为) ---------------- */

#define UART_BUS_PORT           UART_NUM_2   /* RS485 使用 UART2 */
#define UART_BUS_BAUD_RATE      115200       /* 波特率:Modbus 常见 9600/19200/115200 */
#define UART_BUS_TX_GPIO        17           /* ESP32_TX2 → 隔离器 → RS485 DI */
#define UART_BUS_RX_GPIO        16           /* ESP32_RX2 ← 隔离器 ← RS485 RO */
#define UART_BUS_DIR_GPIO       33           /* ESP32_IO33 → 隔离器 → RS485 DE/RE */

/* 驱动环形缓冲区大小(字节) */
#define UART_BUS_RX_BUF_SIZE    1024
/* 发送缓冲设为 0:uart_write_bytes() 会阻塞到数据全部进入硬件 FIFO,
 * 配合硬件 RS485 半双工模式可精确控制 DIR 释放时刻,避免环形缓冲
 * 尚未排空就提前切回接收。Modbus 帧很短,阻塞时间可以接受。 */
#define UART_BUS_TX_BUF_SIZE    0

/* 事件队列深度:事件处理任务阻塞在队列上,容量无需很大 */
#define UART_BUS_EVT_QUEUE_LEN  16

/* 接收空闲超时(符号时间):总线静默 N 个符号时间后上报一帧 */
#define UART_BUS_RX_TOUT_SYM    3

/* 单帧最大长度(字节);超长帧会被拆成多帧入队 */
#define UART_BUS_MAX_FRAME      256

/* 接收帧队列深度(供 Modbus 协议层取帧) */
#define UART_BUS_RX_QUEUE_LEN   8

/* 接收任务栈与优先级 */
#define UART_BUS_TASK_STACK     4096
#define UART_BUS_TASK_PRIO      5

/* 取发送锁以及等待最后一位移出的最长时间 */
#define UART_BUS_TX_TIMEOUT_MS  100

/* ---------------- 对外接口 ---------------- */

/**
 * @brief 初始化 RS485 总线(UART2 + DIR GPIO)并启动接收任务。
 *        重复调用安全(内部幂等)。
 * @return ESP_OK 成功;其他错误码表示配置/驱动安装/任务创建失败。
 */
esp_err_t uart_bus_init(void);

/**
 * @brief 通过 RS485 发送一帧数据。
 *
 * 内部流程:取发送锁 → uart_write_bytes → uart_wait_tx_done → 释放发送锁。
 *           DIR 由 UART 硬件在发送期间自动拉高,发送完成后自动拉低。
 * 线程安全:多个任务可以并发调用,发送会被串行化。
 *
 * @param data 待发送数据指针(只读)
 * @param len  数据长度(字节)
 * @return 实际写入 UART 驱动的字节数;未初始化/参数非法/取锁超时返回 -1。
 */
int uart_bus_send(const void *data, size_t len);

/**
 * @brief 从接收帧队列取一帧数据。
 *
 * 接收任务按 UART 空闲超时切帧;若一帧超过 UART_BUS_MAX_FRAME 会被拆分。
 *
 * @param buf        输出缓冲
 * @param cap        输出缓冲容量
 * @param timeout_ms 等待毫秒数;传 UINT32_MAX 表示永久等待,0 表示不等待。
 * @return 实际拷贝的字节数;超时返回 0;未初始化/参数非法返回 -1。
 */
int uart_bus_receive(uint8_t *buf, size_t cap, uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif