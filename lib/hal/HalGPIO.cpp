#include <HalGPIO.h>
#include <Logging.h>
#include <PowerManager.h>
#include <Preferences.h>
#include <SPI.h>
#include <Wire.h>
#include <XteinkDetect.h>
#include <driver/gpio.h>
#include <esp_sleep.h>

// Global HalGPIO instance
HalGPIO gpio;

namespace X3GPIO {

struct X3ProbeResult {
  bool bq27220 = false;
  bool ds3231 = false;
  bool qmi8658 = false;

  uint8_t score() const {
    return static_cast<uint8_t>(bq27220) + static_cast<uint8_t>(ds3231) + static_cast<uint8_t>(qmi8658);
  }
};

bool readI2CReg8(uint8_t addr, uint8_t reg, uint8_t* outValue) {
  Wire.beginTransmission(addr);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) {
    return false;
  }
  if (Wire.requestFrom(addr, static_cast<uint8_t>(1), static_cast<uint8_t>(true)) < 1) {
    return false;
  }
  *outValue = Wire.read();
  return true;
}

bool readI2CReg16LE(uint8_t addr, uint8_t reg, uint16_t* outValue) {
  Wire.beginTransmission(addr);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) {
    return false;
  }
  if (Wire.requestFrom(addr, static_cast<uint8_t>(2), static_cast<uint8_t>(true)) < 2) {
    while (Wire.available()) {
      Wire.read();
    }
    return false;
  }
  const uint8_t lo = Wire.read();
  const uint8_t hi = Wire.read();
  *outValue = (static_cast<uint16_t>(hi) << 8) | lo;
  return true;
}

bool readBQ27220CurrentMA(int16_t* outCurrent) {
  uint16_t raw = 0;
  if (!readI2CReg16LE(I2C_ADDR_BQ27220, BQ27220_CUR_REG, &raw)) {
    return false;
  }
  *outCurrent = static_cast<int16_t>(raw);
  return true;
}

bool probeBQ27220Signature() {
  uint16_t soc = 0;
  uint16_t voltageMv = 0;
  if (!readI2CReg16LE(I2C_ADDR_BQ27220, BQ27220_SOC_REG, &soc)) {
    return false;
  }
  if (soc > 100) {
    return false;
  }
  if (!readI2CReg16LE(I2C_ADDR_BQ27220, BQ27220_VOLT_REG, &voltageMv)) {
    return false;
  }
  return voltageMv >= 2500 && voltageMv <= 5000;
}

bool probeDS3231Signature() {
  uint8_t sec = 0;
  if (!readI2CReg8(I2C_ADDR_DS3231, DS3231_SEC_REG, &sec)) {
    return false;
  }
  const uint8_t tensDigit = (sec >> 4) & 0x07;
  const uint8_t onesDigit = sec & 0x0F;

  return tensDigit <= 5 && onesDigit <= 9;
}

bool probeQMI8658Signature() {
  uint8_t whoami = 0;
  if (readI2CReg8(I2C_ADDR_QMI8658, QMI8658_WHO_AM_I_REG, &whoami) && whoami == QMI8658_WHO_AM_I_VALUE) {
    return true;
  }
  if (readI2CReg8(I2C_ADDR_QMI8658_ALT, QMI8658_WHO_AM_I_REG, &whoami) && whoami == QMI8658_WHO_AM_I_VALUE) {
    return true;
  }
  return false;
}

X3ProbeResult runX3ProbePass() {
  X3ProbeResult result;
  Wire.begin(X3_I2C_SDA, X3_I2C_SCL, X3_I2C_FREQ);
  Wire.setTimeOut(6);

  result.bq27220 = probeBQ27220Signature();
  result.ds3231 = probeDS3231Signature();
  result.qmi8658 = probeQMI8658Signature();

  Wire.end();
  pinMode(20, INPUT);
  pinMode(0, INPUT);
  return result;
}

}  // namespace X3GPIO

