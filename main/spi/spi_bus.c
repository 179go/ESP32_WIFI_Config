/*
 * ============================================================================
 * spi_bus.c - HLW8112 SPI 总线实现
 * ============================================================================
 *
 * 【为什么用 SPI3_HOST】
 *   原理图注释明确写的是 VSPI(SPI3),SCLK/MOSI/MISO 正好是 VSPI 的 IOMUX
 *   默认引脚 18/19/23;只有 CS 改到 GPIO25(默认 VSPI CS 是 GPIO5,
 *   本板 GPIO5 悬空且 GPIO15 已被 JTAG TDO 占用)。
 *
 * 【CS 时序】
 *   HLW8112 要求 SCSN 下降沿后至少半个 SCLK 才能开始传输,最后一个字节
 *   结束后至少半个 SCLK 才能拉高。这里 cs_ena_pretrans/posttrans = 1 个
 *   SPI 时钟周期,满足手册 t1/t2 ≥ 0.5 TSCLK 的要求。
 *
 * 【线程安全】
 *   spi_device_transmit() 由驱动对同一设备串行化,可在多个任务中调用。
 */

#include <string.h>

#include "driver/spi_master.h"
#include "esp_log.h"

#include "spi_bus.h"

#define SPI_BUS_HOST  SPI3_HOST   /* ESP32 的 VSPI */

static const char *TAG = "spi_bus";
static spi_device_handle_t s_device;

esp_err_t spi_bus_init(void)
{
    if (s_device != NULL) {
        return ESP_OK;
    }

    const spi_bus_config_t bus_cfg = {
        .mosi_io_num     = SPI_BUS_MOSI_GPIO,
        .miso_io_num     = SPI_BUS_MISO_GPIO,
        .sclk_io_num     = SPI_BUS_SCLK_GPIO,
        .quadwp_io_num   = -1,
        .quadhd_io_num   = -1,
        .max_transfer_sz = SPI_BUS_MAX_TRANSFER,
    };

    esp_err_t err = spi_bus_initialize(SPI_BUS_HOST, &bus_cfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_initialize failed: %s", esp_err_to_name(err));
        return err;
    }

    const spi_device_interface_config_t dev_cfg = {
        .clock_speed_hz  = SPI_BUS_CLOCK_HZ,
        .mode            = SPI_BUS_MODE,
        .spics_io_num    = SPI_BUS_CS_GPIO,
        .queue_size      = 1,
        .cs_ena_pretrans = 1,
        .cs_ena_posttrans = 1,
    };

    err = spi_bus_add_device(SPI_BUS_HOST, &dev_cfg, &s_device);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_add_device failed: %s", esp_err_to_name(err));
        spi_bus_free(SPI_BUS_HOST);
        return err;
    }

    ESP_LOGI(TAG, "HLW8112 SPI ready: SCLK=GPIO%d MOSI=GPIO%d MISO=GPIO%d CS=GPIO%d, %d Hz, mode %d",
             SPI_BUS_SCLK_GPIO, SPI_BUS_MOSI_GPIO, SPI_BUS_MISO_GPIO,
             SPI_BUS_CS_GPIO, SPI_BUS_CLOCK_HZ, SPI_BUS_MODE);
    return ESP_OK;
}

esp_err_t spi_bus_transfer(const uint8_t *tx, uint8_t *rx, size_t len)
{
    if (s_device == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (tx == NULL || len == 0 || len > SPI_BUS_MAX_TRANSFER) {
        return ESP_ERR_INVALID_ARG;
    }

    spi_transaction_t trans;
    memset(&trans, 0, sizeof(trans));
    trans.length    = len * 8;   /* 长度单位是 bit */
    trans.tx_buffer = tx;
    trans.rx_buffer = rx;        /* NULL 表示只写 */

    return spi_device_transmit(s_device, &trans);
}