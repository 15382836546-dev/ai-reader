#include "HalPowerManager.h"

#include <BoardConfig.h>
#include <Logging.h>
#include <PowerManager.h>
#include <WiFi.h>
#include <esp_sleep.h>
#include <soc/soc_caps.h>

#include <cassert>

#include "HalGPIO.h"

// [2026-08-20] 电池离线收集器(实现见 main.cpp, 由 CMD:BATSTART/STOP 控制采集)
extern void batLogRecord(float v, uint16_t pct, int g13);

// [2026-08-20] 目标 CPU 频率(MHz)。ESP32-S3 运行时 setCpuFrequencyMhz 仅支持 240/160/80/40/20 五档(无 120)。
//   实测降频档(80/160)下断屏唤醒不稳定(丢键/延迟), 用户拍板改回默认满速 240MHz 保响应; 本常量保留作日后
//   降频试验入口, 想试省电改 160/80 只改这一处。
static constexpr int kTargetCpuMhz = 240;

HalPowerManager powerManager;  // Singleton instance

void HalPowerManager::begin() {
  if (BoardConfig::ACTIVE.batteryAdc >= 0) {
    pinMode(BoardConfig::ACTIVE.batteryAdc, INPUT);
  }
  normalFreq = getCpuFrequencyMhz();
  modeMutex = xSemaphoreCreateMutex();
  assert(modeMutex != nullptr);
}

void HalPowerManager::setPowerSaving(bool enabled) {
  // [2026-08-20] 固定 kTargetCpuMhz(默认 240MHz 满速) 运行, 不再做 240↔低频 动态切换:
  //   不再做 240↔低频 动态切换: 2026-08-15 曾实现 enabled?80(实际用 10MHz 过低档):240 动态切频, 切到 10MHz 过低档引发
  //   Flash/SPI 时钟竞态致主循环冻结。全程固定目标频率既省电又彻底规避切频竞态; 本函数仅保留 isLowPower 标志簿记语义。
  //   注: sdkconfig 路线对 CPU 频率无效 —— PlatformIO Arduino-ESP32 用预编译 framework-arduinoespressif32-libs,
  //       CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ=240 已烤死在预编译 .a 库的 sdkconfig.h 里, 项目级 sdkconfig 无法覆盖,
  //       故只能用运行时 setCpuFrequencyMhz(kTargetCpuMhz) 钉频(改频率只需改下方 kTargetCpuMhz 常量)。
  if (normalFreq <= 0) {
    return;  // invalid state
  }

  auto wifiMode = WiFi.getMode();
  if (wifiMode != WIFI_MODE_NULL) {
    // Wifi is active: 仅簿记语义不进低功耗(频率仍钉 kTargetCpuMhz, 对 Wi-Fi 安全), 不强制改动
    enabled = false;
  }

  // 频率: 仅在当前非目标频率时才切(已在目标则 no-op, 杜绝无谓切频竞态); 目标频率见 kTargetCpuMhz。
  if (getCpuFrequencyMhz() != kTargetCpuMhz) {
    setCpuFrequencyMhz(kTargetCpuMhz);
  }

  // Note: We don't use mutex here to avoid too much overhead,
  // it's not very important if we read a slightly stale value for currentLockMode
  const LockMode mode = currentLockMode;

  if (mode == None && enabled && !isLowPower) {
    isLowPower = true;
  } else if ((!enabled || mode != None) && isLowPower) {
    isLowPower = false;
  }

  // Otherwise, no change needed
}

void HalPowerManager::startDeepSleep(HalGPIO& gpio) const {
#ifdef ENABLE_SERIAL_LOG
  // Tear down the USB CDC so the host sees a clean disconnect and the peripheral
  // doesn't hold power domains that interfere with USB-powered GPIO wake.
  // logSerial is the raw CDC reference (HWCDC in HW-CDC mode, USBCDC in
  // TinyUSB/OTG mode); Serial is the MySerialImpl proxy (which doesn't expose end()).
  // end() exists on both HWCDC and USBCDC, so this is mode-agnostic.
  logSerial.end();
#endif

#if !SOC_PM_SUPPORT_EXT1_WAKEUP
  if (gpio.isXteinkDevice() && !gpio.deviceIsX3()) {
    // X4 GPIO13 is connected to the battery latch MOSFET. Keeping it low powers
    // the MCU off on battery, while the SDK wake source still handles USB power.
    constexpr gpio_num_t GPIO_SPIWP = GPIO_NUM_13;
    gpio_set_direction(GPIO_SPIWP, GPIO_MODE_OUTPUT);
    gpio_set_level(GPIO_SPIWP, 0);
    gpio_hold_en(GPIO_SPIWP);
  }
#endif

  // Cut the gated peripheral rails (touch/SD/EPD on boards like the Sticky) and
  // hold the enables off through deep sleep — otherwise the GT911 and SD card
  // stay powered all through "off" and drain the battery. No-op on boards with
  // no switched rails (X4/X3). Trade-off: no touch-to-wake; wake is the power
  // button. Must run after display.deepSleep() so the panel controller gets its
  // deep-sleep command while its rail is still up (enterDeepSleep() in main.cpp
  // guarantees that ordering).
  freeink::PowerManager::powerDownRailsForSleep();

  // Waits for the power button to be physically released (so holding it doesn't
  // immediately wake the device again), then arms the wake source and sleeps.
  freeink::PowerManager::deepSleepUntilPowerButton();
}