namespace {
constexpr char HW_NAMESPACE[] = "cphw";
constexpr char NVS_KEY_DEV_OVERRIDE[] = "dev_ovr";  // 0=auto, 1=x4, 2=x3
constexpr char NVS_KEY_DEV_CACHED[] = "dev_det";    // 0=unknown, 1=x4, 2=x3

enum class NvsDeviceValue : uint8_t { Unknown = 0, X4 = 1, X3 = 2 };

NvsDeviceValue readNvsDeviceValue(const char* key, NvsDeviceValue defaultValue) {
  Preferences prefs;
  if (!prefs.begin(HW_NAMESPACE, true)) {
    return defaultValue;
  }
  const uint8_t raw = prefs.getUChar(key, static_cast<uint8_t>(defaultValue));
  prefs.end();
  if (raw > static_cast<uint8_t>(NvsDeviceValue::X3)) {
    return defaultValue;
  }
  return static_cast<NvsDeviceValue>(raw);
}

void writeNvsDeviceValue(const char* key, NvsDeviceValue value) {
  Preferences prefs;
  if (!prefs.begin(HW_NAMESPACE, false)) {
    return;
  }
  prefs.putUChar(key, static_cast<uint8_t>(value));
  prefs.end();
}

HalGPIO::DeviceType nvsToDeviceType(NvsDeviceValue value) {
  return value == NvsDeviceValue::X3 ? HalGPIO::DeviceType::X3 : HalGPIO::DeviceType::X4;
}

HalGPIO::DeviceType detectDeviceTypeWithFingerprint() {
  // Explicit override for recovery/support:
  // 0 = auto, 1 = force X4, 2 = force X3
  const NvsDeviceValue overrideValue = readNvsDeviceValue(NVS_KEY_DEV_OVERRIDE, NvsDeviceValue::Unknown);
  if (overrideValue == NvsDeviceValue::X3 || overrideValue == NvsDeviceValue::X4) {
    LOG_INF("HW", "Device override active: %s", overrideValue == NvsDeviceValue::X3 ? "X3" : "X4");
    return nvsToDeviceType(overrideValue);
  }

  const NvsDeviceValue cachedValue = readNvsDeviceValue(NVS_KEY_DEV_CACHED, NvsDeviceValue::Unknown);
  if (cachedValue == NvsDeviceValue::X3 || cachedValue == NvsDeviceValue::X4) {
    LOG_INF("HW", "Using cached device type: %s", cachedValue == NvsDeviceValue::X3 ? "X3" : "X4");
    return nvsToDeviceType(cachedValue);
  }

  // No cache yet: run active X3 fingerprint probe and persist result.
  const X3GPIO::X3ProbeResult pass1 = X3GPIO::runX3ProbePass();
  delay(2);
  const X3GPIO::X3ProbeResult pass2 = X3GPIO::runX3ProbePass();

  const uint8_t score1 = pass1.score();
  const uint8_t score2 = pass2.score();
  LOG_INF("HW", "X3 probe scores: pass1=%u(bq=%d rtc=%d imu=%d) pass2=%u(bq=%d rtc=%d imu=%d)", score1, pass1.bq27220,
          pass1.ds3231, pass1.qmi8658, score2, pass2.bq27220, pass2.ds3231, pass2.qmi8658);
  const bool x3Confirmed = (score1 >= 2) && (score2 >= 2);
  const bool x4Confirmed = (score1 == 0) && (score2 == 0);

  if (x3Confirmed) {
    writeNvsDeviceValue(NVS_KEY_DEV_CACHED, NvsDeviceValue::X3);
    return HalGPIO::DeviceType::X3;
  }

  if (x4Confirmed) {
    writeNvsDeviceValue(NVS_KEY_DEV_CACHED, NvsDeviceValue::X4);
    return HalGPIO::DeviceType::X4;
  }

  // Conservative fallback for first boot with inconclusive probes.
  return HalGPIO::DeviceType::X4;
}

// --- X3 panel-controller fingerprint (UC8253 vs UC8279) ----------------------
// Newer X3 production units ship a UC8279d panel controller on the same board,
// glass and pins. The SDK probe reads the UC8279's VER/FLG registers over a
// bit-banged half-duplex SPI on the EPD pins; same override/cache scheme as
// the device fingerprint (values reuse NvsDeviceValue: 1 = UC8253, 2 = UC8279).
constexpr char NVS_KEY_EPD_OVERRIDE[] = "epd_ovr";  // 0=auto, 1=uc8253, 2=uc8279
constexpr char NVS_KEY_EPD_CACHED[] = "epd_det";    // 0=unknown, 1=uc8253, 2=uc8279

bool detectX3DisplayIsUc8279() {
  const NvsDeviceValue overrideValue = readNvsDeviceValue(NVS_KEY_EPD_OVERRIDE, NvsDeviceValue::Unknown);
  if (overrideValue != NvsDeviceValue::Unknown) {
    LOG_INF("HW", "EPD controller override active: %s", overrideValue == NvsDeviceValue::X3 ? "UC8279" : "UC8253");
    return overrideValue == NvsDeviceValue::X3;
  }

  const NvsDeviceValue cachedValue = readNvsDeviceValue(NVS_KEY_EPD_CACHED, NvsDeviceValue::Unknown);
  if (cachedValue != NvsDeviceValue::Unknown) {
    LOG_INF("HW", "Using cached EPD controller: %s", cachedValue == NvsDeviceValue::X3 ? "UC8279" : "UC8253");
    return cachedValue == NvsDeviceValue::X3;
  }

  uint8_t ver[5] = {0};
  uint8_t flg = 0;
  const freeink::X3DisplayVerdict verdict = freeink::detectX3DisplayController(ver, &flg);
  LOG_INF("HW", "EPD probe: ver=%02X %02X %02X %02X %02X flg=%02X verdict=%u", ver[0], ver[1], ver[2], ver[3], ver[4],
          flg, static_cast<unsigned>(verdict));
  if (verdict == freeink::X3DisplayVerdict::Uc8279Confirmed) {
    writeNvsDeviceValue(NVS_KEY_EPD_CACHED, NvsDeviceValue::X3);
    return true;
  }
  if (verdict == freeink::X3DisplayVerdict::Uc8253Assumed) {
    writeNvsDeviceValue(NVS_KEY_EPD_CACHED, NvsDeviceValue::X4);
  }
  // Inconclusive: run as UC8253 (the shipping controller) but don't persist,
  // so a flaky first boot gets re-probed.
  return false;
}

}  // namespace

