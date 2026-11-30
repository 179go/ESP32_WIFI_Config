/*
 * ============================================================================
 * hlw8112.c - HLW8112 单相有功功率计量芯片驱动实现
 * ============================================================================
 *
 * 【SPI 命令格式(手册图 30/31)】
 *   SPI 模式:mode 1(CPOL=0, CPHA=1)。手册明确:
 *     主机在 SCLK 上升沿更新 MOSI,HLW8112 在下降沿采样;
 *     HLW8112 在 SCLK 上升沿更新 SDO,主机在下降沿采样。
 *   读:  SCSN 拉低 → 1 字节命令(bit7=0, bit6:0=寄存器地址)
 *        → 后续字节从 SDO 输出数据(高字节在前);
 *   写:  先发写使能命令 0xEA 0xE5,再发 1 字节命令(bit7=1, 地址)
 *        + 数据(高字节在前);
 *   特殊命令: 0xEA 0x96 复位,0xEA 0x5A 选通道 A,0xEA 0xA5 选通道 B。
 *
 * 【两个电流通道】
 *   本驱动默认把 A/B 两个通道都打开(SYSCON.ADC2ON=1, PGAIA=PGAIB=8)。
 *   有功功率寄存器 PowerPA / PowerPB 是独立的 32 位寄存器,
 *   读两路功率不需要切换通道;切换通道只影响 PF/相位/视在功率。
 *
 *   本版 demo 板 IBP/IBN 悬空,所以 B 通道读数会是 0 或噪声;
 *   等后续硬件把 B 通道接上,驱动和 power_monitor 不需要再改。
 *
 * 【换算公式(手册 9.1~9.3)】
 *   电流有效值(mA) = RmsIA × RmsIAC / (K1 × 2^23)
 *   电压有效值(10mV) = RmsU × RmsUC / (K2 × 2^22)
 *   有功功率(W)     = PowerPA × PowerPAC / (K1 × K2 × 2^31)
 *   其中:
 *     K1 = 电流采样等效电阻 / 1mΩ(本板用 CT + 20Ω burden,见下方常数);
 *     K2 = 实际电压分压比 / (1kΩ/1MΩ)(本板 400k/220Ω,见下方常数)。
 *
 *   手册“免校表”系数是在电流 PGA=16、电压 PGA=1 条件下给出的;
 *   本板电流 PGA=8,所以换算时乘 (16/8)=2 的 PGA 修正系数。
 *   最后再用 POWER_CAL/CURRENT_CAL/VOLTAGE_CAL 做负载标定。
 *
 * 【寄存器更新率】
 *   Rms/Power 寄存器的更新率约 3.4/6.8/13.65/27.3Hz(手册),
 *   power_monitor 的 200ms 轮询可能读到重复值,属于正常现象。
 */

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"

#include "hlw8112.h"
#include "spi_bus.h"

static const char *TAG = "hlw8112";

/* ---------------- 寄存器地址(手册第 31/32/33 页) ---------------- */

#define HLW8112_REG_SYSCON       0x00   /* 系统控制:PGA/ADC 使能 */
#define HLW8112_REG_RMS_IA       0x24   /* A 通道电流有效值,3 字节 */
#define HLW8112_REG_RMS_IB       0x25   /* B 通道电流有效值,3 字节 */
#define HLW8112_REG_RMS_U        0x26   /* 电压有效值,3 字节 */
#define HLW8112_REG_POWER_PA     0x2C   /* A 通道有功功率,4 字节有符号 */
#define HLW8112_REG_POWER_PB     0x2D   /* B 通道有功功率,4 字节有符号 */
#define HLW8112_REG_EMU_STATUS   0x2F   /* 计量状态,3 字节 */
#define HLW8112_REG_SYS_STATUS   0x43   /* 系统状态,1 字节 */

/* 只读转换系数寄存器(芯片上电后自动计算) */
#define HLW8112_REG_RMS_IAC      0x70   /* A 通道电流有效值转换系数 */
#define HLW8112_REG_RMS_IBC      0x71   /* B 通道电流有效值转换系数 */
#define HLW8112_REG_RMS_UC       0x72   /* 电压有效值转换系数 */
#define HLW8112_REG_POWER_PAC    0x73   /* A 通道有功功率转换系数 */
#define HLW8112_REG_POWER_PBC    0x74   /* B 通道有功功率转换系数 */

/* ---------------- SYSCON 位定义(手册 8.2.1) ---------------- */

#define HLW8112_SYSCON_ADC3ON    (1u << 11)  /* 电压通道 U 测量使能 */
#define HLW8112_SYSCON_ADC2ON    (1u << 10)  /* 电流通道 B 测量使能 */
#define HLW8112_SYSCON_ADC1ON    (1u << 9)   /* 电流通道 A 测量使能 */
#define HLW8112_SYSCON_PGAIB_SHIFT 6         /* PGAIB[2:0] */
#define HLW8112_SYSCON_PGAU_SHIFT  3         /* PGAU[2:0] */
#define HLW8112_SYSCON_PGAIA_SHIFT 0         /* PGAIA[2:0] */
#define HLW8112_SYSCON_PGA_MASK    0x7u

/* ---------------- SPI 特殊命令 ---------------- */

#define HLW8112_CMD_WRITE_ENABLE  0xE5   /* 0xEA 0xE5 */
#define HLW8112_CMD_RESET         0x96   /* 0xEA 0x96 */
#define HLW8112_CMD_CHANNEL_A     0x5A   /* 0xEA 0x5A */
#define HLW8112_CMD_CHANNEL_B     0xA5   /* 0xEA 0xA5 */
#define HLW8112_CMD_PREFIX        0xEA

/* ============================================================================
 * 硬件前端与标定参数
 * ============================================================================
 * 下面这组常数是唯一需要按实际硬件修改的地方。
 *
 * 电流通道:
 *   CT 变比 2000:1,burden = R20+R21 = 20Ω。
 *   K1 = (burden / CT 变比) / 1mΩ = (20/2000)/0.001 = 10。
 *
 * 电压通道:
 *   ZMPT101L 变比 1:1,R4~R7 共 400k,R10 = 220Ω。
 *   实际分压比 = 220/400220 ≈ 1/1819;
 *   K2 = 实际分压比 / (1kΩ/1MΩ) = (220/400220)/0.001 ≈ 0.5498。
 *
 * 手册免校表条件:电流 PGA=16、电压 PGA=1。
 * 本板电流 PGA=8,因此乘以 16/8=2 的 PGA 修正。
 * 最终功率/电压/电流再用 CAL 系数按标准表标定。
 */
