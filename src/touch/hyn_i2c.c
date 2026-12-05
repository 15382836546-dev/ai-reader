/*
 * I2C 底层 — 新驱动 i2c_master.h (引脚见 hyn_cfg.h: 4.2"=GPIO3/2, 3.98"=GPIO47/48 VDD_SPI domain)
 *
 * 双设备句柄: main + boot, 不动态删除重建
 * [2026-12-04] main 地址改引 hyn_cfg.h 的 TOUCH_I2C_ADDR_MAIN(e39p1_42_touch=0x2C,
 *   3.98"=0x15); boot 地址 0x6A 不变。
 */
#include "hyn_core.h"
#include "driver/i2c_master.h"
#include "esp_timer.h"

// E39P1 触摸走 I2C 总线 1（ESP-IDF I2C_NUM_1），避开 Arduino Wire 已占用的
// 总线 0（MXC6655XA 加速度计在 SDA3/SCL2 = port0，main.cpp 用 Wire.begin 绑定）。
// ESP32-S3 有两个独立 I2C 外设（0/1），互不冲突。
#define I2C_MASTER_NUM              1
#define I2C_MASTER_FREQ_HZ          200000
#define I2C_MASTER_TIMEOUT_MS       1000  /* 匹配 demo */

#define MAIN_ADDR  TOUCH_I2C_ADDR_MAIN
#define BOOT_ADDR  TOUCH_I2C_ADDR_BOOT

static i2c_master_bus_handle_t s_bus = NULL;
static i2c_master_dev_handle_t  s_main = NULL;
static i2c_master_dev_handle_t  s_boot = NULL;
static i2c_master_dev_handle_t  s_dev  = NULL;

esp_err_t hyn_i2c_init(u8 pin_sda, u8 pin_scl)
{
    i2c_master_bus_config_t bus_cfg = {};
    bus_cfg.i2c_port          = I2C_MASTER_NUM;
    bus_cfg.sda_io_num        = pin_sda;
    bus_cfg.scl_io_num        = pin_scl;
    bus_cfg.clk_source        = I2C_CLK_SRC_DEFAULT;
    bus_cfg.glitch_ignore_cnt = 7;
    /* bus_cfg.trans_queue_depth = 1; */  /* 关闭异步模式, 避免长数据崩溃 */
    bus_cfg.flags.enable_internal_pullup = 1;

    esp_err_t ret = i2c_new_master_bus(&bus_cfg, &s_bus);
    if (ret != ESP_OK) return ret;

    i2c_device_config_t dev_cfg = {};
    dev_cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    dev_cfg.scl_speed_hz    = I2C_MASTER_FREQ_HZ;

    dev_cfg.device_address = MAIN_ADDR;
    ret = i2c_master_bus_add_device(s_bus, &dev_cfg, &s_main);
    if (ret != ESP_OK) return ret;

    dev_cfg.device_address = BOOT_ADDR;
    ret = i2c_master_bus_add_device(s_bus, &dev_cfg, &s_boot);
    if (ret != ESP_OK) return ret;

    s_dev = s_main;
    return ESP_OK;
}

// =====================================================================
//  hyn_i2c_probe —— I2C 地址存在性探测(诊断专用, 只读, 不改动芯片状态)
//  【作用】向目标 7 位地址发起一次地址级探测, 返回实测耗时并经出参告知是否 ACK。
//           时间特征是关键诊断量:
//             ACK  且耗时 ≈0-5ms   → 芯片在线且该地址应答(正常);
//             无应答且耗时 ≈0ms    → 地址 NAK(芯片在线但该地址无设备/不在该模式);
//             无应答且耗时 ≈timeout → 总线打不完(被钳死/时钟拉伸), 不是简单 NAK。
//           用于 init 失败后区分"总线死"vs"芯片不应答", 以及验证 RST 脉冲是否真到达芯片
//           (真复位应呈现"脉冲后短窗无应答→恢复应答"的时间线)。
//  【入参】addr7: 目标 7 位地址(任意值, 不再限于两个预建句柄); timeout_ms: 单次探测超时
//           (诊断建议 20ms); out_acked: 出参指针, 写入 1=ACK / 0=未应答(NAK 或超时) /
//           -1=总线未初始化, 可为 NULL。
//  【返回值】int: 实测耗时 ms(>=0); 总线未初始化时返回 -1(此时 *acked=-1)。
//  【注意】诊断路径专用: 对正常数据流零影响(数据流仍走 s_main/s_boot 句柄);
//           每次调用独立建事务, 无状态残留。
//  [2026-12-04 修复假扫描] 旧实现按 addr7 挑预建句柄(s_main/s_boot), 但句柄在 add_device
//    时已绑死固定设备地址 → 0x08..0x77 全地址扫描传任何 addr 实际都在重复探 MAIN_ADDR,
//    "扫描无命中"是假结果(正是本次要靠扫描回答"总线上到底有谁"才发现的坑)。
//    改用 IDF i2c_master_probe() 对任意 7 位地址做真探测, 扫描结果才可信。
// =====================================================================
int hyn_i2c_probe(u8 addr7, u32 timeout_ms, int *out_acked)
{
    if (out_acked) *out_acked = -1;
    if (!s_bus) return -1;

    uint8_t dummy;
    (void)dummy;
    // 作用: esp_timer_get_time() 取微秒时间戳, 测本次探测事务的真实耗时
    int64_t t0 = esp_timer_get_time();
    esp_err_t ret = i2c_master_probe(s_bus, addr7, (int)timeout_ms);
    int64_t elapsedMs = (esp_timer_get_time() - t0) / 1000;
    if (out_acked) *out_acked = (ret == ESP_OK) ? 1 : 0;
    return (int)elapsedMs;
}

void hyn_set_i2c_addr(struct hyn_ts_data *ts_data, u8 addr)
{
    ts_data->salve_addr = addr;
    s_dev = (addr == BOOT_ADDR) ? s_boot : s_main;
}

int hyn_write_data(struct hyn_ts_data *ts_data, u8 *buf, u8 reg_len, u16 len)
{
    (void)reg_len;
    return i2c_master_transmit(s_dev, buf, len, I2C_MASTER_TIMEOUT_MS) == ESP_OK ? 0 : -1;
}

int hyn_read_data(struct hyn_ts_data *ts_data, u8 *buf, u16 len)
{
    return i2c_master_receive(s_dev, buf, len, I2C_MASTER_TIMEOUT_MS) == ESP_OK ? 0 : -1;
}

int hyn_wr_reg(struct hyn_ts_data *ts_data, u32 reg_addr, u8 reg_len, u8 *rbuf, u16 rlen)
{
    u8 wbuf[4];
    reg_len &= 0x0F;
    memset(wbuf, 0, sizeof(wbuf));
    int i = reg_len;
    while (i) {
        i--;
        wbuf[i] = reg_addr & 0xFF;
        reg_addr >>= 8;
    }

    /* 写寄存器地址 */
    esp_err_t ret = i2c_master_transmit(s_dev, wbuf, reg_len, I2C_MASTER_TIMEOUT_MS);
    if (ret != ESP_OK) return -1;

    /* 读数据 (如有) — 独立事务, 与 demo 行为一致 */
    if (rlen > 0) {
        ret = i2c_master_receive(s_dev, rbuf, rlen, I2C_MASTER_TIMEOUT_MS);
        if (ret != ESP_OK) return -1;
    }
    return 0;
}