void HalGPIO::begin() {
#if FREEINK_MCU_C3
  _deviceType = detectDeviceTypeWithFingerprint();
  // The panel-controller probe bit-bangs the EPD pins, so it must run before
  // SPI.begin() attaches them to the SPI matrix. I2C-only device fingerprint
  // above doesn't care about SPI ordering.
  const bool x3IsUc8279 = deviceIsX3() && detectX3DisplayIsUc8279();
  BoardConfig::selectDevice(!deviceIsX3() ? BoardConfig::Board::XteinkX4
                            : x3IsUc8279  ? BoardConfig::Board::XteinkX3Uc8279
                                          : BoardConfig::Board::XteinkX3);

  SPI.begin(EPD_SCLK, SPI_MISO, EPD_MOSI, EPD_CS);

  if (deviceIsX4()) {
    pinMode(BAT_GPIO0, INPUT);
    pinMode(UART0_RXD, INPUT);
  }
#else
  _deviceType = DeviceType::X4;
#endif
  // [修复 e39p1 唤醒 2026-08-04] 释放电源脚在上一轮深度睡眠里被 gpio_hold_en 锁住的
  // 状态。否则 inputMgr.begin() 重新配置该脚时会被 hold 挡住,导致上电后读不到电源键状态。
  // 对未锁过的脚 gpio_hold_dis 是空操作,安全。
  if (BoardConfig::ACTIVE.input.power >= 0) {
    gpio_hold_dis(static_cast<gpio_num_t>(BoardConfig::ACTIVE.input.power));
  }
  // [E39P1 2026-08-22] 释放 TP_RST#(GPIO21) 在深度睡眠里被 PowerManager 锁住的复位电平:
  //   hold 穿透深睡且唤醒后不会自动解除(仅断电复位才清 RTC 域), 不释放会让触屏一直锁在
  //   复位态。释放后 GPIO21 回到浮空 = 改动前的默认状态; 本固件 TP 未启用(NO_TOUCH), 无副作用。
  // [2026-12-04 修复 e39p1_42_touch "休眠唤醒后触摸全 NAK"] 原判定 isE39P1() 只认
  //   Board::E39P1(3.98"), E39P1_42 不在内 → 42 唤醒后 GPIO21 的 hold 无人释放,
  //   TP_RST# 被恒钳在低, 触摸芯片一直处于复位态 → 0x2C/0x6A 全 NAK、RST 脉冲写高被
  //   hold 挡回(diag RST-HIGH 快照 RST 读回 0 的直接证据)、watchdog 等多久都没用。
  //   实测表象: 烧录后(POR 清 RTC hold)触摸正常, 深睡唤醒后触摸全程失效。
  //   深睡前 hold 来源: main.cpp closeGsensorI2cForDeepSleep() 的 {3,2,14,18,21,16}
  //   预钳数组 + PowerManager isolate 后的 TP_RST 重锁。改用 isE39P1Family()(=E39P1 +
  //   E39P1_42)与首屏 GC 全清(2026-10-23)/晃动翻页(2026-10-26)同款家族判定; 3.98" 行为
  //   不变, 其它板型不进分支。
  if (BoardConfig::isE39P1Family()) {
    gpio_hold_dis(GPIO_NUM_21);
  }
  // [E39P1 2026-08-26] 释放深睡前被 PowerManager 锁低的 JTAG 测试点(TP101-104) + UART0 脚
  //   + SPICLK_P/N 脚: GPIO39(MTCK)/40(MTDO)/41(MTDI)/42(MTMS) + GPIO43(U0TXD)/44(U0RXD)
  //   + GPIO47(SPICLK_P)/48(SPICLK_N)。【无条件执行, 无 isE39P1 判断】(用户 2026-08-26 指令):
  //   gpio_hold_dis 对未锁过的脚是空操作(no-op), 跨板安全; 且 PowerManager 的 SPICLK_P/N
  //   锁低已无条件, 释放端必须同口径, 否则其他板会"锁了不释放"→ 47/48 上电后恒钳 GND。
  //   hold 唤醒后不会自动解除, 不释放的后果: ① JTAG 四脚锁输出低 → 外接 JTAG 调试器不可用
  //   (MTCK 恒低); ② U0TXD 锁低 → 将来若启用 UART0 日志, TX 被拉死发不出波形;
  //   ③ GPIO47/48 锁低 → 上电后该网络被强钳 GND, 上拉电阻恒漏电。
  //   释放后这些脚回到 IO MUX 默认态(UART0 = U0TXD/U0RXD, JTAG = USB-JTAG 默认路由,
  //   47/48 = 浮空 + 被板上上拉顶高), 无副作用。
  // [E39P1 2026-08-26 修复深睡唤醒卡死] 追加释放 PowerManager 深睡前钳低的三组脚(之前漏释放,
  //   其中 EPD SPI 是"长按唤醒后屏幕起不来"的直接元凶):
  //   ① 墨水屏 SPI 控制总线 DC4/CS5/SCK6/MOSI7/RST8/BUSY17 —— 全部 ≤ GPIO21 = RTC 域 pad,
  //      RTC 寄存器在深睡唤醒(仅数字域复位)后不掉电 → hold 依然锁死:
  //        - BUSY(17) 被钳 LOW, 而 SSD1680 的 BUSY# 低电平 = 忙 → 驱动判"屏幕永远忙",
  //          开机首刷卡在 [31xxx] Wait complete: uc8279 config-0x04 (30010 ms) 30 秒超时;
  //        - RST(8) 钳 LOW → 面板控制器持续复位; SCK/MOSI/CS/DC 钳 LOW → SPI 波形物理出不去。
  //   ② G-sensor I2C SDA3/SCL2/INT14(RTC 域 pad) —— 同理唤醒后仍锁, SDA/SCL 被钳 LOW =
  //      I2C 总线死锁, halTiltSensor.begin() 通信必败(隐性 bug, 一并修)。
  //   ③ SD/MMC 总线 d2=33/d3=34/cmd=35/clk=36/d0=37/d1=38(数字域 pad) —— 唤醒即数字域复位,
  //      hold 自动失效, dis 仅为对称防御。
  //   gpio.begin() 在 setup() 中先于 setupDisplayAndFonts()/halTiltSensor.begin()/Storage.begin()
  //   执行, 释放时机足够早; 对未锁过的脚(冷启动或其他板型) gpio_hold_dis 是空操作, 跨板安全。
  // [E39P1 2026-08-26 18:44 修复"开机就卡住"] 追加释放两个被遗漏的 hold 来源:
  //   ④ GPIO12(屏供电 BKLT/BKLT_EN) —— powerDownRailsForSleep() 的 holdRailOff(display.powerEnable)
  //      在深睡前把它锁低(holdRailOff 内部也是 gpio_hold_en!)。它是【独立于 deepSleepUntilPowerButton
  //      各拉低块】的第三个 hold 来源, 上一轮修复只盯着拉低块、漏了它:
  //      唤醒后 GPIO12 仍锁 OUTPUT 0 → 屏供电 MOS 保持关断 → display.begin() 对断电面板初始化 →
  //      SPI/BUSY 无响应 → 开机卡 [31xxx] Wait complete 30s 超时或黑屏 = "开机就卡住"。
  //   ⑤ GPIO18(TP_INT#) —— main.cpp closeGsensorI2cForDeepSleep 预钳数组误含的脚(该数组
  //      {3,2,14,18,21} 中 18/21 非属 G-sensor), 同被 hold; 本板 TP 未用无功能影响, dis 仅为对称。
  //   加上原有数组的 22 脚, 本数组现覆盖全部 hold 来源: 拉低块(EPD/SD/G-sensor/JTAG/UART0/SPICLK)
  //   + powerDownRailsForSleep(GPIO12) + main.cpp 预钳(18) + 单独分支(0 电源键/21 TP_RST#)。
  constexpr gpio_num_t heldPins[] = {
      GPIO_NUM_2,  GPIO_NUM_3,  GPIO_NUM_14,               // G-sensor I2C SDA/SCL/INT
      GPIO_NUM_39, GPIO_NUM_40, GPIO_NUM_41, GPIO_NUM_42,  // JTAG TP101-104 (MTCK/MTDO/MTDI/MTMS)
                                                           // [2026-12-03 r10 SDMMC-only] 兼职 SD_CMD/CLK/D0/D1
      GPIO_NUM_43, GPIO_NUM_44,                            // UART0 U0TXD/U0RXD
      GPIO_NUM_47, GPIO_NUM_48,                            // SPICLK_P/N; [2026-12-03 r10 SDMMC-only] 兼职 SD_D3/D2
      GPIO_NUM_4,  GPIO_NUM_5,  GPIO_NUM_6,  GPIO_NUM_7,   // EPD DC/CS/SCK/MOSI
                                                           // [2026-12-03 撤回] r10 全套适配时曾加"兼职 EPD"注, 屏 SPI 已回退旧引脚, 此行恢复原语义
      GPIO_NUM_8,  GPIO_NUM_17,                           // EPD RST/BUSY
      GPIO_NUM_33, GPIO_NUM_34, GPIO_NUM_35, GPIO_NUM_36,  // SDMMC d2/d3/cmd/clk
                                                           // [2026-12-03 r10] r10 上这五脚空置(OPI PSRAM 预留), dis 为空操作
      GPIO_NUM_37, GPIO_NUM_38,                           // SDMMC d0/d1
      GPIO_NUM_12,                                         // 屏供电 BKLT(powerDownRailsForSleep holdRailOff 锁) ← 本次卡机根因
      GPIO_NUM_18};                                        // TP_INT#(main.cpp 预钳数组误含, 对称释放)
  for (gpio_num_t p : heldPins) {
    // 作用: 解除该脚在深睡前被 PowerManager gpio_hold_en() 锁住的低电平。
    //       RTC 域脚(≤21)的 hold 穿透深睡唤醒、不会自动消失, 必须在此显式解除,
    //       否则墨水屏 BUSY 恒低 → 开机首刷 30s 超时、设备"长按起不来"。
    gpio_hold_dis(p);
  }
  inputMgr.begin();
}

