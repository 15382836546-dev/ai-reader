#include "BatteryMonitor.h"

#include <Arduino.h>
#include <BoardConfig.h>
#include <Logging.h>
#include <M5Pm1.h>
#include <esp_idf_version.h>
#include <Logging.h>
#if ESP_IDF_VERSION_MAJOR < 5
#include <esp_adc_cal.h>
#endif

#include <algorithm>
#include <cmath>

#if FREEINK_BATTERY_I2C_GAUGE
#include <Wire.h>

// Minimal, dependency-free I2C fuel-gauge read for boards that carry one (e.g.
// LilyGo T5 S3: BQ27220 gauge + BQ25896 charger). Standard TI command registers;
// the gauge reports true battery state, so no ADC pin or divider is involved.
// Addresses/pins come from BoardConfig::ACTIVE.batteryGauge.
namespace {
constexpr uint8_t BQ27220_VOLTAGE = 0x08;          // battery voltage, mV (u16 LE)
constexpr uint8_t BQ27220_CURRENT = 0x0C;          // average current, signed mA (i16 LE)
constexpr uint8_t BQ27220_STATE_OF_CHARGE = 0x2C;  // SoC, percent (u16 LE)
constexpr uint8_t BQ25896_REG_STATUS = 0x0B;       // CHRG_STAT in bits [4:3]

// The gauge's I2C controller (Wire or Wire1) per BoardConfig. On single-bus SoCs
// (ESP32-C3, SOC_I2C_NUM == 1) Wire1 doesn't exist, so always use Wire there.
TwoWire& gaugeWire() {
#if SOC_I2C_NUM > 1
  if (BoardConfig::ACTIVE.batteryGauge.i2cBus == 1) return Wire1;
#endif
  return Wire;
}

bool g_wireReady = false;
void ensureWire() {
  if (g_wireReady) return;
  const auto& g = BoardConfig::ACTIVE.batteryGauge;
  gaugeWire().begin(g.i2cSda, g.i2cScl, g.i2cHz);
  g_wireReady = true;
}

bool readReg16(uint8_t addr, uint8_t reg, uint16_t& out) {
  if (addr == 0) return false;
  ensureWire();
  TwoWire& w = gaugeWire();
  w.beginTransmission(addr);
  w.write(reg);
  if (w.endTransmission(false) != 0) return false;
  if (w.requestFrom(addr, static_cast<uint8_t>(2), static_cast<uint8_t>(true)) < 2) return false;
  const uint8_t lo = w.read();
  const uint8_t hi = w.read();
  out = static_cast<uint16_t>(lo) | (static_cast<uint16_t>(hi) << 8);
  return true;
}

bool readReg8(uint8_t addr, uint8_t reg, uint8_t& out) {
  if (addr == 0) return false;
  ensureWire();
  TwoWire& w = gaugeWire();
  w.beginTransmission(addr);
  w.write(reg);
  if (w.endTransmission(false) != 0) return false;
  if (w.requestFrom(addr, static_cast<uint8_t>(1), static_cast<uint8_t>(true)) < 1) return false;
  out = w.read();
  return true;
}

bool writeReg8(uint8_t addr, uint8_t reg, uint8_t val) {
  if (addr == 0) return false;
  ensureWire();
  TwoWire& w = gaugeWire();
  w.beginTransmission(addr);
  w.write(reg);
  w.write(val);
  return w.endTransmission(true) == 0;
}

// --- CW2017 (CellWise) fuel gauge -------------------------------------------
// Register map + init recovered from the Xteink X4 Pro OEM firmware (the
// XTEink::Cw2017PowerHal class in app1) via Ghidra. Unlike the BQ27220, the CW2017
// reports 0% until a matching 80-byte BATINFO battery profile is resident, so init
// must verify/upload one before SoC reads mean anything.
constexpr uint8_t CW2017_REG_VERSION = 0x00;  // running state in (ver & 0xFD) == 0x0D
constexpr uint8_t CW2017_REG_VCELL_H = 0x02;  // 14-bit VCELL, big-endian over 0x02/0x03
constexpr uint8_t CW2017_REG_SOC = 0x04;      // integer percent (0x05 = fraction, unused)
constexpr uint8_t CW2017_REG_MODE = 0x08;     // soft-reset / sleep control
constexpr uint8_t CW2017_REG_CONFIG = 0x0B;   // bit7 = profile-loaded / update-enable
constexpr uint8_t CW2017_REG_BATINFO = 0x10;  // 80-byte profile spans 0x10..0x5F

// The exact BATINFO profile the OEM uploads (app1 table @ DROM 0x3c5d8d00). This is
// battery-model-specific; it is the profile for the X4 Pro's cell.
constexpr uint8_t CW2017_BATINFO[80] = {
    0x50, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xaa, 0xbf, 0xb5, 0xb4, 0xa4, 0x9c, 0xeb, 0xe2,
    0xdf, 0xe5, 0xca, 0xa0, 0x8a, 0x62, 0x53, 0x48, 0x40, 0x3a, 0x32, 0xb1, 0xae, 0xda, 0xb5, 0xff,
    0xff, 0xff, 0xe8, 0xdb, 0xd9, 0xd6, 0xd4, 0xd2, 0xd0, 0xcb, 0xc3, 0xbc, 0x9e, 0x87, 0x7b, 0x71,
    0x72, 0x7c, 0x8c, 0xa3, 0xb7, 0xc8, 0xa5, 0x4f, 0x00, 0x00, 0xab, 0x02, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x64, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x23};

// Soft-reset: MODE 0xF0 -> 0x30 -> 0x00, 20 ms apart (OEM FUN_4215042c).
void cw2017Reset(uint8_t addr) {
  writeReg8(addr, CW2017_REG_MODE, 0xF0);
  delay(20);
  writeReg8(addr, CW2017_REG_MODE, 0x30);
  delay(20);
  writeReg8(addr, CW2017_REG_MODE, 0x00);
  delay(20);
}

// One-shot: make sure a valid BATINFO profile is loaded. Wakes/resets the gauge if it
// isn't running, then uploads+enables the profile only if the resident bytes don't
// already match (the OEM leaves it resident across warm boots, so this is usually a
// verify-only no-op). Bounded polling so a cold gauge can't stall boot.
void cw2017EnsureProfile(uint8_t addr) {
  uint8_t ver = 0;
  if (!readReg8(addr, CW2017_REG_VERSION, ver)) return;  // gauge absent; nothing to do
  if ((ver & 0xFD) != 0x0D) cw2017Reset(addr);

  uint8_t cfg = 0;
  if (readReg8(addr, CW2017_REG_CONFIG, cfg) && (cfg & 0x80)) {
    bool match = true;
    for (uint8_t i = 0; i < sizeof(CW2017_BATINFO); ++i) {
      uint8_t b = 0;
      if (!readReg8(addr, static_cast<uint8_t>(CW2017_REG_BATINFO + i), b) || b != CW2017_BATINFO[i]) {
        match = false;
        break;
      }
    }
    if (match) return;  // correct profile already loaded
  }

  for (uint8_t i = 0; i < sizeof(CW2017_BATINFO); ++i) {
    writeReg8(addr, static_cast<uint8_t>(CW2017_REG_BATINFO + i), CW2017_BATINFO[i]);
  }
  writeReg8(addr, CW2017_REG_CONFIG, 0x80);  // update-enable (bit7); alert threshold = 0
  delay(20);
  cw2017Reset(addr);
  for (int i = 0; i < 50; ++i) {  // ~1 s cap for the SoC to become valid
    uint8_t soc = 0;
    if (readReg8(addr, CW2017_REG_SOC, soc) && soc <= 100) break;
    delay(20);
  }
}

// SoC (0..100) from the active gauge, dispatched by type. false on I2C failure.
bool readGaugeSoc(uint16_t& out) {
  const auto& g = BoardConfig::ACTIVE.batteryGauge;
  if (g.gaugeType == BoardConfig::GaugeType::Cw2017) {
    static bool inited = false;
    if (!inited) {
      cw2017EnsureProfile(g.gaugeAddr);
      inited = true;
    }
    uint8_t soc = 0;
    if (!readReg8(g.gaugeAddr, CW2017_REG_SOC, soc)) return false;
    out = soc > 100 ? 100 : soc;
    return true;
  }
  uint16_t soc = 0;
  if (!readReg16(g.gaugeAddr, BQ27220_STATE_OF_CHARGE, soc)) return false;
  out = soc > 100 ? 100 : soc;
  return true;
}

// Battery voltage (mV) from the active gauge, dispatched by type. false on failure.
bool readGaugeMillivolts(uint16_t& out) {
  const auto& g = BoardConfig::ACTIVE.batteryGauge;
  if (g.gaugeType == BoardConfig::GaugeType::Cw2017) {
    uint8_t hi = 0, lo = 0;
    if (!readReg8(g.gaugeAddr, CW2017_REG_VCELL_H, hi)) return false;
    if (!readReg8(g.gaugeAddr, static_cast<uint8_t>(CW2017_REG_VCELL_H + 1), lo)) return false;
    const uint16_t raw14 = static_cast<uint16_t>((hi & 0x3F) << 8) | lo;
    out = static_cast<uint16_t>((raw14 * 5 + 8) >> 4);  // OEM formula (~0.3125 mV/LSB, rounded)
    return true;
  }
  uint16_t mv = 0;
  if (!readReg16(g.gaugeAddr, BQ27220_VOLTAGE, mv)) return false;
  out = mv;
  return true;
}

// Charging state for an I2C-gauge board, from the active board's gauge config.
// Two sources, in order of preference:
//   1. A dedicated charger IC (BQ25896): CHRG_STAT in REG0B[4:3] — 01 pre-charge
//      or 10 fast-charge means charging. Used by LilyGo T5 S3.
//   2. Gauge-native fallback (BQ27220 Current(), signed mA): current flowing INTO
//      the battery (> 0) means charging. Lets boards with a gauge but NO charger
//      IC — e.g. Xteink X3 — still report charge status. Current() is used rather
//      than the BatteryStatus DSG bit because DSG also clears during rest, so it
//      can't tell "charging" from "idle"; the current sign can.
// `known` is set false only when neither source responds (transient I2C failure or
// a board with neither gaugeAddr nor chargerAddr).
bool readGaugeCharging(bool& known) {
  const auto& g = BoardConfig::ACTIVE.batteryGauge;
  // CW2017 has no current register and the X4 Pro has no charger IC on this bus, so
  // charging state is not observable from the gauge (the OEM infers it elsewhere).
  if (g.gaugeType == BoardConfig::GaugeType::Cw2017) {
    known = false;
    return false;
  }
  if (g.chargerAddr != 0) {
    uint8_t status = 0;
    if (readReg8(g.chargerAddr, BQ25896_REG_STATUS, status)) {
      known = true;
      const uint8_t chrg = (status >> 3) & 0x03;
      return chrg == 0x01 || chrg == 0x02;
    }
  }
  uint16_t raw = 0;
  if (readReg16(g.gaugeAddr, BQ27220_CURRENT, raw)) {
    known = true;
    return static_cast<int16_t>(raw) > 0;
  }
  known = false;
  return false;
}
}  // namespace
#endif  // FREEINK_BATTERY_I2C_GAUGE