#define HLW8112_CT_RATIO_A        2000.0f
#define HLW8112_BURDEN_OHM_A      20.0f
#define HLW8112_K1_A              ((HLW8112_BURDEN_OHM_A / HLW8112_CT_RATIO_A) / 0.001f)

#define HLW8112_CT_RATIO_B        2000.0f   /* B 通道以后接不同 CT 时改这里 */
#define HLW8112_BURDEN_OHM_B      20.0f     /* B 通道以后接不同 burden 时改这里 */
#define HLW8112_K1_B              ((HLW8112_BURDEN_OHM_B / HLW8112_CT_RATIO_B) / 0.001f)

#define HLW8112_PT_RATIO          1818.0f   /* 400k / 220Ω */
#define HLW8112_K2                (1000.0f / HLW8112_PT_RATIO)

#define HLW8112_CURRENT_PGA_A     8
#define HLW8112_CURRENT_PGA_B     8
#define HLW8112_VOLTAGE_PGA       1
#define HLW8112_PGA_REFERENCE     16.0f     /* 手册免校表条件的电流 PGA */

#define HLW8112_CURRENT_GAIN_A    (HLW8112_PGA_REFERENCE / (float)HLW8112_CURRENT_PGA_A)
#define HLW8112_CURRENT_GAIN_B    (HLW8112_PGA_REFERENCE / (float)HLW8112_CURRENT_PGA_B)
#define HLW8112_VOLTAGE_GAIN      (1.0f / (float)HLW8112_VOLTAGE_PGA)
#define HLW8112_POWER_GAIN_A      (HLW8112_CURRENT_GAIN_A * HLW8112_VOLTAGE_GAIN)
#define HLW8112_POWER_GAIN_B      (HLW8112_CURRENT_GAIN_B * HLW8112_VOLTAGE_GAIN)

/* 实测标定系数:默认 1.0,接标准表后按比例修改 */
#define HLW8112_POWER_CAL_A       1.0f
#define HLW8112_POWER_CAL_B       1.0f
#define HLW8112_CURRENT_CAL_A     1.0f
#define HLW8112_CURRENT_CAL_B     1.0f
#define HLW8112_VOLTAGE_CAL       1.0f

#define HLW8112_POW2_23           8388608.0f    /* 2^23 */
#define HLW8112_POW2_22           4194304.0f    /* 2^22 */
#define HLW8112_POW2_31           2147483648.0f /* 2^31 */

/* ---------------- 驱动内部状态 ---------------- */

static SemaphoreHandle_t s_lock;          /* 多寄存器序列互斥 */
static bool              s_initialized;   /* 初始化完成标志 */
static uint8_t           s_enabled_mask;  /* 已使能的通道位掩码 */

/* 上电后由芯片计算、初始化时读出的转换系数 */
static uint16_t s_rms_iac;
static uint16_t s_rms_ibc;
static uint16_t s_rms_uc;
static uint16_t s_power_pac;
static uint16_t s_power_pbc;

/* ---------------- 内部工具 ---------------- */

/**
 * @brief 把 PGA 放大倍数转换成 SYSCON 寄存器中的 3 位编码。
 *
 * 手册 8.2.1 的编码规则:
 *   000 -> PGA=1
 *   001 -> PGA=2
 *   010 -> PGA=4
 *   011 -> PGA=8
 *   1XX -> PGA=16
 *
 * @param[in] pga PGA 放大倍数,只接受 1、2、4、8、16。
 * @return 3 位寄存器编码(0x0~0x4);pga 非法时返回 0xFF。
 */
static uint8_t pga_to_code(uint8_t pga)
{
    switch (pga) {
    case 1:  return 0x0;   /* 000 */
    case 2:  return 0x1;   /* 001 */
    case 4:  return 0x2;   /* 010 */
    case 8:  return 0x3;   /* 011 */
    case 16: return 0x4;   /* 1XX */
    default: return 0xFF;
    }
}

/**
 * @brief 发送 HLW8112 的两字节特殊命令。
 *
 * 用于:
 *   - 写使能 0xEA 0xE5
 *   - 软复位 0xEA 0x96
 *   - 选通道 A 0xEA 0x5A
 *   - 选通道 B 0xEA 0xA5
 *
 * @param[in] high 命令首字节(目前固定为 0xEA)。
 * @param[in] low  命令第二字节。
 * @return ESP_OK 表示 SPI 传输成功;其余为 spi_bus_transfer() 返回的错误码。
 * @note 本函数不负责加锁,调用者必须保证命令之间的时序;芯片是否有响应
 *       需要调用者通过回读寄存器确认。
 */
static esp_err_t special_cmd(uint8_t high, uint8_t low)
{
    uint8_t cmd[2] = { high, low };
    return spi_bus_transfer(cmd, NULL, sizeof(cmd));
}

/**
 * @brief 读取一个 HLW8112 寄存器(内部函数,调用者必须已持有 s_lock)。
 *
 * SPI 帧格式:
 *   1 字节命令(bit7=0,bit6:0=寄存器地址)
 *   + len 字节填充(全 0),芯片在 SDO 上返回的数据位于 rx[1..len]。
 *
 * @param[in]  addr 7 位寄存器地址(0x00~0x7F)。
 * @param[out] buf  输出缓冲区,容量至少为 len 字节。
 * @param[in]  len  要读取的字节数,允许 1~4。
 * @return ESP_OK 成功;
 *         ESP_ERR_INVALID_ARG buf 为空或 len 越界;
 *         其余为 spi_bus_transfer() 的传输错误码。
 * @note 数据按大端存放:buf[0] 是高字节。
 * @warning 本函数不做互斥,必须由持有 s_lock 的上层函数调用。
 */
static esp_err_t read_reg_locked(uint8_t addr, uint8_t *buf, size_t len)
{
    if (buf == NULL || len == 0 || len > 4) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t tx[5] = { 0 };
    uint8_t rx[5] = { 0 };
    tx[0] = addr & 0x7F;

    esp_err_t err = spi_bus_transfer(tx, rx, len + 1);
    if (err == ESP_OK) {
        memcpy(buf, &rx[1], len);
    }
    return err;
}