void HalGPIO::update() {
  // 作用: 先推进合成按键状态机(决定本轮的合成边沿/电平), 再采样真实硬件。
  //       顺序不能反: 合成键由串口命令在上一轮 loop 里排入, 必须在本轮 update() 就生效,
  //       否则会白白延后一整轮才被 Activity 看到。
  advanceSyntheticKey();
  inputMgr.update();
  const bool connected = isUsbConnected();
  usbStateChanged = (connected != lastUsbConnected);
  lastUsbConnected = connected;
}

void HalGPIO::clearInputEdges() {
  // 真实按键边沿交给 InputManager 清零(定义见 freeink-sdk 的 InputManager.cpp)。
  inputMgr.clearOneShotEdges();
  // 合成按键(串口 CMD:KEY 调试)的"本轮边沿位图"一并清掉, 避免调试注入的松开沿泄漏到新活动。
  // 注意: 不清 _synthLevelMask(电平态), 合成长按跨切换仍可见。
  _synthPressedMask = 0;
  _synthReleasedMask = 0;
}

// 【作用】阻塞期补采样: 只刷新【真实按键】采样并把本次产生的按下/松开沿锁存起来。
// 【为什么需要】main.cpp 每轮主循环只调一次 gpio.update(), 而 InputManager 的沿只在
//   【两次采样的电平差】上产生 → 活动在主循环里做长阻塞(阅读器排一整页 ~1.3s)时,
//   阻塞窗口内"按下又松开"的短按完全无痕 → "按很多遍才响应一次"。
//   本函数让阻塞期也能采样, 采到的沿锁存下来供活动阻塞结束后消费。
// 【与 update() 的差别】① 不推进合成键状态机(advanceSyntheticKey): 阻塞期反复采样不应
//   提前消耗 CMD:KEY 注入键的"保持轮数"; ② 采到的沿只进锁存, 不影响本帧一次性边沿语义。
// 【线程】只允许主循环任务调用(InputManager 非线程安全)。渲染任务并发采样会与主循环
//   任务抢 currentState/去抖状态机, 造成沿错乱 —— 故渲染路径一律不采样。
// 【入参】无。【返回值】无。
void HalGPIO::sampleInputOnly() {
  // e39p1_touch: 触摸边沿只由桥接层 feedTouch() 注入, InputManager::update() 开头会清零
  //   touchPressedEvent/touchReleasedEvent → 先读后写回, 避免本帧 tap 被这次补采样抹掉。
  const bool touchPressEdge = wasTouchPressedEdge();
  const bool touchReleaseEdge = wasTouchReleasedEdge();
  inputMgr.update();
  restoreTouchEdges(touchPressEdge, touchReleaseEdge);
  // 本次采样产生的真实按键沿 → 锁存(只取真实采样, 不含合成键位图, 避免与合成键重复计数)。
  uint8_t p = 0;
  uint8_t r = 0;
  for (uint8_t b = 0; b <= BTN_POWER; ++b) {
    if (inputMgr.wasPressed(b)) p |= (1u << b);
    if (inputMgr.wasReleased(b)) r |= (1u << b);
  }
  _latchedPressedMask |= p;
  _latchedReleasedMask |= r;
}