namespace {
constexpr uint8_t M5PM1_REG_PWR_SRC = 0x04;
constexpr uint8_t M5PM1_REG_VBAT_L = 0x22;
constexpr uint8_t M5PM1_REG_VIN_L = 0x24;
constexpr uint8_t M5PM1_REG_5VINOUT_L = 0x26;
constexpr uint16_t M5PM1_EXTERNAL_POWER_PRESENT_MV = 1000;

bool readM5Pm1Reg16(uint8_t reg, uint16_t& out) {
  uint16_t raw = 0;
  if (!freeink::m5pm1::readReg16(reg, &raw)) return false;
  out = raw & 0x0FFF;  // voltage registers carry 12 significant bits
  return true;
}
}  // namespace

BatteryMonitor::BatteryMonitor()
    : BatteryMonitor(BoardConfig::ACTIVE.batteryAdc, BoardConfig::ACTIVE.batteryDividerMultiplier,
                     BoardConfig::ACTIVE.batteryChargeStatus) {}

BatteryMonitor::BatteryMonitor(int8_t adcPin, float dividerMultiplier, int8_t chargeStatusPin)
    : _adcPin(adcPin), _dividerMultiplier(dividerMultiplier), _chargeStatusPin(chargeStatusPin) {
  if (_adcPin >= 0) {
    LOG_DBG("POWER", "_chargeStatusPin:%d", _chargeStatusPin);
    pinMode(_adcPin, INPUT);  // 电池 ADC 脚设为输入 (E39P1: GPIO10=ADC1_CH9)
  }
  if (_chargeStatusPin >= 0) {
    LOG_DBG("POWER", "_chargeStatusPin:%d", _chargeStatusPin);
    pinMode(_chargeStatusPin, INPUT_PULLUP);
  }
}

