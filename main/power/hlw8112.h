/*
 * ============================================================================
 * hlw8112.h - HLW8112 单相有功功率计量芯片驱动
 * ============================================================================
 *
 * 【硬件连接(功率检测 demo 板原理图)】
 *   SPI(由 spi_bus 初始化,mode 1:CPOL=0、CPHA=1):
 *     SCLK = GPIO18, MOSI = GPIO23, MISO = GPIO19, CS = GPIO25
 *   HLW8112:
 *     - VDD = 3.3V, VREF 外接 100nF;
 *     - CLKI 接地,使用内部振荡器;
 *     - SPIEN/SCSN 由板上 4.7k 上拉,默认 SPI 模式;
 *     - INT2 = GPIO27(本驱动暂不注册中断,留给以后)。
 *
 * 【两个电流通道】
 *   - A 通道:IAP/IAN(引脚 1/2),本板已接 CT;
 *   - B 通道:IBP/IBN(引脚 3/4),本版原理图打叉未接,
 *     软件默认也打开 B(ADC2ON=1),但实际读到的会是 0/噪声,
 *     等以后硬件把 B 通道接上即可直接使用;
 *   - 有功功率是独立寄存器 PowerPA / PowerPB,读两路不需要切通道;
 *     命令“选择通道 A/B”只影响功率因数、相位、视在功率这类
 *     依赖“当前通道”的寄存器。
 *
 * 【量纲约定】
 *   - read_power_w()   返回有功功率 W(有符号,反向功率为负);
 *   - read_voltage_v() 返回电压有效值 V;
 *   - read_current_a() 返回电流有效值 A;
 *   - read_raw() 返回寄存器原始值,调试/校准用。
 *
 * 【初始化要求】
 *   hlw8112_init() 必须在 spi_bus_init() 之后调用。
 *   初始化失败时由调用方决定是否致命;power_monitor 会持续报读失败。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- 通道定义 ---------------- */

/**
 * @brief HLW8112 电流通道编号。
 */
typedef enum {
    HLW8112_CHANNEL_A = 0,   /**< 电流通道 A:IAP/IAN,本板已接 CT。 */
    HLW8112_CHANNEL_B = 1,   /**< 电流通道 B:IBP/IBN,本版硬件未接。 */
} hlw8112_channel_t;

/** @brief 通道 A 的位掩码,用于 hlw8112_get_enabled_channels() 返回值。 */
#define HLW8112_CHANNEL_MASK_A    (1u << 0)
/** @brief 通道 B 的位掩码,用于 hlw8112_get_enabled_channels() 返回值。 */
#define HLW8112_CHANNEL_MASK_B    (1u << 1)
/** @brief A+B 两个通道的位掩码。 */
#define HLW8112_CHANNEL_MASK_ALL  (HLW8112_CHANNEL_MASK_A | HLW8112_CHANNEL_MASK_B)

/* ---------------- 原始寄存器快照 ---------------- */

/**
 * @brief HLW8112 原始寄存器快照(未换算成工程单位)。
 *
 * 由 hlw8112_read_raw() 填充,主要用于上板调试和校准。
 */
typedef struct {
    int32_t  active_power;   /**< PowerPA / PowerPB,32 位有符号,反向功率为负。 */
    int32_t  rms_current;    /**< RmsIA / RmsIB,24 位无符号原始值。 */
    int32_t  rms_voltage;    /**< RmsU,24 位无符号原始值。 */
    uint32_t status;         /**< EMUStatus,24 位状态位。 */
} hlw8112_raw_t;

/* ---------------- 初始化与配置 ---------------- */