uint16_t HalPowerManager::getBatteryPercentage() const {
  static const BatteryMonitor battery;
  if (BoardConfig::ACTIVE.batteryGauge.gaugeAddr != 0) {
    const unsigned long now = millis();
    if (_batteryLastPollMs != 0 && (now - _batteryLastPollMs) < BATTERY_POLL_MS) {
      return _batteryCachedPercent;
    }

    _batteryLastPollMs = now;
    uint16_t percent = 0;
    if (!battery.readPercentageChecked(percent)) {
      return _batteryCachedPercent;
    }
    _batteryCachedPercent = percent;
    return _batteryCachedPercent;
  }

  // [E39P1 2026-08-04] ADC/电压路径: 读取原始电压与百分比, 周期性输出调试日志
  const uint16_t rawPercent = battery.readPercentage();
  const double volts = battery.readVolts();
  const unsigned long now = millis();
  if (now - _batteryLastLogMs >= 2000) {  // 每 2s 输出一次电池电压, 避免刷屏
    _batteryLastLogMs = now;
    // [2026-08-20] 充电诊断: 直接读 batteryChargeStatus 脚(GPIO13)原始电平, 与 charging 判定对照。
    //   插拔充电线时若 gpio13 始终=1 不变 → 该脚未接 /STAT(或极性反), 即 charging 恒为 0 的根因。
    LOG_DBG("BAT", "voltage=%.2fV rawPct=%u charging=%d gpio13=%.2fV", volts, rawPercent,
            battery.isCharging() ? 1 : 0, analogReadMilliVolts(13) / 1000.0f);
    batLogRecord(volts, rawPercent, (int)(analogReadMilliVolts(13)));  // [2026-08-20] 离线收集器: 改记 gpio13 电压(mV), 累积进 NVS(CMD:BATSTOP 打印)
  }

  // smooth the battery %.
  if (_batteryCachedPercent == 0) {
    _batteryCachedPercent = 10 * rawPercent;
  } else {
    _batteryCachedPercent = (_batteryCachedPercent * 9 + rawPercent * 10) / 10;
  }
  return _batteryCachedPercent / 10;
}

uint16_t HalPowerManager::getBatteryMillivolts() const {
  // [2026-10-30] 新增: 直接返回电池电压(mV), 供 main.cpp 按电压阈值(3.7V)判定低电量。
  //   内部 BatteryMonitor::readMillivolts() 已按板型自动选 I2C 电量计 / M5 PM1 / ADC 分压路径, 无需在此分支。
  static const BatteryMonitor battery;
  return battery.readMillivolts();
}

bool HalPowerManager::isBatteryCharging() const {
  // [2026-08-05] 充电状态 100% 由硬件脚判定, 删除"电压>=4.2V 推断充电"的旧逻辑:
  //   1) USB 检测脚(如有): E39P1 无, isUsbConnected() 恒 false, 跳过
  //   2) 电池充电状态脚 batteryChargeStatus(本板 GPIO13, 接充电 IC /STAT, 高电平=充电中; [2026-08-20] 实测极性反, 改为 HIGH 判定)
  if (gpio.isUsbConnected()) return true;
  static const BatteryMonitor battery;
  return battery.isCharging();   // 仅由充电状态脚(GPIO13)电平判定, 不再用电压推断
}

HalPowerManager::Lock::Lock() {
  xSemaphoreTake(powerManager.modeMutex, portMAX_DELAY);
  // Current limitation: only one lock at a time
  if (powerManager.currentLockMode != None) {
    LOG_ERR("PWR", "Lock already held, ignore");
    valid = false;
  } else {
    powerManager.currentLockMode = NormalSpeed;
    valid = true;
  }
  xSemaphoreGive(powerManager.modeMutex);
  if (valid) {
    // Immediately restore normal CPU frequency if currently in low-power mode
    powerManager.setPowerSaving(false);
  }
}

HalPowerManager::Lock::~Lock() {
  xSemaphoreTake(powerManager.modeMutex, portMAX_DELAY);
  if (valid) {
    powerManager.currentLockMode = None;
  }
  xSemaphoreGive(powerManager.modeMutex);
}