/**
 * @brief 写一个 HLW8112 寄存器(内部函数,调用者必须已持有 s_lock)。
 *
 * 流程:
 *   1) 发送写使能命令 0xEA 0xE5;
 *   2) 发送 1 字节命令(bit7=1,bit6:0=寄存器地址);
 *   3) 发送 len 字节数据(大端,高字节在前)。
 *
 * @param[in] addr 7 位寄存器地址(0x00~0x7F)。
 * @param[in] buf  待写数据,buf[0] 必须是高字节。
 * @param[in] len  要写入的字节数,允许 1~4。
 * @return ESP_OK 成功;
 *         ESP_ERR_INVALID_ARG buf 为空或 len 越界;
 *         其余为写使能或 SPI 传输错误码。
 * @note SPI 本身没有写应答,调用者需要回读寄存器确认写入是否生效。
 * @warning 本函数不做互斥,必须由持有 s_lock 的上层函数调用。
 */
static esp_err_t write_reg_locked(uint8_t addr, const uint8_t *buf, size_t len)
{
    if (buf == NULL || len == 0 || len > 4) {
        return ESP_ERR_INVALID_ARG;
    }

    // 开启写入使能
    esp_err_t err = special_cmd(HLW8112_CMD_PREFIX, HLW8112_CMD_WRITE_ENABLE);
    if (err != ESP_OK) {
        return err;
    }

    uint8_t tx[5] = { 0 };
    tx[0] = 0x80 | (addr & 0x7F);
    memcpy(&tx[1], buf, len);
    return spi_bus_transfer(tx, NULL, len + 1);
}

/**
 * @brief 读取一个 16 位无符号寄存器(内部函数,调用者已持有 s_lock)。
 *
 * @param[in]  addr 寄存器地址。
 * @param[out] out  输出 16 位值;函数成功时写入,失败时不修改。
 * @return ESP_OK 成功;其余为 read_reg_locked() 的错误码。
 * @note 寄存器数据为大端:高字节先读出。
 * @warning 调用者必须已持有 s_lock。
 */
static esp_err_t read_u16_locked(uint8_t addr, uint16_t *out)
{
    uint8_t b[2];
    esp_err_t err = read_reg_locked(addr, b, sizeof(b));
    if (err == ESP_OK) {
        *out = ((uint16_t)b[0] << 8) | b[1];
    }
    return err;
}

/**
 * @brief 读取一个 24 位无符号寄存器(内部函数,调用者已持有 s_lock)。
 *
 * 用于 RmsIA / RmsIB / RmsU / EMUStatus 等 3 字节寄存器。
 *
 * @param[in]  addr 寄存器地址。
 * @param[out] out  输出 24 位值(存放在 uint32_t 的低 24 位)。
 * @return ESP_OK 成功;其余为 read_reg_locked() 的错误码。
 * @warning 调用者必须已持有 s_lock。
 */
static esp_err_t read_u24_locked(uint8_t addr, uint32_t *out)
{
    uint8_t b[3];
    esp_err_t err = read_reg_locked(addr, b, sizeof(b));
    if (err == ESP_OK) {
        *out = ((uint32_t)b[0] << 16) | ((uint32_t)b[1] << 8) | b[2];
    }
    return err;
}

/**
 * @brief 读取一个 32 位有符号寄存器(内部函数,调用者已持有 s_lock)。
 *
 * 用于 PowerPA / PowerPB。芯片返回 4 字节大端数据,
 * 这里按二进制补码转换成 int32_t,反向功率为负值。
 *
 * @param[in]  addr 寄存器地址。
 * @param[out] out  输出 32 位有符号值。
 * @return ESP_OK 成功;其余为 read_reg_locked() 的错误码。
 * @warning 调用者必须已持有 s_lock。
 */
static esp_err_t read_s32_locked(uint8_t addr, int32_t *out)
{
    uint8_t b[4];
    esp_err_t err = read_reg_locked(addr, b, sizeof(b));
    if (err == ESP_OK) {
        uint32_t raw = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
                       ((uint32_t)b[2] << 8) | b[3];
        *out = (int32_t)raw;
    }
    return err;
}

/**
 * @brief 写入一个 16 位无符号寄存器(内部函数,调用者已持有 s_lock)。
 *
 * 把 value 拆成大端两字节后调用 write_reg_locked(),
 * 后者会自动先发送写使能命令。
 *
 * @param[in] addr  寄存器地址。
 * @param[in] value 要写入的 16 位值。
 * @return ESP_OK 成功;其余为 write_reg_locked() 的错误码。
 * @warning 调用者必须已持有 s_lock。
 */
static esp_err_t write_u16_locked(uint8_t addr, uint16_t value)
{
    uint8_t b[2] = { (uint8_t)(value >> 8), (uint8_t)(value & 0xFF) };
    return write_reg_locked(addr, b, sizeof(b));
}

/* ---------------- 原始值 → 工程值 ---------------- */

/**
 * @brief 把有功功率原始寄存器值换算成瓦特(内部纯计算函数)。
 *
 * 手册 9.3 公式:
 *   P = PowerPA × PowerPAC / (K1 × K2 × 2^31) × PGA 修正 × 标定系数
 * 其中:
 *   - K1/K2 由板上 CT、burden、PT 分压电阻决定;
 *   - PGA 修正用于把“手册免校表条件电流 PGA=16”换算到本板 PGA=8;
 *   - 标定系数用于接标准表后的最终修正。
 *
 * @param[in] ch  A/B 通道;决定使用 PowerPAC 还是 PowerPBC、K1 和标定常数。
 * @param[in] raw PowerPA/PowerPB 读出的 32 位有符号原始值。
 * @return 有功功率,单位 W;反向功率为负值。
 * @note 必须在 hlw8112_init() 成功、转换系数已读入之后调用。
 * @note 本函数无锁,不访问 SPI,只读静态系数。
 */
static float power_raw_to_w(hlw8112_channel_t ch, int32_t raw)
{
    float k1 = (ch == HLW8112_CHANNEL_A) ? HLW8112_K1_A : HLW8112_K1_B;
    uint16_t coeff = (ch == HLW8112_CHANNEL_A) ? s_power_pac : s_power_pbc;
    float gain = (ch == HLW8112_CHANNEL_A) ? HLW8112_POWER_GAIN_A : HLW8112_POWER_GAIN_B;
    float cal = (ch == HLW8112_CHANNEL_A) ? HLW8112_POWER_CAL_A : HLW8112_POWER_CAL_B;

    /* 手册 9.3:有功功率 = PowerPA × PowerPAC / (K1 × K2 × 2^31) */
    return (float)raw * (float)coeff /
           (k1 * HLW8112_K2 * HLW8112_POW2_31) * gain * cal;
}

