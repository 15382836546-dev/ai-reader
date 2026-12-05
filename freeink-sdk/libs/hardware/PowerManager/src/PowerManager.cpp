#include "PowerManager.h"

#include <Arduino.h>
#include <BoardConfig.h>
#include <Logging.h>
#include <esp_sleep.h>
#include <soc/soc_caps.h>
#include <soc/usb_serial_jtag_reg.h>  // USB_SERIAL_JTAG_CONF0_REG / USB_SERIAL_JTAG_USB_PAD_ENABLE(关 USB PHY 偏置)

namespace freeink {
namespace {
int8_t powerPin() { return BoardConfig::ACTIVE.input.power; }
bool powerActiveHigh() { return BoardConfig::ACTIVE.input.powerActiveHigh; }
}  // namespace

void PowerManager::armWakeOnPins(uint64_t gpioMask, bool wakeLow) {
#if SOC_PM_SUPPORT_EXT1_WAKEUP
  // Xtensa (S3/S2, classic ESP32): RTC ext1. Pins must be RTC GPIOs.
  //
  // The classic ESP32 RTC has no "any low" mode — only ESP_EXT1_WAKEUP_ALL_LOW
  // ("wake when ALL selected pins are low"). For a single wake pin (the common
  // power-button case) ALL_LOW and ANY_LOW are identical; a multi-pin low wake on
  // classic ESP32 fires only when every pin is low. S2/S3 expose ANY_LOW directly.
#if defined(CONFIG_IDF_TARGET_ESP32)
  const esp_sleep_ext1_wakeup_mode_t lowMode = ESP_EXT1_WAKEUP_ALL_LOW;
#else
  const esp_sleep_ext1_wakeup_mode_t lowMode = ESP_EXT1_WAKEUP_ANY_LOW;
#endif
  esp_sleep_enable_ext1_wakeup(gpioMask, wakeLow ? lowMode : ESP_EXT1_WAKEUP_ANY_HIGH);
#elif SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP
  // RISC-V (C3/C6/H2): the deep-sleep "gpio" wakeup source.
  esp_deep_sleep_enable_gpio_wakeup(gpioMask, wakeLow ? ESP_GPIO_WAKEUP_GPIO_LOW : ESP_GPIO_WAKEUP_GPIO_HIGH);
#else
#error "FreeInk PowerManager: target has no supported deep-sleep GPIO wakeup source"
#endif
}

bool PowerManager::armPowerButtonWakeup() {
  const int8_t pin = powerPin();
  if (pin < 0) return false;
  const bool activeHigh = powerActiveHigh();

  // Hold the idle level with the opposite pull so the line is defined in sleep.
  pinMode(pin, activeHigh ? INPUT_PULLDOWN : INPUT_PULLUP);
  // [修复 e39p1 唤醒需多按 2026-08-04 / 2026-10-06 适配 GPIO15 active-low] 把电源脚锁成 hold,
  // 使其 INPUT_PULLUP 配置能穿透 esp_sleep_config_gpio_isolate() 与深度睡眠保留下来。
  // 新设备电源键=GPIO15(低电平有效: 按下=拉低(GPIO15=0), 静止态=高(未按=HIGH, GPIO15=1) —— 2026-10-06 MEM 裸电平日志实测定论:
  //   GPIO15=0=按下(LOW)、GPIO15=1=常态(HIGH) → active-low(powerActiveHigh=false); 此前误设 active-high 已被日志推翻);
  // isolate 会摘掉内部上拉使脚在深度睡眠里悬空, EXT1 ANY_LOW 电平唤醒时灵时不灵 → 表现为"要反复按才醒"。
  // hold 后 isolate 会跳过该脚, 上拉保持 → 释放态稳定高电平、按下稳定拉低 → 唤醒可靠。唤醒后在 HalGPIO::begin()
  // 用 gpio_hold_dis 释放, 避免挡住正常配置。
  gpio_hold_en(static_cast<gpio_num_t>(pin));
  armWakeOnPins(1ULL << pin, /*wakeLow=*/!activeHigh);
  // [风险说明 2026-09-04 → 2026-09-30 已消解] 原电源键复用为 GPIO0(BOOT/strapping 脚), 长按唤醒会误入
  //   DOWNLOAD MODE。现电源键已改接 GPIO15(非 strapping 脚; ESP32-S3 strapping 集合=GPIO0/45/46 等),
  //   该 ROM 级风险彻底消除 —— 长按唤醒不再触发下载模式。历史细节(仅作参考): 深度睡眠唤醒本质是整片 RESET,
  //   ROM bootloader 采样 strapping 脚决定启动方式; GPIO15 不在该集合, 故不受影响。唤醒后 setup() 仍等一次
  //   松手, 仅为避免把"仍按住"误判成其它按键。
  return true;
}

void PowerManager::waitForPowerButtonRelease() {
  const int8_t pin = powerPin();
  if (pin < 0) return;
  const bool activeHigh = powerActiveHigh();

  pinMode(pin, activeHigh ? INPUT_PULLDOWN : INPUT_PULLUP);
  const int pressedLevel = activeHigh ? HIGH : LOW;
  while (digitalRead(pin) == pressedLevel) {
    delay(50);
  }
}

namespace {
// Drive a rail-enable pin to `offLevel` and latch it so the level survives deep
// sleep (requires gpio_deep_sleep_hold_en(), done in deepSleep()). gpio_hold_dis
// first: a hold left over from a previous cycle would make the writes no-ops.
void holdRailOff(int8_t pin, uint8_t offLevel, uint8_t outMode = OUTPUT) {
  if (pin < 0) return;
  const auto g = static_cast<gpio_num_t>(pin);
  gpio_hold_dis(g);
  pinMode(pin, outMode);  // [2026-11-07 诊断] outMode: 默认推挽 OUTPUT; GPIO12_OPEN_DRAIN 时 display 轨传开漏
  digitalWrite(pin, offLevel);
  gpio_hold_en(g);
}
}  // namespace

void PowerManager::powerDownRailsForSleep() {
  const auto& b = BoardConfig::ACTIVE;
  // [2026-10-09] 恢复 GPIO12(屏供电)深睡拉低: 与 GPIO16(系统总电源)一致 —— 开机拉高、关机拉低、其它情况不动。
  //   2026-10-08 临时测试曾注释此行(规避唤醒卡机, 见 HalGPIO.cpp:308 "本次卡机根因"), 现正式行为恢复为关机拉低。
  //   注意: 本函数仅整机深睡(shutdown)路径调用(HalPowerManager::startDeepSleep); 空闲熄屏 / 每帧刷新后的
  //   deepSleep 不碰 GPIO12(否则导航键 ADC ladder 参考电压丢失 → 按键唤不醒, 见 main.cpp:1464-1466)。
#ifdef GPIO12_OPEN_DRAIN
  // [2026-11-07 诊断] GPIO12_OPEN_DRAIN(仅 e39p1_uart0): display 轨开漏钳低(深睡钳低方向两种模式都硬拉)
  holdRailOff(b.display.powerEnable, LOW, OUTPUT_OPEN_DRAIN);
#else
  holdRailOff(b.display.powerEnable, LOW);  // 推挽(默认)
#endif
  LOG_INF("PM", "GPIO%d (display power) -> LOW for deep sleep", b.display.powerEnable);
  // SD enable OFF = the inactive level: LOW for active-high enables, HIGH for the
  // active-low ones (e.g. X4 Pro's GPIO5, which powers the card while held LOW).
  holdRailOff(b.sd.powerEnable, b.sd.powerActiveHigh ? LOW : HIGH);
  holdRailOff(b.touch.powerEnable, b.touch.powerEnableActiveHigh ? LOW : HIGH);
  // The mic enable also carries a polarity flag; OFF is the inactive level.
  holdRailOff(b.mic.enable, b.mic.enableActiveHigh ? LOW : HIGH);
}

void PowerManager::deepSleep() {
#ifdef DEEP_SLEEP_PRE_WAIT_MS
  // [2026-11-07 诊断] 深睡前延时: 仅带 DEEP_SLEEP_PRE_WAIT_MS 宏的构建(e39p1_uart0)生效。
  //   作用: delay(ms)=让位/log 排空/电源轨稳定后再进深睡; 不带宏的构建此段整体编译掉, 零影响。
  LOG_INF("PM", "deepSleep: pre-sleep wait %d ms", (int)DEEP_SLEEP_PRE_WAIT_MS);
  delay(DEEP_SLEEP_PRE_WAIT_MS);
#endif
  esp_sleep_config_gpio_isolate();
  gpio_deep_sleep_hold_en();
  esp_deep_sleep_start();
  while (true) {
  }  // esp_deep_sleep_start() does not return; satisfy [[noreturn]]
}

void PowerManager::deepSleepUntilPowerButton() {
  const int8_t pin = powerPin();
  const bool activeHigh = powerActiveHigh();
  // 睡眠前: 先等用户松手, 避免"按住进睡眠→立即被自己唤醒"
  waitForPowerButtonRelease();
  // [诊断+修复 2026-08-04] 唤醒失效根因: esp_sleep_config_gpio_isolate() 会对每个 RTC GPIO
  // 调用 rtc_gpio_isolate()→其内部 rtc_gpio_hold_dis() 并清除上拉, 把之前 armPowerButtonWakeup
  // 里 gpio_hold_en + INPUT_PULLUP 的配置全部撤销, 导致电源脚在深度睡眠悬空, EXT1 ANY_LOW 唤醒
  // 时灵时不灵(既会误唤醒也会唤不醒)。因此必须【先 isolate, 再 arm(重新 hold+上拉+arm EXT1)】,
  // 配置才能保留到深度睡眠。原顺序(先 arm 后 isolate)正好被 isolate 抵消, 是唤醒失效的真正原因。
  LOG_INF("PM", "deepSleep: pin=%d activeHigh=%d levelBeforeSleep=%d", pin, (int)activeHigh,
          (pin >= 0) ? (int)digitalRead(pin) : -1);
  esp_sleep_config_gpio_isolate();
  const bool armed = armPowerButtonWakeup();  // 现于 isolate 之后执行, hold+上拉得以保留
  // [E39P1 2026-08-22] isolate 之后把 TP_RST#(GPIO21) 锁低 —— 触屏 IC 进复位态(最彻底的"关")。
  //   为什么必须在 isolate 之后: 上面的 esp_sleep_config_gpio_isolate() 会对每个 RTC GPIO 调
  //   rtc_gpio_isolate(), 其内部 rtc_gpio_hold_dis() 会清掉之前设置的 hold(2026-08-04 电源键
  //   唤醒失效的同一根因)。所以电源键在 armPowerButtonWakeup() 里"事后重锁", TP_RST# 同理跟在
  //   这里锁。低电平经 gpio_deep_sleep_hold_en() 穿透整个深度睡眠; 唤醒后 hold 仍有效,
  //   由 HalGPIO::begin() 开机释放(GPIO21 回到浮空=改动前状态, 本固件 TP 未启用, 无唤醒影响)。
  //   引脚依据: e39p1 参考工程 Kconfig.projbuild "TP_RST# on Pin 27 (RTC_GPIO21)"。
  if (BoardConfig::isE39P1()) {
    constexpr gpio_num_t kTpResetPin = GPIO_NUM_21;  // TP_RST#: 低电平有效复位(带#)
    gpio_hold_dis(kTpResetPin);                      // 先清残留 hold, 否则电平/方向写不进去
    gpio_set_direction(kTpResetPin, GPIO_MODE_OUTPUT);
    gpio_set_level(kTpResetPin, 0);                  // 拉低 = 触屏进复位态(睡眠中不取流)
    gpio_hold_en(kTpResetPin);                       // 锁住低电平, 穿透深度睡眠
  }
  // [E39P1 2026-08-26] isolate 之后把 G-sensor(加速度计) I2C 三脚锁低钳位:
  //   SDA=GPIO3 / SCL=GPIO2 / ACCEL_INT1=GPIO14。
  //   为什么必须在 isolate 之后: 同 TP_RST#, esp_sleep_config_gpio_isolate() 会 rtc_gpio_hold_dis 清掉
  //   任何之前的 hold, 所以必须事后重锁。G-sensor 断电域(VBAT_3P3 off)使外部上拉也失电, 总线在深睡中
  //   浮空; 若不主动钳低, I/O 脚 ESD 钳位二极管会经浮空线漏电。OUTPUT 0 + hold 把线强钳在 GND 并穿透
  //   整个深度睡眠。唤醒=整片复位, setup()/Wire.begin() 重配这些脚, hold 自动失效, 无唤醒影响。
  //   引脚依据: e39p1 原理图 I2C_SDA1=GPIO3 / I2C_SCL1=GPIO2; MXC6655XA INT=GPIO14。
  if (BoardConfig::isE39P1()) {
    constexpr gpio_num_t gsPins[] = {GPIO_NUM_3, GPIO_NUM_2, GPIO_NUM_14};  // SDA / SCL / INT1
    for (gpio_num_t g : gsPins) {
      gpio_hold_dis(g);                        // 先清残留 hold, 否则方向/电平写不进去
      gpio_set_direction(g, GPIO_MODE_OUTPUT); // 输出模式: 主动驱动
      gpio_set_level(g, 0);                    // 拉低: 钳位到 GND, 杜绝浮空漏电
      gpio_hold_en(g);                         // 锁住低电平, 穿透深度睡眠
    }
    LOG_INF("PM", "deepSleep: G-sensor I2C (SDA3/SCL2/INT14) pulled LOW + held for deep sleep");
  }
  // [E39P1 2026-08-26] 把 JTAG 测试点(TP101-TP104)锁低:
  //   引脚依据 = ESP32-S3 datasheet 固定 JTAG 映射(芯片级固定,不可重映射):
  //     TP101=MTMS=GPIO42 / TP102=MTDI=GPIO41 / TP103=MTDO=GPIO40(图纸作 MTD0) / TP104=MTCK=GPIO39
  //   原理图上 MTMS→47→TP101 等中间数字只是图纸标记, 不是 GPIO 编号(勿混)。
  //   与 TP_RST#/G-sensor 不同: GPIO39-42 不是 RTC GPIO(RTC 域仅 0-21), esp_sleep_config_gpio_isolate()
  //   根本不会碰它们, 故严格说无需"事后重锁"; 放在这里只与其他块位置统一, hold_dis→set→hold_en 幂等无害。
  //   深睡中 JTAG 域断电, 测试脚浮空可能经 ESD 钳位漏电 → OUTPUT 0 + hold 钳到 GND。
  //   注意历史教训: 曾误写 GPIO47/46/45/44 —— GPIO47 是 touch I2C SDA(拉低反而经上拉漏电)、
  //   GPIO45/46 是 strapping 脚、GPIO44 是 U0RXD, 全有副作用, 勿再犯。
  if (BoardConfig::isE39P1()) {
    constexpr gpio_num_t tpPins[] = {GPIO_NUM_42, GPIO_NUM_41, GPIO_NUM_40, GPIO_NUM_39};  // TP101-104
    for (gpio_num_t p : tpPins) {
      gpio_hold_dis(p);
      gpio_set_direction(p, GPIO_MODE_OUTPUT);
      gpio_set_level(p, 0);
      gpio_hold_en(p);
    }
    LOG_INF("PM", "deepSleep: JTAG test points TP101-104 (MTMS42/MTDI41/MTDO40/MTCK39) pulled LOW + held");
  }
  // [E39P1 2026-08-26] UART0 收发脚(U0TXD=GPIO43 / U0RXD=GPIO44, datasheet Pin 49/50)锁低:
  //   本固件日志走 USB-JTAG(GPIO19/20), UART0 空闲; 空闲脚锁低 = 深睡中确定态, 防浮空漂移。
  //   非 RTC GPIO(同 JTAG 组), isolate 不碰, hold + 文件尾 gpio_deep_sleep_hold_en() 穿透深睡。
  //   前提: 板上 43/44 无常电上拉/器件(需原理图确认; 若接了常电上拉的串口芯片, 拉低会漏电, 勿启用)。
  if (BoardConfig::isE39P1()) {
    constexpr gpio_num_t uartPins[] = {GPIO_NUM_43, GPIO_NUM_44};  // U0TXD / U0RXD
    for (gpio_num_t p : uartPins) {
      gpio_hold_dis(p);
      gpio_set_direction(p, GPIO_MODE_OUTPUT);
      gpio_set_level(p, 0);
      gpio_hold_en(p);
    }
    LOG_INF("PM", "deepSleep: UART0 pins (U0TXD43/U0RXD44) pulled LOW + held");
  }
  // [E39P1 2026-08-26] SPICLK_P/N(GPIO47/48, datasheet Pin 37/36)锁低【无条件执行, 无 isE39P1 判断】:
  //   (用户 2026-08-26 指令去掉判断 —— 47/48 是芯片级固定脚号, 非 e39p1 专有布线; 唤醒释放端
  //    HalGPIO::begin() 的 heldPins 已同步无条件, 锁/放两端口径一致。)
  //   quad flash(无 PSRAM)下差分时钟功能未启用 = 自由 GPIO; 本板 touch IC 未焊(no Hynitron,
  //   BoardConfig.h:1180), 固件 NO_TOUCH, 这两脚无任何运行时功能。
  //   【用户 2026-08-26 看原理图确认: 板上有上拉电阻, 仍要求拉低消浮空漏电】。
  //   风险预警: 若该上拉实际挂常电轨, 拉低每脚恒漏 3.3V/R(2.2K 时=1.5mA, 两脚共 3mA)
  //   —— 深睡电流实测若不降反升 mA 量级, 第一个回退本块; 若上拉挂深睡断电轨, 则拉低正确(钳位防浮空)。
  //   非 RTC GPIO, isolate 不碰; hold + 文件尾 gpio_deep_sleep_hold_en() 穿透深睡。
  //   唤醒后 HalGPIO::begin() 释放 hold, 脚回浮空+被上拉顶高 = 原默认态(I2C 空闲电平), 无副作用。
  {
    constexpr gpio_num_t spiClkPins[] = {GPIO_NUM_47, GPIO_NUM_48};  // SPICLK_P / SPICLK_N
    for (gpio_num_t p : spiClkPins) {
      gpio_hold_dis(p);
      gpio_set_direction(p, GPIO_MODE_OUTPUT);
      gpio_set_level(p, 0);
      gpio_hold_en(p);
    }
    LOG_INF("PM", "deepSleep: SPICLK_P/N (GPIO47/48) pulled LOW + held");
  }
  // [E39P1 2026-08-26] isolate 之后把墨水屏 SPI 控制总线 + SD/MMC 总线全部 OUTPUT 0 + hold,
  // 杜绝非 RTC GPIO 被 SPI.begin/SDMMC 驱动成高电平、经面板/电平转换 IC/SD 卡持续取流 —— 这是
  // 深睡电流偏高的最大嫌疑(比 G-sensor/JTAG 大得多)。
  //   为什么必须在 isolate 之后: 同 TP_RST#/G-sensor 理由, esp_sleep_config_gpio_isolate() 内部的
  //   rtc_gpio_hold_dis 会清掉任何之前的 hold, 所以必须事后重锁。
  //   引脚依据(e39p1 BoardConfig.h:1171/1187):
  //     EPD SPI = {SCK6 MOSI7 CS5 DC4 RST8 BUSY17}  (这些是 RTC GPIO≤21, isolate 已置浮空, 但面板/电平
  //       转换 IC 的外部上拉会把浮空线重新拉高取流 → 必须强制 OUTPUT 0 覆盖)。
  //     SDMMC 4-bit = {clk36 cmd35 d0=37 d1=38 d2=33 d3=34}  (均非 RTC GPIO, isolate 不碰, 需主动钳低;
  //       cd=GPIO4 与 EPD DC 复用, 已在 EPD 组钳低, 此处不重复)。
  //   【唤醒后的 hold 释放 —— 必看, 2026-08-26 实测教训】"整片复位"只对数字域成立: 本组 EPD SPI 脚
  //   (4/5/6/7/8/17) 全部 ≤ GPIO21 = RTC 域 pad, RTC 寄存器在深睡唤醒后不掉电, hold 不会自动解除,
  //   EpdBus::begin()/Storage.begin() 也从不调 gpio_hold_dis —— 释放点在 HalGPIO::begin()(lib/hal)
  //   的 heldPins 数组。漏释放的实测后果: BUSY17 被钳 LOW(BUSY# 低电平=忙) → 开机首刷
  //   [31xxx] Wait complete: uc8279 (30010 ms) 30 秒超时, 设备"长按唤醒起不来"。
  if (BoardConfig::isE39P1()) {
    // 墨水屏 SPI 控制总线: DC4 CS5 SCK6 MOSI7 RST8 BUSY17
    constexpr gpio_num_t epdPins[] = {GPIO_NUM_4, GPIO_NUM_5, GPIO_NUM_6,
                                      GPIO_NUM_7, GPIO_NUM_8, GPIO_NUM_17};
    for (gpio_num_t p : epdPins) {
      gpio_hold_dis(p);                         // 先清残留 hold, 否则方向/电平写不进去
      gpio_set_direction(p, GPIO_MODE_OUTPUT);  // 主动驱动, 覆盖 isolate 的浮空
      gpio_set_level(p, 0);                     // 拉低: 经面板/电平转换 IC 的上拉断流
      gpio_hold_en(p);                          // 锁住低电平, 穿透深度睡眠
    }
    // SD/MMC 数据+时钟总线: d2=33 d3=34 cmd=35 clk=36 d0=37 d1=38
    constexpr gpio_num_t sdPins[] = {GPIO_NUM_33, GPIO_NUM_34, GPIO_NUM_35,
                                     GPIO_NUM_36, GPIO_NUM_37, GPIO_NUM_38};
    for (gpio_num_t p : sdPins) {
      gpio_hold_dis(p);
      gpio_set_direction(p, GPIO_MODE_OUTPUT);
      gpio_set_level(p, 0);
      gpio_hold_en(p);
    }
    LOG_INF("PM", "deepSleep: EPD SPI (DC4/CS5/SCK6/MOSI7/RST8/BUSY17) + SD bus (33/34/35/36/37/38) pulled LOW + held");
  }
  // [E39P1 2026-08-26] 关闭 USB Serial-JTAG PHY 偏置(原生 USB CDC/HWCDC 的收发器):
  //   清 USB_SERIAL_JTAG_USB_PAD_ENABLE(bit14) 让 USB 收发器进入断电偏置, 省掉深睡时的 USB PHY 漏电。
  //   注意: 这只关数据收发器偏置, 不影响 VBUS 充电通路(充电走电源路径, 与 USB 数据 PHY 无关);
  //   唤醒后 setup() 重初始化 HWCDC 会把该位恢复为 1, 故对启动/充电无任何副作用。
  //   必须在 isolate 之后(同其他事后重锁逻辑); 此位非 GPIO hold, 不受 rtc_gpio_hold_dis 影响。
  if (BoardConfig::isE39P1()) {
    REG_CLR_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_USB_PAD_ENABLE);
    LOG_INF("PM", "deepSleep: USB Serial-JTAG PHY pad disabled (USB_SERIAL_JTAG_USB_PAD_ENABLE cleared)");
  }
  LOG_INF("PM", "deepSleep: armPowerButtonWakeup=%d mask=0x%llx wakeLow=%d", (int)armed,
          (pin >= 0) ? (1ULL << pin) : 0ULL, (int)(!activeHigh));
  gpio_deep_sleep_hold_en();
  LOG_INF("PM", "deepSleep: entering esp_deep_sleep_start()");
#ifdef DEEP_SLEEP_PRE_WAIT_MS
  // [2026-11-07 诊断] 深睡前延时: 所有 hold/钳位/使能配置均已完成后停留半秒再真睡。
  //   用途: ① 给 UART0 日志留排空时间(本 env 日志走 GPIO43); ② 示波器/万用表可在此窗口
  //   观察各轨电压。仅 DEEP_SLEEP_PRE_WAIT_MS 宏构建生效, 其余 env 零影响。
  LOG_INF("PM", "deepSleep: pre-sleep wait %d ms (DEEP_SLEEP_PRE_WAIT_MS)", (int)DEEP_SLEEP_PRE_WAIT_MS);
  delay(DEEP_SLEEP_PRE_WAIT_MS);
#endif
  esp_deep_sleep_start();
  while (true) {
  }  // esp_deep_sleep_start() does not return; satisfy [[noreturn]]
}

}  // namespace freeink
