/*
 * ============================================================================
 * uart_bus.h - UART1 业务串口模块(排针 GPIO4/GPIO5)
 * ============================================================================
 *
 * 【模块职责】
 *   负责对外业务串口(UART1)的初始化、接收与回显。
 *   外部设备(如另一个单片机、传感器、TTL 串口模块)通过排针接入本串口,
 *   发送任意数据,本模块会把收到的数据原样发回(回显 echo)。
 *
 * 【引脚选型说明】(对应原理图 J1 排针,芯片为经典 ESP32/ESP32-WROOM-32E)
 *   - GPIO4(TX) / GPIO5(RX) 对应排针 J1 的第 3/4 脚;
 *   - 为什么不用 UART1 默认引脚 GPIO9/10?经典 ESP32 模组的 GPIO6~11 与片内
 *     SPI Flash 相连,GPIO9/10 不可对外使用,因此通过 GPIO 矩阵显式映射到
 *     排针空闲脚,115200 波特率下性能完全无影响;
 *   - 为什么避开 GPIO1/3?它们是 UART0 console 的 TX/RX;
 *   - 为什么避开 GPIO0/12/15?它们是 strapping 引脚(GPIO0==BOOT 按键、
 *     GPIO12==MTDI 决定 Flash 电压、GPIO15==MTDO 决定启动日志),
 *     上电电平被外部电路拉错会导致启动异常;
 *   - GPIO5 同样是 strapping 引脚(默认内部上拉,上电应为高电平)。
 *     UART 空闲为高,正常外接设备不会拉低;若外接电路在 ESP32 上电阶段
 *     可能驱动低电平,需要换一个非 strapping 的 RX 引脚;
 *   - GPIO6~11 连接片内 SPI Flash,任何情况下都不可占用;GPIO34~39 仅输入,
 *     不能作 TX。
 *
 * 【接收模型(与 STM32 概念对照)】
 *   - ESP 的 UART 驱动自带中断服务函数(ISR),上层不用写中断;
 *   - 硬件 128 字节 FIFO + 软件环形缓冲,中断把字节搬进环形缓冲;
 *   - uart_set_rx_timeout() + UART_DATA 事件 == STM32 的 IDLE 空闲中断:
 *     总线静默 N 个符号时间后,驱动把已收到的字节打包成一帧上报;
 *   - UART_BUFFER_FULL / UART_FIFO_OVF / FRAME_ERR 等错误事件
 *     驱动错误恢复逻辑,保证通信异常时不卡死不丢状态。
 *
 * 【日志职责约定】
 *   - ESP_LOGx:模块事件/状态/错误日志(带 TAG、级别、时间戳);
 *   - printf  :业务数据原文展示(无日志格式,与串口线上字节一致)。
 */
#pragma once          /* 防止头文件被重复包含(现代写法,等价于 include guard) */

#include <stddef.h>   /* size_t 类型定义 */
#include "esp_err.h"  /* esp_err_t 错误码类型(ESP_OK 等) */
#include "driver/uart.h" /* UART 驱动 API:uart_config_t、uart_port_t 等 */

#ifdef __cplusplus
extern "C" {          /* 若被 C++ 文件包含,保持 C 链接约定(不产生符号改名) */
#endif

/* ---------------- 可配置参数(集中管理,改这里即可调整串口行为) ---------------- */

#define UART_BUS_PORT           UART_NUM_1
/* ↑ 使用 UART1 硬件外设(UART0 已被 console 日志占用) */

#define UART_BUS_BAUD_RATE      115200
/* ↑ 波特率:业务双方必须一致(外部设备/串口助手同步设为 115200) */

#define UART_BUS_TX_GPIO        4
/* ↑ UART1 的发送脚:排针 J1 第 3 脚,外部设备的 RX 接这里 */

#define UART_BUS_RX_GPIO        5
/* ↑ UART1 的接收脚:排针 J1 第 4 脚,外部设备的 TX 接这里 */

/* 驱动环形缓冲区大小(字节):覆盖偶发突发流量,正常一帧远小于此值 */
#define UART_BUS_RX_BUF_SIZE    1024
/* ↑ 接收环形缓冲:数据从硬件 FIFO 搬到这里的容量上限。
 *   缓冲满会触发 UART_BUFFER_FULL 事件(见 uart_bus.c 的处理) */

#define UART_BUS_TX_BUF_SIZE    512
/* ↑ 发送环形缓冲:uart_bus_send() 先写入这里,中断再逐步发到线上,
 *   因此发送函数不会长时间阻塞调用者 */

/* 事件队列深度:事件处理任务阻塞在队列上,容量无需很大 */
#define UART_BUS_EVT_QUEUE_LEN  16
/* ↑ 驱动产生的事件(收帧/错误等)先入此 FreeRTOS 队列,任务逐个处理。
 *   队列满时驱动会丢弃新事件并记录,16 个深度对 115200 绰绰有余 */

/* 接收空闲超时(符号时间):总线静默 N 个符号时间后上报一帧,
 * 等价 STM32 的 IDLE 空闲中断 + DMA 收到的帧长效果 */
#define UART_BUS_RX_TOUT_SYM    3
/* ↑ 例如 115200 波特率下 1 个符号时间 ≈ 8.7us,3 个 ≈ 26us。
 *   对端发完一帧停顿时,驱动 26us 后即可确认"这帧发完了",
 *   因此能正确切分不定长数据帧(这正是空闲中断的用途) */

/* 接收任务:一帧最大处理长度,超过则分批处理 */
#define UART_BUS_MAX_FRAME      256
/* ↑ 单次最多处理 256 字节,防止长帧占用过多栈空间 */

/* 接收任务栈与优先级:优先级高于 main(1)、低于 WiFi 相关任务 */
#define UART_BUS_TASK_STACK     4096
/* ↑ 任务栈 4KB:栈太大会浪费内存,太小会在打印/回显时栈溢出崩溃。
 *   FreeRTOS 会检查栈溢出(默认关闭,可开 CONFIG_FREERTOS_CHECK_STACKOVERFLOW) */

#define UART_BUS_TASK_PRIO      5
/* ↑ 任务优先级(数字越大越优先):高于 main 任务(1)保证及时处理收帧,
 *   低于 WiFi/协议栈任务(23 左右),避免抢占关键系统任务 */

/* ---------------- 对外接口 ---------------- */

/**
 * @brief 初始化 UART1 业务串口(115200 8N1,无流控)并启动回显任务。
 *        重复调用安全(内部幂等,第二次直接返回)。
 * @return ESP_OK 成功;失败时返回错误码并输出日志。
 */
esp_err_t uart_bus_init(void);

/**
 * @brief 向业务串口发送数据(线程安全,可跨任务调用)。
 * @param data 待发送数据指针(只读)
 * @param len  数据长度(字节)
 * @return 实际写入发送缓冲的字节数;失败返回 -1。
 */
int uart_bus_send(const void *data, size_t len);

#ifdef __cplusplus
}
#endif