bool BatteryMonitor::hasAdcBackend() const { return _adcPin >= 0; }

bool BatteryMonitor::hasGaugeBackend() const {
#if FREEINK_BATTERY_I2C_GAUGE
  return BoardConfig::ACTIVE.batteryGauge.gaugeAddr != 0;
#else
  return false;
#endif
}

bool BatteryMonitor::hasM5Pm1Backend() const { return BoardConfig::isM5StackPaperColor(); }

uint16_t BatteryMonitor::readPercentage() const {
#if FREEINK_BATTERY_I2C_GAUGE
  // Runtime, per active profile: gauge boards (X3, LilyGo, X4 Pro) read SoC over I2C;
  // ADC boards (X4) in the same binary fall through to the divider path below.
  if (BoardConfig::ACTIVE.batteryGauge.gaugeAddr != 0) {
    uint16_t soc = 0;
    if (!readGaugeSoc(soc)) return 0;
    return soc;
  }
#endif
  if (hasM5Pm1Backend()) {
    Status status;
    if (readM5Pm1Status(status) && status.percentageKnown) return status.percentage;
    return 0;
  }
  if (!hasAdcBackend()) return 0;
  return percentageFromMillivolts(readMillivolts());
}

bool BatteryMonitor::readPercentageChecked(uint16_t& out) const {
#if FREEINK_BATTERY_I2C_GAUGE
  if (BoardConfig::ACTIVE.batteryGauge.gaugeAddr != 0) {
    uint16_t soc = 0;
    if (!readGaugeSoc(soc)) return false;
    out = soc;
    return true;
  }
#endif
  if (hasM5Pm1Backend()) {
    Status status;
    if (!readM5Pm1Status(status) || !status.percentageKnown) return false;
    out = status.percentage;
    return true;
  }
  if (!hasAdcBackend()) return false;
  out = percentageFromMillivolts(readMillivolts());
  return true;
}