/**
 * @brief 初始化 HLW8112:复位、写使能、SYSCON(PGA/ADC)、通道选择、
 *        读转换系数并做通信自检。
 *
 * 默认配置:
 *   - 电流 A/B PGA = 8(本板原理图要求);
 *   - 电压 PGA = 1;
 *   - ADC1(A)/ADC2(B)/ADC3(U) 全部打开;
 *   - 使能通道 A 和 B,默认对 PF/相位使用通道 A。
 *
 * 初始化完成后:
 *   - A/B 两路有功功率都可以读取;
 *   - 转换系数已缓存,Rms/Power 读取可直接换算;
 *   - 本版硬件 IBP/IBN 悬空,所以 B 通道读数会是 0/噪声。
 *
  * @return ESP_OK 初始化成功;
 *         ESP_ERR_NO_MEM 互斥锁创建失败;
 *         ESP_ERR_INVALID_RESPONSE SYSCON 回读不一致或系数全部无效;
 *         其余为 SPI 传输错误码。
 * @note 必须在 spi_bus_init() 成功之后调用。
 * @note 可重复调用;已初始化时直接返回 ESP_OK。
 * @note 初始化失败不会破坏配网/MQTT,调用方可以只记录 warning。
 */
esp_err_t hlw8112_init(void);

/**
 * @brief 软件复位 HLW8112(命令 0xEA 0x96)。
 *
 * 复位会清掉 SYSCON、PGA、通道选择等全部配置,复位成功后驱动会把
 * s_initialized 清零,必须重新调用 hlw8112_init()。
 *
  * @return ESP_OK 复位命令发送成功;
 *         ESP_ERR_INVALID_STATE 驱动尚未初始化(锁未创建);
 *         其余为 SPI 传输错误码。
 * @note 函数返回前会等待 100ms 让芯片启动。
 */
esp_err_t hlw8112_reset(void);

/**
 * @brief 手动发送一次写使能命令(0xEA 0xE5)。
 *
 * 通常不需要单独调用:写寄存器接口内部会自动发送写使能。
 * 本接口留给需要自行拼多帧写序列的调试/校准场景。
 *
  * @return ESP_OK 命令发送成功;
 *         ESP_ERR_INVALID_STATE 驱动尚未初始化(锁未创建);
 *         其余为 SPI 传输错误码。
 */
esp_err_t hlw8112_write_enable(void);

/**
 * @brief 打开或关闭指定电流通道的 ADC。
 *
 * - 打开/关闭 A:操作 SYSCON.ADC1ON(bit9);
 * - 打开/关闭 B:操作 SYSCON.ADC2ON(bit10);
 * - PGAIB 由 hlw8112_init() 或 hlw8112_set_current_pga() 配置,
 *   开关通道不会覆盖已设置的 PGA。
 *
 * 本板默认 A/B 都打开。B 通道的 IBP/IBN 在本版硬件上悬空,
 * 打开后读数接近 0 或噪声,属于正常现象。
 *
 * @param[in] ch     目标通道,只接受 HLW8112_CHANNEL_A/B。
 * @param[in] enable true=打开 ADC;false=关闭 ADC。
 * @return ESP_OK 成功;
 *         ESP_ERR_INVALID_STATE 驱动未初始化或读 SYSCON 失败;
 *         ESP_ERR_INVALID_ARG 通道号非法;
 *         ESP_ERR_INVALID_RESPONSE 回读值与写入值不一致;
 *         其余为 SPI 传输错误码。
 * @note 关闭某通道后,读取该通道功率/电流会返回 ESP_ERR_INVALID_STATE。
 */
esp_err_t hlw8112_enable_channel(hlw8112_channel_t ch, bool enable);

/**
 * @brief 获取当前已使能的电流通道位掩码。
 *
 * @param[out] mask 输出掩码:
 *                   bit0=1 表示 A 通道已使能;
 *                   bit1=1 表示 B 通道已使能。
 * @return ESP_OK 成功;
 *         ESP_ERR_INVALID_ARG mask 为空;
 *         ESP_ERR_INVALID_STATE 驱动尚未初始化(锁未创建)。
 */
esp_err_t hlw8112_get_enabled_channels(uint8_t *mask);

