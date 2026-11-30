/*
 * ============================================================================
 * spi_bus.h - HLW8112 计量芯片 SPI 总线
 * ============================================================================
 *
 * 【硬件连接(对应功率检测 demo 板原理图)】
 *   ESP32 VSPI(SPI3):
 *     SCLK = GPIO18 → R12 33Ω → HLW8112 SCLK(10)
 *     MOSI = GPIO23 → R11 22Ω → HLW8112 SDI/RX(9)
 *     MISO = GPIO19 ← R25 22Ω ← HLW8112 SDO/TX(8)
 *     CS   = GPIO25 → R26 22Ω → HLW8112 SCSN(11)
 *   INT2 = GPIO27(暂不在本模块初始化,留给 HLW8112 驱动)
 *
 *   板上 SCSN/SPIEN 各有 4.7k 上拉,默认是 SPI 模式;
 *   CLKI 直接接地,芯片使用内部振荡器。
 *
 * 【SPI 参数】
 *   - 模式 1(CPOL=0,CPHA=1),依据 HLW8112 手册图 30/31:
 *       主机在 SCLK 上升沿更新 MOSI,HLW8112 在下降沿采样;
 *       HLW8112 在上升沿更新 SDO,主机在下降沿采样。
 *     注意:这里不是 mode 0,写错会导致读写数据整体错位。
 *   - 时钟 500 kHz:手册给出 SPI 最大时钟约 MCLK/4 ≈ 894 kHz,
 *     500 kHz 留足余量,后续可按实测提高;
 *   - 字节序:高位在前(ESP-IDF SPI 默认);
 *   - CS 由硬件自动控制,单次传输期间保持低电平。
 *
 * 【本模块只负责“总线”】
 *   不包含 HLW8112 寄存器命令、读写时序和换算;
 *   后续 hlw8112.c 驱动在 spi_bus_transfer() 之上拼命令/数据。
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SPI_BUS_SCLK_GPIO   18   /* VSPI SCK */
#define SPI_BUS_MOSI_GPIO   23   /* VSPI MOSI → HLW8112 SDI */
#define SPI_BUS_MISO_GPIO   19   /* VSPI MISO ← HLW8112 SDO */
#define SPI_BUS_CS_GPIO     25   /* HLW8112 SCSN(非默认 VSPI CS=GPIO5) */

#define SPI_BUS_CLOCK_HZ    500000   /* 500 kHz,手册上限约 894 kHz */
#define SPI_BUS_MODE        1        /* CPOL=0, CPHA=1(手册:上升沿写、下降沿读) */
#define SPI_BUS_MAX_TRANSFER 64      /* 单次传输最大字节数 */

/**
 * @brief 初始化 VSPI(SPI3)总线并挂载 HLW8112 设备。重复调用安全。
 * @return ESP_OK 成功;其他错误码表示总线初始化或添加设备失败。
 */
esp_err_t spi_bus_init(void);

/**
 * @brief 一次全双工 SPI 传输(CS 自动拉低→传输→拉高)。
 *
 * 典型用法:tx 中放 HLW8112 命令字节 + 读数据需要的填充字节,
 *           rx 中取回命令响应;写寄存器时 rx 可为 NULL。
 *
 * @param tx  发送缓冲(必须非空)
 * @param rx  接收缓冲(可为 NULL,表示只写)
 * @param len 传输字节数(1..SPI_BUS_MAX_TRANSFER)
 * @return ESP_OK 成功;未初始化/参数非法返回 ESP_ERR_INVALID_ARG/STATE。
 */
esp_err_t spi_bus_transfer(const uint8_t *tx, uint8_t *rx, size_t len);

#ifdef __cplusplus
}
#endif