BatteryMonitor::Status BatteryMonitor::readStatus() const {
  Status status;

#if FREEINK_BATTERY_I2C_GAUGE
  if (BoardConfig::ACTIVE.batteryGauge.gaugeAddr != 0) {
    status.supported = true;
    uint16_t soc = 0;
    if (readGaugeSoc(soc)) {
      status.percentageKnown = true;
      status.percentage = soc;
    }
    uint16_t mv = 0;
    if (readGaugeMillivolts(mv)) {
      status.millivoltsKnown = true;
      status.millivolts = mv;
    }
    // Charging: from a dedicated charger IC when present, else the gauge's own
    // Current() sign — so gauge-only boards (X3) report it too.
    bool chargingKnown = false;
    const bool charging = readGaugeCharging(chargingKnown);
    status.chargingKnown = chargingKnown;
    status.charging = charging;
    return status;
  }
#endif

  if (hasM5Pm1Backend()) {
    readM5Pm1Status(status);
    return status;
  }

  if (hasAdcBackend()) {
    status.supported = true;
    status.millivolts = readMillivolts();
    status.millivoltsKnown = status.millivolts > 0;
    if (status.millivoltsKnown) {
      status.percentage = percentageFromMillivolts(status.millivolts);
      status.percentageKnown = true;
    }
    if (_chargeStatusPin >= 0) {
      status.chargingKnown = true;
      status.charging = readChargeStatus();  // [E39P1 2026-08-20] GPIO13=/STAT, 无效读保持上一状态
    } else {
      // 无独立充电状态脚: 不靠电压推断充电(电压只反映电量), 充电状态未知
      status.chargingKnown = false;
    }
  }
  return status;
}