/**
 * @brief 把电流有效值原始寄存器换算成安培(内部纯计算函数)。
 *
 * 手册 9.1 公式:
 *   电流(mA) = RmsIA/B × RmsIAC/B / (K1 × 2^23) × PGA 修正 × 标定系数
 * 最后除以 1000 换算成 A。
 *
 * @param[in] ch  A/B 通道;决定使用 RmsIA 还是 RmsIB、K1 和标定常数。
 * @param[in] raw RmsIA/RmsIB 读出的 24 位无符号原始值。
 * @return 电流有效值,单位 A。
 * @note 必须在 hlw8112_init() 成功、转换系数已读入之后调用。
 * @note 本函数无锁,不访问 SPI,只读静态系数。
 */
static float current_raw_to_a(hlw8112_channel_t ch, uint32_t raw)
{
    float k1 = (ch == HLW8112_CHANNEL_A) ? HLW8112_K1_A : HLW8112_K1_B;
    uint16_t coeff = (ch == HLW8112_CHANNEL_A) ? s_rms_iac : s_rms_ibc;
    float gain = (ch == HLW8112_CHANNEL_A) ? HLW8112_CURRENT_GAIN_A : HLW8112_CURRENT_GAIN_B;
    float cal = (ch == HLW8112_CHANNEL_A) ? HLW8112_CURRENT_CAL_A : HLW8112_CURRENT_CAL_B;

    /* 手册 9.1:结果单位 mA,再除以 1000 换算成 A */
    return (float)raw * (float)coeff /
           (k1 * HLW8112_POW2_23) * gain * cal / 1000.0f;
}

/**
 * @brief 把电压有效值原始寄存器换算成伏特(内部纯计算函数)。
 *
 * 手册 9.2 公式:
 *   电压(10mV) = RmsU × RmsUC / (K2 × 2^22) × PGA 修正 × 标定系数
 * 最后除以 100 换算成 V。
 *
 * @param[in] raw RmsU 读出的 24 位无符号原始值。
 * @return 电压有效值,单位 V。
 * @note 必须在 hlw8112_init() 成功、转换系数已读入之后调用。
 * @note 本函数无锁,不访问 SPI,只读静态系数。
 */
static float voltage_raw_to_v(uint32_t raw)
{
    /* 手册 9.2:结果单位 10mV,再除以 100 换算成 V */
    return (float)raw * (float)s_rms_uc /
           (HLW8112_K2 * HLW8112_POW2_22) *
           HLW8112_VOLTAGE_GAIN * HLW8112_VOLTAGE_CAL / 100.0f;
}

/* ---------------- 初始化与配置 ---------------- */

/**
 * @brief 软件复位 HLW8112。
 *
 * 发送特殊命令 0xEA 0x96,成功后再等待 100ms 让芯片启动。
 * 复位会清掉 SYSCON、PGA、通道选择等全部配置,因此复位后
 * s_initialized 会被清零,必须重新调用 hlw8112_init()。
 *
 * @return ESP_OK 复位命令发送成功;
 *         ESP_ERR_INVALID_STATE 驱动尚未初始化(锁未创建);
 *         其余为 spi_bus_transfer() 的错误码。
 * @note 本函数线程安全,内部使用 s_lock。
 * @note 复位后调用 hlw8112_read_*() 会返回 ESP_ERR_INVALID_STATE。
 */