void HalGPIO::latchEdges(const uint8_t pressedMask, const uint8_t releasedMask) {
  _latchedPressedMask |= pressedMask;
  _latchedReleasedMask |= releasedMask;
}

bool HalGPIO::latchedWasPressed(const uint8_t buttonIndex) const {
  return (_latchedPressedMask >> buttonIndex) & 1u;
}

bool HalGPIO::latchedWasReleased(const uint8_t buttonIndex) const {
  return (_latchedReleasedMask >> buttonIndex) & 1u;
}

void HalGPIO::clearLatchedEdges() {
  _latchedPressedMask = 0;
  _latchedReleasedMask = 0;
}

// 【作用】每轮 update() 开头推进合成按键状态机一步, 生成本轮的电平/边沿位图。
// 【入参】无(读改写本对象的 _synth* 成员)。
// 【返回值】无。
void HalGPIO::advanceSyntheticKey() {
  _synthPressedMask = 0;
  _synthReleasedMask = 0;
  if (!_synthActive) {  // 空闲: 确保不会残留上一次的电平
    _synthLevelMask = 0;
    return;
  }
  const uint8_t bit = static_cast<uint8_t>(1u << _synthButton);
  if (_synthPhase == 0) {
    // 第 1 轮: 按下沿 + 电平拉高(短按/长按共用; _synthHoldUntil 由 injectButtonHold 预先设好)
    _synthLevelMask = bit;
    _synthPressedMask = bit;
    _synthPhase = 1;
    _synthHoldLeft = SYNTH_HOLD_UPDATES;   // 短按(CMD:KEY)用的轮数; 长按(CMD:KEYHOLD)不用它
    // 注意: 不在 Phase0 清零 _synthHoldUntil, 长按模式已在上游 injectButtonHold 设好绝对松开时刻
  } else if (_synthHoldUntil > 0) {
    // 长按(CMD:KEYHOLD): 时间驱动 —— 未到松开时刻就继续按住(与 update 频率无关, 用真实 millis)
    if (millis() < _synthHoldUntil) {
      _synthLevelMask = bit;   // 保持电平: 本帧 isPressed=true, getHeldTime() 据此返回已按住时长
    } else {
      // 到达松开时刻: 发松开沿 + 电平拉低, 播放结束
      _synthLevelMask = 0;
      _synthReleasedMask = bit;
      _synthActive = false;
      _synthPhase = 0;
      _synthHoldUntil = 0;
    }
  } else if (_synthHoldLeft > 0) {
    // 短按(CMD:KEY): 轮数驱动 —— 还有剩余保持轮数就继续
    _synthLevelMask = bit;
    _synthHoldLeft--;
  } else {
    // 末轮: 松开沿 + 电平拉低, 播放结束
    _synthLevelMask = 0;
    _synthReleasedMask = bit;
    // [2026-10-21] CMD:KEY 连按(N 次): 松开沿已在本轮发出(Activity 可见释放), 若还有剩余重复次数,
    //   保持 active 并复位到 Phase0, 下一轮 update() 重新走"按下沿", 实现 N 次按下背靠背播放。
    //   短按重复走轮数驱动(_synthHoldUntil 恒 0), 不污染长按状态机; 每次重按都从 Phase0 全新开始。
    if (_synthRepeatLeft > 0) {
      _synthRepeatLeft--;
      _synthPhase = 0;        // 下一轮回到"待播按下沿"
      _synthHoldLeft = 0;     // 复位保持轮数(下一轮 Phase0 会重设 SYNTH_HOLD_UPDATES)
      _synthHoldUntil = 0;    // 确保走短按路径, 不误入长按
      // _synthActive 保持 true, 不置 false —— 下一轮继续播下一按
    } else {
      _synthActive = false;
      _synthPhase = 0;
    }
  }
}