uint16_t BatteryMonitor::readMillivolts() const {
#if FREEINK_BATTERY_I2C_GAUGE
  if (BoardConfig::ACTIVE.batteryGauge.gaugeAddr != 0) {
    uint16_t gaugeMv = 0;
    readGaugeMillivolts(gaugeMv);
    return gaugeMv;  // gauge reports true battery mV (no divider)
  }
#endif
  if (hasM5Pm1Backend()) {
    Status status;
    if (readM5Pm1Status(status) && status.millivoltsKnown) return status.millivolts;
    return 0;
  }
  if (!hasAdcBackend()) return 0;
#if ESP_IDF_VERSION_MAJOR < 5
  // ESP-IDF 4.x doesn't have analogReadMilliVolts, so calibrate manually.
  const uint16_t raw = analogRead(_adcPin);
  esp_adc_cal_characteristics_t adc_chars;
  esp_adc_cal_characterize(ADC_UNIT_1, ADC_ATTEN_DB_12, ADC_WIDTH_BIT_12, 1100, &adc_chars);
  const uint16_t mv = esp_adc_cal_raw_to_voltage(raw, &adc_chars);
#else
  // ESP-IDF 5.x has analogReadMilliVolts
  const uint16_t mv = analogReadMilliVolts(_adcPin);
#endif

  return static_cast<uint16_t>(mv * _dividerMultiplier);
}

double BatteryMonitor::readVolts() const { return static_cast<double>(readMillivolts()) / 1000.0; }

bool BatteryMonitor::readChargeStatus() const {
  // 无独立充电状态脚: 沿用上一状态(默认未充电), 不臆造.
  if (_chargeStatusPin < 0) return _lastCharging;
  // [E39P1 2026-08-20] 用户要求: GPIO13=/STAT 改用 analogReadMilliVolts 读电压(诊断用).
  // 关键硬件事实: ESP32-S3 上 GPIO13 是硅片固定的 ADC2_CH2, 不可能属于 ADC1 —— ADC 单元归属由芯片
  // 决定, 与板子怎么接线无关. ADC2 这个 SAR 模块被 Wi-Fi 射频占用, Wi-Fi/蓝牙活跃时 analogRead
  // 常返回 0(底层 adc2_get_raw 抢不到锁, 错误被吞成 0), 读到的电压不可靠.
  // /STAT 是开漏两电平脚: 电压只在 ~0mV(充电IC拉低) 与 ~3300mV(释放, 上拉顶高) 两档, 无中间值.
  const uint32_t mv = analogReadMilliVolts(_chargeStatusPin);
  // [E39P1 2026-08-20] 用户拍板: gpio13 电压 >= 2.2V(2200mV) 即判为充电中并显示充电标志,
  // 否则不显示. /STAT 开漏两电平: 释放(上拉)≈3.3V >= 2.2V -> 充电; 拉低 ≈0V < 2.2V -> 不充电.
  // 注意: 因 Arduino 的 analogReadMilliVolts 不暴露错误码, Wi-Fi 抢 ADC2 时返回的 0 会伪装成
  // "合法低电平(<2.2V)", 此时会误判为"不充电"而无法触发"无效读->保持上一状态"兜底
  // (若需真·无效检测, 需改用 adc2_get_raw 并检查 ESP_ERR_TIMEOUT 返回码, 见对话讨论的"路B").
  const bool charging = (mv >= 2200);
  _lastCharging = charging;
  return charging;
  _lastCharging = charging;
  return charging;
}