esp_err_t hlw8112_reset(void)
{
    if (s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = special_cmd(HLW8112_CMD_PREFIX, HLW8112_CMD_RESET);
    xSemaphoreGive(s_lock);

    if (err == ESP_OK) {
        /* 复位后配置全部丢失,需要重新 hlw8112_init() */
        s_initialized = false;
        s_enabled_mask = 0;
        vTaskDelay(pdMS_TO_TICKS(100));
        ESP_LOGI(TAG, "software reset done");
    }
    return err;
}

/**
 * @brief 手动发送一次写使能命令 0xEA 0xE5。
 *
 * 通常不需要单独调用:hlw8112_write_reg()/hlw8112_set_*() 内部
 * 会在每次写寄存器前自动发送写使能。本接口留给需要自行拼多帧
 * 写序列的调试/校准场景。
 *
 * @return ESP_OK 命令发送成功;
 *         ESP_ERR_INVALID_STATE 驱动尚未初始化(锁未创建);
 *         其余为 spi_bus_transfer() 的错误码。
 * @note 本函数线程安全,内部使用 s_lock。
 */
esp_err_t hlw8112_write_enable(void)
{
    if (s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = special_cmd(HLW8112_CMD_PREFIX, HLW8112_CMD_WRITE_ENABLE);
    xSemaphoreGive(s_lock);
    return err;
}

/**
 * @brief 初始化 HLW8112:复位、写 SYSCON、选通道、读转换系数并自检。
 *
 * 初始化流程:
 *   1) 等待 100ms,让芯片上电稳定;
 *   2) 发送软复位 0xEA 0x96,再等待 100ms;
 *   3) 写 SYSCON:ADC1(A)/ADC2(B)/ADC3(U) 全开,
 *      电流 PGA A/B=8,电压 PGA=1,即 SYSCON=0x0EC3;
 *   4) 回读 SYSCON 并逐位比较,确认 SPI 写通路正常;
 *   5) 选择通道 A(PF/相位/视在功率的“当前通道”);
 *   6) 等待 100ms 后读 RmsIAC/RmsIBC/RmsUC/PowerPAC/PowerPBC 系数;
 *   7) 系数全部为 0x0000/0xFFFF 时判定芯片不在线,返回错误;
 *   8) 保存系数,置 s_initialized,打印 EMUStatus/SysStatus 方便上板调试。
 *
 * @return ESP_OK 初始化成功;
 *         ESP_ERR_NO_MEM 互斥锁创建失败;
 *         ESP_ERR_INVALID_RESPONSE SYSCON 回读不一致或系数全部无效;
 *         其余为 SPI 传输错误码。
 * @note 必须在 spi_bus_init() 成功后调用。
 * @note 本函数可重复调用;已初始化时直接返回 ESP_OK。
 * @note 初始化失败不会破坏配网/MQTT:调用方可以只记录 warning,
 *       power_monitor 会持续报读失败。
 * @note 本板 IBP/IBN 悬空,B 通道虽然打开,但读数会是 0/噪声。
 */
esp_err_t hlw8112_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }

    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    ESP_LOGI(TAG, "init: A+B channels, PGA A/B=%d, PGA U=%d",
             HLW8112_CURRENT_PGA_A, HLW8112_VOLTAGE_PGA);

    /* 1) 等待芯片上电稳定(首次上电或复位后都适用) */
    vTaskDelay(pdMS_TO_TICKS(100));

    /* 2) 软件复位 */
    esp_err_t err = special_cmd(HLW8112_CMD_PREFIX, HLW8112_CMD_RESET);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "reset command failed: %s", esp_err_to_name(err));
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(100));

    /* 3) SYSCON:ADC1(A)/ADC2(B)/ADC3(U) 全开,PGA A=B=8,U=1 */
    uint16_t syscon = HLW8112_SYSCON_ADC3ON |
                      HLW8112_SYSCON_ADC2ON |
                      HLW8112_SYSCON_ADC1ON |
                      ((uint16_t)pga_to_code(HLW8112_CURRENT_PGA_B) << HLW8112_SYSCON_PGAIB_SHIFT) |
                      ((uint16_t)pga_to_code(HLW8112_VOLTAGE_PGA) << HLW8112_SYSCON_PGAU_SHIFT) |
                      ((uint16_t)pga_to_code(HLW8112_CURRENT_PGA_A) << HLW8112_SYSCON_PGAIA_SHIFT);

    err = write_u16_locked(HLW8112_REG_SYSCON, syscon); // 写入 SYSCON 寄存器
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SYSCON write failed: %s", esp_err_to_name(err));
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(10));

    /* 回读验证,确认 SPI 写通路和芯片都在 */
    uint16_t syscon_readback = 0;
    err = read_u16_locked(HLW8112_REG_SYSCON, &syscon_readback);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SYSCON readback failed: %s", esp_err_to_name(err));
        return err;
    }
    if (syscon_readback != syscon) {
        ESP_LOGE(TAG, "SYSCON mismatch: wrote 0x%04X, read 0x%04X",
                 (unsigned)syscon, (unsigned)syscon_readback);
        return ESP_ERR_INVALID_RESPONSE;
    }

    /* 4) 默认通道 A(PF/相位/视在功率用;功率寄存器不受影响) */
    err = special_cmd(HLW8112_CMD_PREFIX, HLW8112_CMD_CHANNEL_A);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "channel A select failed: %s", esp_err_to_name(err));
        return err;
    }

    /* 5) 等芯片完成内部系数计算,再读只读转换系数 */
    vTaskDelay(pdMS_TO_TICKS(100));

    uint16_t rms_iac = 0, rms_ibc = 0, rms_uc = 0, power_pac = 0, power_pbc = 0;
    err = read_u16_locked(HLW8112_REG_RMS_IAC, &rms_iac);
    if (err == ESP_OK) {
        err = read_u16_locked(HLW8112_REG_RMS_IBC, &rms_ibc);
    }
    if (err == ESP_OK) {
        err = read_u16_locked(HLW8112_REG_RMS_UC, &rms_uc);
    }
    if (err == ESP_OK) {
        err = read_u16_locked(HLW8112_REG_POWER_PAC, &power_pac);
    }
    if (err == ESP_OK) {
        err = read_u16_locked(HLW8112_REG_POWER_PBC, &power_pbc);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "coefficient read failed: %s", esp_err_to_name(err));
        return err;
    }

    /* 芯片不在线时通常读到全 0x00 或全 0xFF;系数全部无效才判失败,
     * 避免把某个合法的 0xFFFF 系数误判成通信错误。 */
    if ((rms_iac == 0x0000 || rms_iac == 0xFFFF) &&
        (rms_ibc == 0x0000 || rms_ibc == 0xFFFF) &&
        (rms_uc == 0x0000 || rms_uc == 0xFFFF) &&
        (power_pac == 0x0000 || power_pac == 0xFFFF) &&
        (power_pbc == 0x0000 || power_pbc == 0xFFFF)) {
        ESP_LOGE(TAG, "all coefficients invalid (0x0000/0xFFFF), check SPI wiring");
        return ESP_ERR_INVALID_RESPONSE;
    }

    s_rms_iac = rms_iac;
    s_rms_ibc = rms_ibc;
    s_rms_uc = rms_uc;
    s_power_pac = power_pac;
    s_power_pbc = power_pbc;
    s_enabled_mask = HLW8112_CHANNEL_MASK_ALL;
    s_initialized = true;

    /* 状态日志:上板调试时先看这里 */
    uint32_t emu_status = 0;
    uint8_t sys_status = 0;
    (void)read_u24_locked(HLW8112_REG_EMU_STATUS, &emu_status);
    (void)read_reg_locked(HLW8112_REG_SYS_STATUS, &sys_status, 1);

    ESP_LOGI(TAG, "ready: SYSCON=0x%04X, RmsIAC=0x%04X, RmsIBC=0x%04X, "
             "RmsUC=0x%04X, PowerPAC=0x%04X, PowerPBC=0x%04X, "
             "EMUStatus=0x%06X, SysStatus=0x%02X",
             (unsigned)syscon_readback, (unsigned)rms_iac, (unsigned)rms_ibc,
             (unsigned)rms_uc, (unsigned)power_pac, (unsigned)power_pbc,
             (unsigned)emu_status, (unsigned)sys_status);
    return ESP_OK;
}

/**
 * @brief 打开或关闭指定电流通道的 ADC。
 *
 * - 通道 A:操作 SYSCON.ADC1ON(bit9);
 * - 通道 B:操作 SYSCON.ADC2ON(bit10)。
 *
 * 操作流程:读 SYSCON -> 改对应位 -> 写 SYSCON -> 回读校验。
 * 只修改 ADC 使能位,不会覆盖 PGAIA/PGAIB/PGAU 等其他配置。
 *
 * @param[in] ch     要操作的通道,只接受 HLW8112_CHANNEL_A/B。
 * @param[in] enable true=打开 ADC,false=关闭 ADC。
 * @return ESP_OK 成功;
 *         ESP_ERR_INVALID_STATE 驱动未初始化或读 SYSCON 失败;
 *         ESP_ERR_INVALID_ARG 通道号非法;
 *         ESP_ERR_INVALID_RESPONSE 回读值与写入值不一致;
 *         其余为 SPI 传输错误码。
 * @note 关闭 B 后,hlw8112_read_power_w(B)/read_raw(B) 会返回
 *       ESP_ERR_INVALID_STATE;A 通道关闭同理。
 * @note 本函数线程安全,内部使用 s_lock。
 */
