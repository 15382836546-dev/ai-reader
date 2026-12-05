
#ifndef _HYNITRON_CFG_H
#define _HYNITRON_CFG_H

/**delay ms */
#define mdelay(ms)                   hyn_delay_ms(ms)
#define msleep(ms)                   hyn_delay_ms(ms)   

/**function config */
#ifndef HYN_POWER_ON_UPDATA
#define HYN_POWER_ON_UPDATA (0)  //touch fw updata; e39p1_touch 用 build_flag -DHYN_POWER_ON_UPDATA=1 覆盖
#endif

#define MAX_POINTS_REPORT (5)  //max report point

// E39P1 touch pins
// [2026-12-03 撤回] r10 曾把触摸 I2C 切到 SDA2/SCL1(GPIO2/1), 随"全套 r10 适配导致屏幕
//   不动"一并回退: 恢复旧板(r9)引脚 SDA=GPIO47 / SCL=GPIO48。INT/RST 不变。
//   与 BoardConfig.h 的 E39P1_42 触摸条目 sda/scl 字段保持同步(那边供日志与量程归一化,
//   这里供驱动真实初始化)。
// [2026-12-04 按用户指令改] e39p1_42_touch 的 TP I2C 引脚改为 SDA=GPIO3 / SCL=GPIO2
//   (用户对照新板接线指定; 与此前从新板原理图读出的 I2C_SDA1=GPIO2/SCL1=GPIO1 不一致 ——
//   以用户指令为准先行实测, 若仍全 NAK 可一键互换 SDA/SCL 再试)。3.98"(e39p1_touch)
//   仍走旧板 GPIO47/48: 引脚宏仅 FREEINK_DEVICE_E39P1_42 分支生效(见下方 #if),
//   非触摸 env / 3.98" 行为不变。
//   ⚠️ 注意: GPIO3/2 与 HalShakeSensor(晃动翻页, Wire 总线 SDA=3/SCL=2)引脚重合 ——
//   本 env 验证触摸期间请在设置里保持"晃动翻页"关闭, 避免两个 I2C 主控抢同一对脚。
#if FREEINK_DEVICE_E39P1_42
#define TOUCH_I2C_SDA (GPIO_NUM_3)
#define TOUCH_I2C_SCL (GPIO_NUM_2)
#else
#define TOUCH_I2C_SDA (GPIO_NUM_47)
#define TOUCH_I2C_SCL (GPIO_NUM_48)
#endif
#define TOUCH_PIN_INT (GPIO_NUM_18)
#define TOUCH_PIN_RST (GPIO_NUM_21)

// [2026-12-04] TP I2C 从机地址(7-bit): e39p1_42_touch 按用户指令改为 0x2C —— 仅 4.2" 触摸
//   env(-DFREEINK_DEVICE_E39P1_42=1 编译期切换)生效; 3.98"(e39p1_touch)仍为 0x15, 行为不变。
//   boot 态地址 0x6A 保持不变(芯片 ROM bootloader 固定, 与正常模式地址相互独立)。
//   消费方: hyn_i2c.c(总线句柄 MAIN_ADDR/BOOT_ADDR)、hyn_cst7xx.c(MAIN_I2C_ADDR/BOOT_I2C_ADDR)、
//   hyn_core.c(watchdog/diag 探测) —— 全部改用本宏, 不再散落字面量。
#if FREEINK_DEVICE_E39P1_42
#define TOUCH_I2C_ADDR_MAIN (0x2C)
#else
#define TOUCH_I2C_ADDR_MAIN (0x15)
#endif
#define TOUCH_I2C_ADDR_BOOT (0x6A)

#define HYN_DRIVER_VERSION      "== Hynitron V2.10 20241111 =="
#endif