// 【作用】排入一次合成按键(按下 -> 保持 -> 松开), 供串口 CMD:KEY 远程驱动界面。
// 【入参】buttonIndex -- BTN_* 之一(0..6); repeatCount -- [2026-10-21] 连按次数(默认 1), >1 时
//         状态机播完一次会自动重按剩余次数, 实现"CMD:KEY r 6"背靠背连按。
// 【返回值】true = 已排入; false = 越界, 或上一次尚未播完(丢弃, 防两键电平混叠成组合键)。
bool HalGPIO::injectButton(uint8_t buttonIndex, uint8_t repeatCount) {
  if (buttonIndex > BTN_POWER) return false;
  if (_synthActive) return false;
  _synthActive = true;
  _synthButton = buttonIndex;
  _synthPhase = 0;
  _synthHoldLeft = 0;
  _synthRepeatLeft = (repeatCount > 1) ? static_cast<uint8_t>(repeatCount - 1) : 0;  // [2026-10-21] 记录剩余重复次数
  return true;
}

bool HalGPIO::injectButtonHold(uint8_t buttonIndex, uint16_t holdMs) {
  if (buttonIndex > BTN_POWER) return false;
  if (_synthActive) return false;            // 上一次还在播, 丢弃(防两键电平混叠成组合键)
  if (holdMs == 0) return false;            // 0ms 无意义, 走 injectButton 即可
  _synthActive = true;
  _synthButton = buttonIndex;
  _synthPhase = 0;
  _synthHoldLeft = 0;
  _synthPressStart = millis();
  _synthHoldUntil = _synthPressStart + static_cast<unsigned long>(holdMs);
  return true;
}

bool HalGPIO::wasUsbStateChanged() const { return usbStateChanged; }

bool HalGPIO::isPressed(uint8_t buttonIndex) const {
  // 作用: 真实采样电平 || 合成电平(二者按位或, 任一为按下即算按下)
  return inputMgr.isPressed(buttonIndex) || ((_synthLevelMask >> buttonIndex) & 1u);
}

bool HalGPIO::wasPressed(uint8_t buttonIndex) const {
  // 作用: 真实按下沿 || 合成按下沿
  return inputMgr.wasPressed(buttonIndex) || ((_synthPressedMask >> buttonIndex) & 1u);
}

bool HalGPIO::wasAnyPressed() const {
  // 作用: 任一真实键按下 || 存在合成按下沿(用于续期休眠计时)
  return inputMgr.wasAnyPressed() || (_synthPressedMask != 0);
}