esp_err_t hlw8112_enable_channel(hlw8112_channel_t ch, bool enable)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (ch != HLW8112_CHANNEL_A && ch != HLW8112_CHANNEL_B) {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);

    uint16_t syscon = 0;
    esp_err_t err = read_u16_locked(HLW8112_REG_SYSCON, &syscon);
    if (err != ESP_OK) {
        xSemaphoreGive(s_lock);
        return err;
    }

    uint16_t bit = (ch == HLW8112_CHANNEL_A) ? HLW8112_SYSCON_ADC1ON
                                             : HLW8112_SYSCON_ADC2ON;
    if (enable) {
        syscon |= bit;
    } else {
        syscon &= ~bit;
    }

    err = write_u16_locked(HLW8112_REG_SYSCON, syscon);
    if (err == ESP_OK) {
        uint16_t readback = 0;
        err = read_u16_locked(HLW8112_REG_SYSCON, &readback);
        if (err == ESP_OK && readback != syscon) {
            ESP_LOGE(TAG, "SYSCON verify failed: wrote 0x%04X, read 0x%04X",
                     (unsigned)syscon, (unsigned)readback);
            err = ESP_ERR_INVALID_RESPONSE;
        }
    }
    xSemaphoreGive(s_lock);

    if (err == ESP_OK) {
        uint8_t mask = (ch == HLW8112_CHANNEL_A) ? HLW8112_CHANNEL_MASK_A
                                                 : HLW8112_CHANNEL_MASK_B;
        if (enable) {
            s_enabled_mask |= mask;
        } else {
            s_enabled_mask &= ~mask;
        }
        ESP_LOGI(TAG, "channel %c %s", (ch == HLW8112_CHANNEL_A) ? 'A' : 'B',
                 enable ? "enabled" : "disabled");
    }
    return err;
}

/**
 * @brief 获取当前已使能的电流通道位掩码。
 *
 * 返回值可直接与 HLW8112_CHANNEL_MASK_A/B 做按位与判断。
 *
 * @param[out] mask 输出掩码:
 *                   bit0=1 表示 A 通道已使能;
 *                   bit1=1 表示 B 通道已使能。
 * @return ESP_OK 成功;
 *         ESP_ERR_INVALID_ARG mask 为空;
 *         ESP_ERR_INVALID_STATE 驱动尚未初始化(锁未创建)。
 * @note 只读 s_enabled_mask,不加锁;单字节读取在 32 位 MCU 上是原子的。
 */
esp_err_t hlw8112_get_enabled_channels(uint8_t *mask)
{
    if (mask == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    *mask = s_enabled_mask;
    return ESP_OK;
}

/**
 * @brief 选择“当前通道”(影响 PF/相位/视在功率)。
 *
 * 发送 0xEA 0x5A(通道 A)或 0xEA 0xA5(通道 B)。
 * 注意:PowerPA/PowerPB 是独立寄存器,读取有功功率不需要
 * 调用本函数;本函数只影响依赖“当前通道”的寄存器,
 * 例如 PowerFactor、Angle、PowerS。
 *
 * @param[in] ch 目标通道,只接受 HLW8112_CHANNEL_A/B。
 * @return ESP_OK 命令发送成功;
 *         ESP_ERR_INVALID_STATE 驱动未初始化,或目标通道未使能;
 *         ESP_ERR_INVALID_ARG 通道号非法;
 *         其余为 SPI 传输错误码。
 * @note 本函数线程安全,内部使用 s_lock。
 */
esp_err_t hlw8112_select_channel(hlw8112_channel_t ch)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (ch != HLW8112_CHANNEL_A && ch != HLW8112_CHANNEL_B) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t mask = (ch == HLW8112_CHANNEL_A) ? HLW8112_CHANNEL_MASK_A
                                             : HLW8112_CHANNEL_MASK_B;
    if (!(s_enabled_mask & mask)) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = special_cmd(HLW8112_CMD_PREFIX,
                                (ch == HLW8112_CHANNEL_A) ? HLW8112_CMD_CHANNEL_A
                                                          : HLW8112_CMD_CHANNEL_B);
    xSemaphoreGive(s_lock);
    return err;
}

/**
 * @brief 设置 A 或 B 电流通道的 PGA 放大倍数。
 *
 * 操作流程:读 SYSCON -> 改 PGAIA[2:0] 或 PGAIB[2:0] ->
 * 写 SYSCON -> 回读校验。只改目标通道的 PGA 位,不影响其他配置。
 *
 * @param[in] ch  目标通道,只接受 HLW8112_CHANNEL_A/B。
 * @param[in] pga PGA 倍数,只接受 1、2、4、8、16。
 * @return ESP_OK 成功;
 *         ESP_ERR_INVALID_STATE 驱动未初始化;
 *         ESP_ERR_INVALID_ARG 通道号或 PGA 非法;
 *         ESP_ERR_INVALID_RESPONSE 回读值与写入值不一致;
 *         其余为 SPI 传输错误码。
 * @note 运行时改 PGA 后芯片转换系数可能变化;量产建议在 init 前
 *       确定 PGA,或修改后重新调用 hlw8112_init() 刷新系数。
 * @note 本函数线程安全,内部使用 s_lock。
 */
esp_err_t hlw8112_set_current_pga(hlw8112_channel_t ch, uint8_t pga)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (ch != HLW8112_CHANNEL_A && ch != HLW8112_CHANNEL_B) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t code = pga_to_code(pga);
    if (code == 0xFF) {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);

    uint16_t syscon = 0;
    esp_err_t err = read_u16_locked(HLW8112_REG_SYSCON, &syscon);
    if (err == ESP_OK) {
        uint8_t shift = (ch == HLW8112_CHANNEL_A) ? HLW8112_SYSCON_PGAIA_SHIFT
                                                  : HLW8112_SYSCON_PGAIB_SHIFT;
        syscon &= ~(HLW8112_SYSCON_PGA_MASK << shift);
        syscon |= ((uint16_t)code << shift);
        err = write_u16_locked(HLW8112_REG_SYSCON, syscon);
    }
    if (err == ESP_OK) {
        uint16_t readback = 0;
        err = read_u16_locked(HLW8112_REG_SYSCON, &readback);
        if (err == ESP_OK && readback != syscon) {
            ESP_LOGE(TAG, "PGA verify failed: wrote 0x%04X, read 0x%04X",
                     (unsigned)syscon, (unsigned)readback);
            err = ESP_ERR_INVALID_RESPONSE;
        }
    }
    xSemaphoreGive(s_lock);
    return err;
}