/**
 * @brief 选择“当前通道”,影响功率因数、相位、视在功率等寄存器。
 *
 * 发送 0xEA 0x5A(通道 A)或 0xEA 0xA5(通道 B)。
 * 注意:PowerPA/PowerPB 是独立寄存器,读取有功功率不需要调用本函数。
 *
 * @param[in] ch 目标通道,只接受 HLW8112_CHANNEL_A/B。
 * @return ESP_OK 命令发送成功;
 *         ESP_ERR_INVALID_STATE 驱动未初始化,或目标通道未使能;
 *         ESP_ERR_INVALID_ARG 通道号非法;
 *         其余为 SPI 传输错误码。
 */
esp_err_t hlw8112_select_channel(hlw8112_channel_t ch);

/**
 * @brief 设置 A 或 B 电流通道的 PGA 放大倍数。
 *
 * @param[in] ch  目标通道,只接受 HLW8112_CHANNEL_A/B。
 * @param[in] pga PGA 倍数,只接受 1、2、4、8、16。
 * @return ESP_OK 成功;
 *         ESP_ERR_INVALID_STATE 驱动未初始化;
 *         ESP_ERR_INVALID_ARG 通道号或 PGA 非法;
 *         ESP_ERR_INVALID_RESPONSE 回读值与写入值不一致;
 *         其余为 SPI 传输错误码。
 * @note 运行时修改 PGA 后芯片转换系数可能变化;量产建议在 init 前
 *       确定 PGA,若运行中修改,重新调用 hlw8112_init() 刷新系数。
 */
esp_err_t hlw8112_set_current_pga(hlw8112_channel_t ch, uint8_t pga);

/**
 * @brief 设置电压通道 PGA 放大倍数。
 *
 * @param[in] pga PGA 倍数,只接受 1、2、4、8、16。
 * @return ESP_OK 成功;
 *         ESP_ERR_INVALID_STATE 驱动未初始化;
 *         ESP_ERR_INVALID_ARG PGA 非法;
 *         ESP_ERR_INVALID_RESPONSE 回读值与写入值不一致;
 *         其余为 SPI 传输错误码。
 * @note 修改后同样建议重新 hlw8112_init() 以刷新转换系数。
 */
esp_err_t hlw8112_set_voltage_pga(uint8_t pga);

/* ---------------- 测量读取 ---------------- */

/**
 * @brief 读取指定通道的有功功率,单位 W。
 *
 * A 通道读 PowerPA(0x2C),B 通道读 PowerPB(0x2D),
 * 按手册 9.3 换算成工程值。B 通道必须先使能。
 *
 * @param[in]  ch      目标通道,只接受 HLW8112_CHANNEL_A/B。
 * @param[out] power_w 输出有功功率,单位 W;反向功率为负值。
 * @return ESP_OK 成功;
 *         ESP_ERR_INVALID_ARG power_w 为空或通道号非法;
 *         ESP_ERR_INVALID_STATE 驱动未初始化,或该通道未使能;
 *         其余为 SPI 传输错误码。
 * @note 本版硬件 B 通道 IBP/IBN 悬空,B 功率是 0/噪声。
 */
esp_err_t hlw8112_read_power_w(hlw8112_channel_t ch, float *power_w);

/**
 * @brief 一次读取 A/B 两路有功功率,单位 W。
 *
 * 两路功率寄存器独立,不需要切换通道;两次读在同一个锁内完成,
 * 尽量保证快照一致。要求 A/B 两个通道都已使能。
 *
 * @param[out] power_w_a A 通道有功功率输出,单位 W。
 * @param[out] power_w_b B 通道有功功率输出,单位 W。
 * @return ESP_OK 成功;
 *         ESP_ERR_INVALID_ARG 任一输出指针为空;
 *         ESP_ERR_INVALID_STATE 驱动未初始化,或 A/B 未全部使能;
 *         其余为 SPI 传输错误码。
 * @note 本版硬件 B 通道 IBP/IBN 悬空,B 输出是 0/噪声。
 */
esp_err_t hlw8112_read_both_power_w(float *power_w_a, float *power_w_b);