bool HalGPIO::wasReleased(uint8_t buttonIndex) const {
  // 作用: 真实松开沿 || 合成松开沿。部分界面(如 VRCodeActivity)只在 wasReleased 上响应,
  //       所以合成键必须把松开沿也补齐, 否则这类界面收不到注入的按键。
  return inputMgr.wasReleased(buttonIndex) || ((_synthReleasedMask >> buttonIndex) & 1u);
}

bool HalGPIO::wasAnyReleased() const {
  // 作用: 任一真实键松开 || 存在合成松开沿
  return inputMgr.wasAnyReleased() || (_synthReleasedMask != 0);
}

unsigned long HalGPIO::getHeldTime() const {
  // 长按(CMD:KEYHOLD)模式: 返回合成键的真实按住时长, 让上层识别为长按。
  // 仅当"本次是长按"(_synthHoldUntil>0)且电平仍按下时才用合成时长; 普通短按(_synthHoldUntil==0)
  // 仍走真实采样(inputMgr), 避免把短按误判成长按(沿用原设计: 合成短按不计入长按)。
  if (_synthActive && _synthHoldUntil > 0 && (_synthLevelMask & (1u << _synthButton))) {
    return millis() - _synthPressStart;
  }
  return inputMgr.getHeldTime();
}

unsigned long HalGPIO::getPowerButtonHeldTime() const { return inputMgr.getPowerButtonHeldTime(); }

bool HalGPIO::hasTouch() const { return inputMgr.hasTouch(); }

bool HalGPIO::wasTouchTap(float& nx, float& ny) const { return inputMgr.wasTouchTap(nx, ny); }

bool HalGPIO::wasTouchDown(float& nx, float& ny) const { return inputMgr.wasTouchPressedAt(nx, ny); }

bool HalGPIO::isTouchTapCandidate(float& nx, float& ny, unsigned long& heldMs) const {
  return inputMgr.isTouchTapCandidate(nx, ny, heldMs);
}

bool HalGPIO::isTouchHeldAt(float& nx, float& ny) const { return inputMgr.isTouchHeldAt(nx, ny); }

unsigned long HalGPIO::lastTouchHeldMs() const { return inputMgr.lastTouchHeldMs(); }

bool HalGPIO::wasSwipe(float& nxStart, float& nyStart, float& nxEnd, float& nyEnd) const {
  return inputMgr.wasSwipe(nxStart, nyStart, nxEnd, nyEnd);
}

bool HalGPIO::wasTouchActivity() const { return inputMgr.wasTouchActivity(); }

// 【作用】读取 InputManager 的一次性触摸按下/松开边沿(为额外 update() 做保存)。
// 【入参】无。【返回值】true = 本帧存在该边沿。
bool HalGPIO::wasTouchPressedEdge() const { return inputMgr.wasTouchPressed(); }
bool HalGPIO::wasTouchReleasedEdge() const { return inputMgr.wasTouchReleased(); }

// 【作用】把保存的边沿写回 InputManager(在额外 update() 之后调用)。
// 【入参】pressedEdge/releasedEdge —— update() 之前读到的 bool 边沿值。
// 【返回值】无。
void HalGPIO::restoreTouchEdges(const bool pressedEdge, const bool releasedEdge) {
  // 作用: InputManager::restoreTouchEdges(...) —— 只重写两个 one-shot 触摸边沿标志,
  //       不动按键边沿(按键已由 update() 重新采样), 也不动触摸电平与坐标。
  inputMgr.restoreTouchEdges(pressedEdge, releasedEdge);
}

void HalGPIO::setSharedConfirmPowerShortPressEmitsPower(const bool enabled) {
  InputManager::setSharedConfirmPowerShortPressEmitsPower(enabled);
}

bool HalGPIO::isXteinkDevice() const {
  return BoardConfig::ACTIVE.board == BoardConfig::Board::XteinkX3 ||
         BoardConfig::ACTIVE.board == BoardConfig::Board::XteinkX4;
}