/**
 * @brief 设置电压通道 PGA 放大倍数。
 *
 * 操作流程:读 SYSCON -> 改 PGAU[2:0] -> 写 SYSCON -> 回读校验。
 *
 * @param[in] pga PGA 倍数,只接受 1、2、4、8、16。
 * @return ESP_OK 成功;
 *         ESP_ERR_INVALID_STATE 驱动未初始化;
 *         ESP_ERR_INVALID_ARG PGA 非法;
 *         ESP_ERR_INVALID_RESPONSE 回读值与写入值不一致;
 *         其余为 SPI 传输错误码。
 * @note 修改电压 PGA 后,建议重新 hlw8112_init() 以刷新转换系数。
 * @note 本函数线程安全,内部使用 s_lock。
 */
esp_err_t hlw8112_set_voltage_pga(uint8_t pga)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t code = pga_to_code(pga);
    if (code == 0xFF) {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);

    uint16_t syscon = 0;
    esp_err_t err = read_u16_locked(HLW8112_REG_SYSCON, &syscon);
    if (err == ESP_OK) {
        syscon &= ~(HLW8112_SYSCON_PGA_MASK << HLW8112_SYSCON_PGAU_SHIFT);
        syscon |= ((uint16_t)code << HLW8112_SYSCON_PGAU_SHIFT);
        err = write_u16_locked(HLW8112_REG_SYSCON, syscon);
    }
    if (err == ESP_OK) {
        uint16_t readback = 0;
        err = read_u16_locked(HLW8112_REG_SYSCON, &readback);
        if (err == ESP_OK && readback != syscon) {
            ESP_LOGE(TAG, "voltage PGA verify failed: wrote 0x%04X, read 0x%04X",
                     (unsigned)syscon, (unsigned)readback);
            err = ESP_ERR_INVALID_RESPONSE;
        }
    }
    xSemaphoreGive(s_lock);
    return err;
}

/* ---------------- 测量读取 ---------------- */

/**
 * @brief 读取 HLW8112 寄存器的原始字节(线程安全版本)。
 *
 * 供调试、校准和读取手册中未封装的其他寄存器使用。
 * 数据为大端:buf[0] 是高字节。
 *
 * @param[in]  addr 7 位寄存器地址(0x00~0x7F)。
 * @param[out] buf  输出缓冲区。
 * @param[in]  len  要读取的字节数,允许 1~4。
 * @return ESP_OK 成功;
 *         ESP_ERR_INVALID_STATE 驱动尚未初始化(锁未创建);
 *         ESP_ERR_INVALID_ARG buf 为空或 len 越界;
 *         其余为 SPI 传输错误码。
 * @note 本函数会获取 s_lock,与读写序列互斥。
 */