/**
 * @brief 读取电压有效值,单位 V。
 *
 * 读 RmsU(0x26) 24 位原始值,按手册 9.2 换算。
 *
 * @param[out] voltage_v 输出电压有效值,单位 V。
 * @return ESP_OK 成功;
 *         ESP_ERR_INVALID_ARG voltage_v 为空;
 *         ESP_ERR_INVALID_STATE 驱动未初始化;
 *         其余为 SPI 传输错误码。
 */
esp_err_t hlw8112_read_voltage_v(float *voltage_v);

/**
 * @brief 读取指定通道的电流有效值,单位 A。
 *
 * A 通道读 RmsIA(0x24),B 通道读 RmsIB(0x25),
 * 按手册 9.1 换算。B 通道必须先使能。
 *
 * @param[in]  ch        目标通道,只接受 HLW8112_CHANNEL_A/B。
 * @param[out] current_a 输出电流有效值,单位 A。
 * @return ESP_OK 成功;
 *         ESP_ERR_INVALID_ARG current_a 为空或通道号非法;
 *         ESP_ERR_INVALID_STATE 驱动未初始化,或该通道未使能;
 *         其余为 SPI 传输错误码。
 * @note 本版硬件 B 通道 IBP/IBN 悬空,B 输出是 0/噪声。
 */
esp_err_t hlw8112_read_current_a(hlw8112_channel_t ch, float *current_a);

/**
 * @brief 读取指定通道的原始寄存器快照(调试/校准用)。
 *
 * 一次读取 PowerPA/PowerPB、RmsIA/RmsIB、RmsU、EMUStatus,
 * 返回芯片原始值,不做工程单位换算。
 *
 * @param[in]  ch  目标通道,只接受 HLW8112_CHANNEL_A/B。
 * @param[out] out 原始值结构体,字段含义见 hlw8112_raw_t。
 * @return ESP_OK 成功;
 *         ESP_ERR_INVALID_ARG out 为空或通道号非法;
 *         ESP_ERR_INVALID_STATE 驱动未初始化,或该通道未使能;
 *         其余为 SPI 传输错误码。
 * @note 四个寄存器不是硬件同步采样的,只是连续读取的快照。
 */
esp_err_t hlw8112_read_raw(hlw8112_channel_t ch, hlw8112_raw_t *out);

/* ---------------- 底层寄存器访问(调试/校准) ---------------- */

/**
 * @brief 读取 HLW8112 寄存器的原始字节。
 *
 * 数据按大端返回:buf[0] 是高字节。供调试、校准和读取
 * 手册中未封装的其他寄存器使用。
 *
 * @param[in]  addr 7 位寄存器地址(0x00~0x7F)。
 * @param[out] buf  输出缓冲区。
 * @param[in]  len  要读取的字节数,允许 1~4。
 * @return ESP_OK 成功;
 *         ESP_ERR_INVALID_STATE 驱动尚未初始化(锁未创建);
 *         ESP_ERR_INVALID_ARG buf 为空或 len 越界;
 *         其余为 SPI 传输错误码。
 * @note 本函数线程安全,内部使用 s_lock。
 */
esp_err_t hlw8112_read_reg(uint8_t addr, uint8_t *buf, size_t len);

/**
 * @brief 写入 HLW8112 寄存器的原始字节。
 *
 * 内部会先发送写使能命令 0xEA 0xE5,再发写命令和数据。
 * 数据按大端传入:buf[0] 必须是高字节。
 *
 * @param[in] addr 7 位寄存器地址(0x00~0x7F)。
 * @param[in] buf  待写数据。
 * @param[in] len  要写入的字节数,允许 1~4。
 * @return ESP_OK 成功;
 *         ESP_ERR_INVALID_STATE 驱动尚未初始化(锁未创建);
 *         ESP_ERR_INVALID_ARG buf 为空或 len 越界;
 *         其余为写使能或 SPI 传输错误码。
 * @note SPI 没有写应答;需要确认写入结果时请接着调用 hlw8112_read_reg()。
 * @note 本函数线程安全,内部使用 s_lock。
 */
esp_err_t hlw8112_write_reg(uint8_t addr, const uint8_t *buf, size_t len);

#ifdef __cplusplus
}
#endif