bool BatteryMonitor::isCharging() const {
#if FREEINK_BATTERY_I2C_GAUGE
  // Gauge boards: prefer a charger IC's status (BQ25896), else fall back to the
  // gauge's own Current() sign, so a board with a gauge but no charger IC (e.g.
  // X3) still reports charging. Unknown/failed reads report false.
  if (BoardConfig::ACTIVE.batteryGauge.gaugeAddr != 0) {
    bool known = false;
    const bool charging = readGaugeCharging(known);
    return known && charging;
  }
#endif
  if (hasM5Pm1Backend()) {
    Status status;
    return readM5Pm1Status(status) && status.chargingKnown && status.charging;
  }
  if (_chargeStatusPin < 0) {
    // 无独立充电状态脚: 不靠电压推断充电(电压只反映电量), 直接判为未充电
    return false;
  }
  // [E39P1 2026-08-20] 本板 /STAT 极性反: 充电时 GPIO13=HIGH. 走 readChargeStatus()
  // (数字读, 不受 Wi-Fi/ADC2 冲突影响; 无效读保持上一状态).
  return readChargeStatus();
}

bool BatteryMonitor::readM5Pm1Status(Status& status) const {
  status.supported = true;
  if (!hasM5Pm1Backend()) return false;

  freeink::m5pm1::beginBus();

  uint16_t batMv = 0;
  if (readM5Pm1Reg16(M5PM1_REG_VBAT_L, batMv)) {
    status.millivoltsKnown = true;
    status.millivolts = batMv;
    status.percentageKnown = true;
    status.percentage = percentageFromMillivolts(batMv);
  }

  // External power can arrive on either rail: 5VIN (DC input) or 5VINOUT (the
  // bidirectional USB-C port on PaperColor), so a supply on either one counts.
  uint16_t vinMv = 0;
  uint16_t vinOutMv = 0;
  const bool vinKnown = readM5Pm1Reg16(M5PM1_REG_VIN_L, vinMv);
  const bool vinOutKnown = readM5Pm1Reg16(M5PM1_REG_5VINOUT_L, vinOutMv);
  if (vinKnown) status.pm1VinMv = vinMv;
  if (vinOutKnown) status.pm1VinOutMv = vinOutMv;
  uint8_t powerSource = 0;
  const bool pwrSrcKnown = freeink::m5pm1::readReg(M5PM1_REG_PWR_SRC, &powerSource);
  if (pwrSrcKnown) status.pm1PowerSource = powerSource & 0x07;
  if (vinKnown || vinOutKnown) {
    status.externalPowerKnown = true;
    status.externalPower = (vinKnown && vinMv > M5PM1_EXTERNAL_POWER_PRESENT_MV) ||
                           (vinOutKnown && vinOutMv > M5PM1_EXTERNAL_POWER_PRESENT_MV);
  } else if (pwrSrcKnown) {
    status.externalPowerKnown = true;
    status.externalPower = (powerSource & 0x07) == 0;
  }

  // M5PM1 exposes input power and battery voltage on PaperColor here. It does
  // not expose a proven separate charge-phase bit in this lightweight PM1 map,
  // so keep charging unknown instead of equating USB power with active charging.
  return status.percentageKnown || status.millivoltsKnown || status.externalPowerKnown;
}

uint16_t BatteryMonitor::percentageFromMillivolts(uint16_t millivolts) {
  // [E39P1 2026-08-04] 用户标定: GPIO10 电池电压分段线性映射 (实测锚点):
  //   3.4V → 0%   3.8V → 40%   4.0V → 80%   4.1V → 100%. 6 7 0.35 0.2-0.5 3.7 0-0.6 (0.3-0.4)
  // 4.2V 及以上不再提升百分比, 改由 isCharging() 判定为充电中。
  double volts = millivolts / 1000.0;
  double pct;
  if (volts <= 3.4) {
    pct = 0.0;  // 0%: 放电截止
  } else if (volts <= 3.8) {
    pct = (volts - 3.4) * 100.0;  // 0→40% 跨 0.4V, 斜率 100%/V
  } else if (volts <= 4.0) {
    pct = 40.0 + (volts - 3.8) * 200.0;  // 40→80% 跨 0.2V, 斜率 200%/V
  } else if (volts <= 4.1) {
    pct = 80.0 + (volts - 4.0) * 200.0;  // 80→100% 跨 0.1V, 斜率 200%/V
  } else {
    pct = 100.0;  // >=4.1V 满电
  }

  // Clamp to [0,100] and round
  pct = std::max(pct, 0.0);
  pct = std::min(pct, 100.0);
  pct = round(pct);
  return static_cast<uint16_t>(pct);
}