esp_err_t hlw8112_read_reg(uint8_t addr, uint8_t *buf, size_t len)
{
    if (s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (buf == NULL || len == 0 || len > 4) {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = read_reg_locked(addr, buf, len);
    xSemaphoreGive(s_lock);
    return err;
}

/**
 * @brief 写入 HLW8112 寄存器的原始字节(线程安全版本)。
 *
 * 内部会先发送写使能 0xEA 0xE5,再发写命令和数据。
 * 数据为大端:buf[0] 必须是高字节。
 *
 * @param[in] addr 7 位寄存器地址(0x00~0x7F)。
 * @param[in] buf  待写数据。
 * @param[in] len  要写入的字节数,允许 1~4。
 * @return ESP_OK 成功;
 *         ESP_ERR_INVALID_STATE 驱动尚未初始化(锁未创建);
 *         ESP_ERR_INVALID_ARG buf 为空或 len 越界;
 *         其余为写使能或 SPI 传输错误码。
 * @note SPI 没有写应答;需要确认写入结果时请接着调用 read_reg() 回读。
 * @note 本函数会获取 s_lock,与读写序列互斥。
 */
esp_err_t hlw8112_write_reg(uint8_t addr, const uint8_t *buf, size_t len)
{
    if (s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (buf == NULL || len == 0 || len > 4) {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = write_reg_locked(addr, buf, len);
    xSemaphoreGive(s_lock);
    return err;
}

/**
 * @brief 读取指定通道的有功功率,单位 W。
 *
 * A 通道读 PowerPA(0x2C),B 通道读 PowerPB(0x2D),
 * 再按手册 9.3 换算成工程值。B 通道必须先使能。
 *
 * @param[in]  ch      目标通道,只接受 HLW8112_CHANNEL_A/B。
 * @param[out] power_w 输出有功功率,单位 W;反向功率为负值。
 * @return ESP_OK 成功;
 *         ESP_ERR_INVALID_ARG power_w 为空或通道号非法;
 *         ESP_ERR_INVALID_STATE 驱动未初始化,或该通道未使能;
 *         其余为 SPI 传输错误码。
 * @note 本函数线程安全,内部使用 s_lock。
 * @note 本版硬件 B 通道 IBP/IBN 悬空,读到的 B 功率是 0/噪声。
 */
esp_err_t hlw8112_read_power_w(hlw8112_channel_t ch, float *power_w)
{
    if (power_w == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (ch != HLW8112_CHANNEL_A && ch != HLW8112_CHANNEL_B) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t mask = (ch == HLW8112_CHANNEL_A) ? HLW8112_CHANNEL_MASK_A
                                             : HLW8112_CHANNEL_MASK_B;
    if (!(s_enabled_mask & mask)) {
        return ESP_ERR_INVALID_STATE;
    }

    int32_t raw = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = read_s32_locked((ch == HLW8112_CHANNEL_A) ? HLW8112_REG_POWER_PA
                                                              : HLW8112_REG_POWER_PB,
                                    &raw);
    xSemaphoreGive(s_lock);
    if (err != ESP_OK) {
        return err;
    }

    *power_w = power_raw_to_w(ch, raw);
    return ESP_OK;
}

/**
 * @brief 一次读取 A/B 两路有功功率,单位 W。
 *
 * 先读 PowerPA,再读 PowerPB。两路功率寄存器是独立的,
 * 不需要切换通道;两次读在同一个 s_lock 内完成,尽量保证快照一致。
 *
 * @param[out] power_w_a A 通道有功功率输出,单位 W。
 * @param[out] power_w_b B 通道有功功率输出,单位 W。
 * @return ESP_OK 成功;
 *         ESP_ERR_INVALID_ARG 任一输出指针为空;
 *         ESP_ERR_INVALID_STATE 驱动未初始化,或 A/B 未全部使能;
 *         其余为 SPI 传输错误码。
 * @note 本函数线程安全,内部使用 s_lock。
 * @note 本版硬件 B 通道 IBP/IBN 悬空,B 输出是 0/噪声。
 */
esp_err_t hlw8112_read_both_power_w(float *power_w_a, float *power_w_b)
{
    if (power_w_a == NULL || power_w_b == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_initialized ||
        (s_enabled_mask & HLW8112_CHANNEL_MASK_ALL) != HLW8112_CHANNEL_MASK_ALL) {
        return ESP_ERR_INVALID_STATE;
    }

    int32_t raw_a = 0, raw_b = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = read_s32_locked(HLW8112_REG_POWER_PA, &raw_a);
    if (err == ESP_OK) {
        err = read_s32_locked(HLW8112_REG_POWER_PB, &raw_b);
    }
    xSemaphoreGive(s_lock);
    if (err != ESP_OK) {
        return err;
    }

    *power_w_a = power_raw_to_w(HLW8112_CHANNEL_A, raw_a);
    *power_w_b = power_raw_to_w(HLW8112_CHANNEL_B, raw_b);
    return ESP_OK;
}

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
 * @note 本函数线程安全,内部使用 s_lock。
 */
esp_err_t hlw8112_read_voltage_v(float *voltage_v)
{
    if (voltage_v == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    uint32_t raw = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = read_u24_locked(HLW8112_REG_RMS_U, &raw);
    xSemaphoreGive(s_lock);
    if (err != ESP_OK) {
        return err;
    }

    *voltage_v = voltage_raw_to_v(raw);
    return ESP_OK;
}

/**
 * @brief 读取指定通道的电流有效值,单位 A。
 *
 * A 通道读 RmsIA(0x24),B 通道读 RmsIB(0x25),
 * 再按手册 9.1 换算。B 通道必须先使能。
 *
 * @param[in]  ch        目标通道,只接受 HLW8112_CHANNEL_A/B。
 * @param[out] current_a 输出电流有效值,单位 A。
 * @return ESP_OK 成功;
 *         ESP_ERR_INVALID_ARG current_a 为空或通道号非法;
 *         ESP_ERR_INVALID_STATE 驱动未初始化,或该通道未使能;
 *         其余为 SPI 传输错误码。
 * @note 本函数线程安全,内部使用 s_lock。
 * @note 本版硬件 B 通道 IBP/IBN 悬空,B 输出是 0/噪声。
 */
esp_err_t hlw8112_read_current_a(hlw8112_channel_t ch, float *current_a)
{
    if (current_a == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (ch != HLW8112_CHANNEL_A && ch != HLW8112_CHANNEL_B) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t mask = (ch == HLW8112_CHANNEL_A) ? HLW8112_CHANNEL_MASK_A
                                             : HLW8112_CHANNEL_MASK_B;
    if (!(s_enabled_mask & mask)) {
        return ESP_ERR_INVALID_STATE;
    }

    uint32_t raw = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = read_u24_locked((ch == HLW8112_CHANNEL_A) ? HLW8112_REG_RMS_IA
                                                              : HLW8112_REG_RMS_IB,
                                    &raw);
    xSemaphoreGive(s_lock);
    if (err != ESP_OK) {
        return err;
    }

    *current_a = current_raw_to_a(ch, raw);
    return ESP_OK;
}

/**
 * @brief 读取指定通道的原始寄存器快照(调试/校准用)。
 *
 * 一次读取:
 *   - PowerPA/PowerPB(4 字节有符号);
 *   - RmsIA/RmsIB(3 字节无符号);
 *   - RmsU(3 字节无符号);
 *   - EMUStatus(3 字节)。
 *
 * 返回的都是芯片原始值,不做工程单位换算。
 *
 * @param[in]  ch  目标通道,只接受 HLW8112_CHANNEL_A/B。
 * @param[out] out 原始值结构体,字段含义见 hlw8112_raw_t。
 * @return ESP_OK 成功;
 *         ESP_ERR_INVALID_ARG out 为空或通道号非法;
 *         ESP_ERR_INVALID_STATE 驱动未初始化,或该通道未使能;
 *         其余为 SPI 传输错误码。
 * @note 本函数线程安全,内部使用 s_lock。
 * @note 四个寄存器不是硬件同步采样的,只是连续读取的快照。
 */
esp_err_t hlw8112_read_raw(hlw8112_channel_t ch, hlw8112_raw_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (ch != HLW8112_CHANNEL_A && ch != HLW8112_CHANNEL_B) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t mask = (ch == HLW8112_CHANNEL_A) ? HLW8112_CHANNEL_MASK_A
                                             : HLW8112_CHANNEL_MASK_B;
    if (!(s_enabled_mask & mask)) {
        return ESP_ERR_INVALID_STATE;
    }

    int32_t power = 0;
    uint32_t current = 0, voltage = 0, status = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = read_s32_locked((ch == HLW8112_CHANNEL_A) ? HLW8112_REG_POWER_PA
                                                              : HLW8112_REG_POWER_PB,
                                    &power);
    if (err == ESP_OK) {
        err = read_u24_locked((ch == HLW8112_CHANNEL_A) ? HLW8112_REG_RMS_IA
                                                        : HLW8112_REG_RMS_IB,
                              &current);
    }
    if (err == ESP_OK) {
        err = read_u24_locked(HLW8112_REG_RMS_U, &voltage);
    }
    if (err == ESP_OK) {
        err = read_u24_locked(HLW8112_REG_EMU_STATUS, &status);
    }
    xSemaphoreGive(s_lock);
    if (err != ESP_OK) {
        return err;
    }

    out->active_power = power;
    out->rms_current = (int32_t)current;
    out->rms_voltage = (int32_t)voltage;
    out->status = status;
    return ESP_OK;
}