bool HalGPIO::verifyPowerButtonWakeup(uint16_t requiredDurationMs, bool shortPressAllowed) {
  // Boards without a power button (or M5Paper's latch circuit) cannot verify a
  // hold; treat the wake as valid.
  if (BoardConfig::ACTIVE.input.power < 0) {
    return true;
  }
#if defined(FREEINK_DEVICE_M5PAPER) && FREEINK_DEVICE_M5PAPER
  return true;
#endif
  if (shortPressAllowed) {
    // Fast path - no duration check needed
    return true;
  }
  // TODO: Intermittent edge case remains: a single tap followed by another single tap
  // can still power on the device. Tighten wake debounce/state handling here.

  // Calibrate: subtract boot time already elapsed, assuming button held since boot.
  const unsigned long calibration = millis();
  const unsigned long calibratedDuration = (calibration < requiredDurationMs) ? (requiredDurationMs - calibration) : 1;
  // [诊断 2026-08-04] 打印唤醒校验全过程: 已 boot 毫秒 / 校准后所需按住时长 / 是否在 1s 内检测到按下 /
  // 实测按住时长 / 最终结论。用于定位"需要多按几次"是 boot 内已松手、还是按住时长不足。
  LOG_INF("GPIO", "verifyWakeup enter: bootMs=%lu required=%u calibrated=%lu", calibration, requiredDurationMs, calibratedDuration);

  const auto start = millis();
  inputMgr.update();
  // inputMgr.isPressed() may take up to ~500ms to return correct state
  while (!inputMgr.isPressed(BTN_POWER) && millis() - start < 1000) {
    delay(10);
    inputMgr.update();
  }
  const bool seenPress = inputMgr.isPressed(BTN_POWER);
  LOG_INF("GPIO", "verifyWakeup press-detect: seenPress=%d waitMs=%lu", (int)seenPress, millis() - start);
  if (seenPress) {
    do {
      delay(10);
      inputMgr.update();
    } while (inputMgr.isPressed(BTN_POWER) && inputMgr.getPowerButtonHeldTime() < calibratedDuration);
    const unsigned long held = inputMgr.getPowerButtonHeldTime();
    LOG_INF("GPIO", "verifyWakeup held=%lu calibrated=%lu -> %s", held, calibratedDuration,
            (held < calibratedDuration) ? "REJECT(back to sleep)" : "OK(wake)");
    if (held < calibratedDuration) {
      return false;
    }
  } else {
    LOG_INF("GPIO", "verifyWakeup NO press within 1s -> REJECT(back to sleep)");
    return false;
  }
  return true;
}

bool HalGPIO::isUsbConnected() const {
  if (deviceIsX3()) {
    // X3: infer USB/charging via BQ27220 Current() register (0x0C, signed mA).
    // Positive current means charging.
    for (uint8_t attempt = 0; attempt < 2; ++attempt) {
      int16_t currentMa = 0;
      if (X3GPIO::readBQ27220CurrentMA(&currentMa)) {
        return currentMa > 0;
      }
      delay(2);
    }
    return false;
  }
  if (BoardConfig::ACTIVE.usbDetect < 0) {
    return false;
  }
  return digitalRead(BoardConfig::ACTIVE.usbDetect) == HIGH;
}

HalGPIO::WakeupReason HalGPIO::getWakeupReason() const {
  const auto wakeupCause = esp_sleep_get_wakeup_cause();
  const auto resetReason = esp_reset_reason();

  // [诊断 2026-08-04] 打印原始唤醒原因/复位原因/EXT1 触发脚, 用于确认"重启"到底是电源键唤醒
  // (ESP_SLEEP_WAKEUP_EXT1/GPIO) 还是上电/崩溃(ESP_RST_POWERON/UNKNOWN)。这是判断唤醒失效的关键:
  // 若唤醒是 EXT1 且 ext1Mask 含电源脚 → 真实按键唤醒; 若是 UNDEFINED+POWERON → 多半是悬空误触发。
  uint64_t ext1Mask = 0;
  // C3 不支持 EXT1 深度睡眠唤醒(改用 esp_deep_sleep_enable_gpio_wakeup, 唤醒原因为
  // ESP_SLEEP_WAKEUP_GPIO), 且预编译 C3 核心只声明、未链接 esp_sleep_get_ext1_wakeup_status
  // 的实现(链接期 undefined reference)。故 C3 跳过本调用; S3/E39P1(FREEINK_MCU_C3==0)仍走原逻辑。
#if !FREEINK_MCU_C3
  if (wakeupCause == ESP_SLEEP_WAKEUP_EXT1) {
    ext1Mask = esp_sleep_get_ext1_wakeup_status();
  }
#endif
  LOG_INF("GPIO", "wakeupCause=%d(ESP_SLEEP_WAKEUP_EXT1=%d) resetReason=%d ext1Mask=0x%llx powerPin=%d",
          (int)wakeupCause, (int)ESP_SLEEP_WAKEUP_EXT1, (int)resetReason, ext1Mask,
          (int)BoardConfig::ACTIVE.input.power);

  const bool usbConnected = isUsbConnected();

  if (resetReason == ESP_RST_DEEPSLEEP &&
      (wakeupCause == ESP_SLEEP_WAKEUP_GPIO || wakeupCause == ESP_SLEEP_WAKEUP_EXT1)) {
    return WakeupReason::PowerButton;
  }
  if (wakeupCause == ESP_SLEEP_WAKEUP_UNDEFINED && resetReason == ESP_RST_POWERON && !usbConnected) {
    return WakeupReason::PowerButton;
  }
  if (wakeupCause == ESP_SLEEP_WAKEUP_UNDEFINED && resetReason == ESP_RST_UNKNOWN && usbConnected) {
    return WakeupReason::AfterFlash;
  }
  if (wakeupCause == ESP_SLEEP_WAKEUP_UNDEFINED && resetReason == ESP_RST_POWERON && usbConnected) {
    return WakeupReason::AfterUSBPower;
  }
  return WakeupReason::Other;
}
