#include "EpdBus.h"

#include <driver/gpio.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

namespace freeink {

// ── ISR-driven waveform-completion notification ──────────────────────────────
// A single binary semaphore, shared between the BUSY-pin GPIO ISR and
// waitRefreshComplete(). The ISR is attached only for the duration of one
// refresh wait (and only after the waveform is confirmed running), so it fires
// on the real completion edge, not on the idle->busy transition or SPI noise.
// File-static so the plain-C ISR can reach it; only one panel is ever active at
// a time, so a single instance is safe. DRAM_ATTR keeps it out of flash for the
// IRAM_ATTR ISR. Ported from the CrossPoint community-sdk EInkDisplay.
static DRAM_ATTR SemaphoreHandle_t s_epdRefreshDone = nullptr;

static void IRAM_ATTR epdBusyIsr() {
  if (!s_epdRefreshDone) return;
  BaseType_t woken = pdFALSE;
  xSemaphoreGiveFromISR(s_epdRefreshDone, &woken);
  if (woken) portYIELD_FROM_ISR();
}

void EpdBus::begin(const EpdPins& pins, uint32_t spiHz, BusyPolarity busy, int8_t spiMiso, int8_t coCs,
                   uint8_t spiMode) {
  _pins = pins;
  _spiHz = spiHz;
  _busy = busy;
  _coCs = coCs;
  // [对齐 e39p1 2026-08-01] spiMode 由调用方驱动传入：SSD1680/E39P1 走 mode 3
  // (CPOL=1/CPHA=1)，与 e39p1 参考固件 initSpi() 的 `d.mode = 3` 一致；其余面板
  // 默认 0 (SPI_MODE0)，不受 E39P1 改动影响。
  _spi = SPISettings(spiHz, MSBFIRST, spiMode);

  // [2026-11-27] 开机打印实际生效的 EPD SPI 时钟: 此前日志里没有任何一处直接暴露 spiHz,
  //   认证 env(e39p1_auth, 10MHz) 与正式 env(e39p1, 20MHz) 无法靠日志区分降频是否生效。
  //   仅 [env:e39p1_auth] 经 -DE39P1_AUTH_SPI_LOG=1 打开(platformio.ini), 其余 env 不定义
  //   该宏 → 本行整体不编译, 零开销。纯日志, 不碰任何时序。
#ifdef E39P1_AUTH_SPI_LOG
  Serial.printf("[%lu] [EPD] SPI clock = %u Hz (mode %u)\n", millis(), (unsigned)spiHz, (unsigned)spiMode);
#endif

  // One-shot semaphore backing waitRefreshComplete()'s ISR wait (created once).
  if (!s_epdRefreshDone) s_epdRefreshDone = xSemaphoreCreateBinary();

  // Power the EPD rail first (boards that gate it, e.g. Sticky's EP_PWR_EN), so the
  // panel is alive before SPI bring-up and the reset pulse. No-op when unassigned.
  // gpio_hold_dis first: PowerManager::powerDownRailsForSleep() holds this pin LOW
  // for deep sleep, and the hold survives the wake reset — without releasing it,
  // the HIGH write silently bounces off the latch and the rail stays off.
  if (pins.powerEnable >= 0) {
    gpio_hold_dis(static_cast<gpio_num_t>(pins.powerEnable));
    // [2026-11-07 用户指令] pinMode 模式收进变量, 模式值随 P3a-before log 无条件输出(不区分 env)。
    //   mode 取值(esp32-hal-gpio.h): OUTPUT=0x03(十进制 3)=推挽 / OUTPUT_OPEN_DRAIN=0x13(十进制 19)=开漏。
    uint8_t pwrEnMode = OUTPUT;                    // 默认推挽: HIGH 主动供流, LOW 主动灌流
#ifdef GPIO12_OPEN_DRAIN
    // [2026-11-07 诊断] GPIO12_OPEN_DRAIN(仅 e39p1_uart0): 开漏输出 —— 写 HIGH 仅释放引脚(高阻,
    //   电平靠外部上拉, 板上若无上拉则浮空≈0), 写 LOW 仍为硬拉。推挽与开漏的区别见当轮对话。
    pwrEnMode = OUTPUT_OPEN_DRAIN;
#endif
    pinMode(pins.powerEnable, pwrEnMode);
    // [BPWR 2026-11-07] P3a 诊断打点: GPIO12 拉高"前/后"各打一行, 带 digitalRead 实时电平。
    //   [2026-11-07 用户指令] 本行含 pinMode 模式, 不区分 env, 所有固件都输出。
    //   预期: before level=0 (pinMode 后输出寄存器默认 0) → 拉高后 level=1 (推挽下生效)。
    //   若 before=1 → 上电默认态异常; 若拉高后 level=0 → 写高失败(开漏浮空/被 hold/外部钳住)。
    //   (BOOTPWR_FORCE_GPIO12_LOW 实验宏已撤, 此处恢复无条件拉高。)
    Serial.printf("[BPWR] t=%lums P3a-before-GPIO12 pin=%d mode=%u(%s) level=%d\n",
                  (unsigned long)millis(), pins.powerEnable, pwrEnMode,
                  pwrEnMode == OUTPUT_OPEN_DRAIN ? "open-drain" : "push-pull",
                  (int)digitalRead(pins.powerEnable));
#ifdef GPIO12_PULSE_BOOT
    // [2026-11-09 用户指令] 循环拉高 50 次, 每次间隔 2ms(delay(2)), 循环内**不做拉低**
    //   (撤销 11-07 的 "HIGH 300ms + LOW 50ms" 版本)。循环结束停留 HIGH, 面板正常供电。
    //   注意: GPIO12 已高再写高电气上无新效果(无新上升沿), 本版本质 = 持续 HIGH ≈100ms,
    //   总耗时 50×2ms; log 降频 —— 每拍 printf 约 4.3ms 串口时间(115200, ~50B) 会破坏
    //   2ms 间隔, 故仅进循环前 / 每 10 拍 / 结束各打一行。
    Serial.printf("[BPWR] t=%lums P3a-pulse-loop begin (50x HIGH, interval 2ms)\n",
                  (unsigned long)millis());
    int pulse = 0;
    while (pulse < 50) {
      digitalWrite(pins.powerEnable, HIGH);        // 作用: 推挽拉高使能脚, 面板电源轨上电
      if ((pulse + 1) % 10 == 0) {                 // 每 10 拍打一行, 避免串口阻塞拉长间隔
        Serial.printf("[BPWR] t=%lums P3a-pulse %d/50 HIGH level=%d\n",
                      (unsigned long)millis(), pulse + 1,
                      (int)digitalRead(pins.powerEnable));
      }
      delay(2);                                    // 作用: 每次拉高之间间隔 2ms
      ++pulse;
    }
    Serial.printf("[BPWR] t=%lums P3a-pulse-loop done (50 raises) level=%d\n",
                  (unsigned long)millis(), (int)digitalRead(pins.powerEnable));
#else
    digitalWrite(pins.powerEnable, HIGH);
    Serial.printf("[BPWR] t=%lums P3a-after-GPIO12-HIGH level=%d\n",
                  (unsigned long)millis(), (int)digitalRead(pins.powerEnable));
    delay(100);
#endif
  }

  SPI.begin(pins.sclk, spiMiso, pins.mosi, pins.cs);

  pinMode(pins.cs, OUTPUT);
  pinMode(pins.dc, OUTPUT);
  pinMode(pins.rst, OUTPUT);
  pinMode(pins.busy, busy == BusyPolarity::ActiveLow ? INPUT_PULLUP : INPUT);
  if (_coCs >= 0) {
    pinMode(_coCs, OUTPUT);
    digitalWrite(_coCs, HIGH);
  }
  digitalWrite(pins.cs, HIGH);
  digitalWrite(pins.dc, HIGH);
}

void EpdBus::reset(uint16_t extraSettleMs) {
  digitalWrite(_pins.rst, HIGH);
  delay(20);
  digitalWrite(_pins.rst, LOW);
  delay(2);
  digitalWrite(_pins.rst, HIGH);
  delay(20);
  if (extraSettleMs) {
    delay(extraSettleMs);
  }
}

void EpdBus::cmd(uint8_t c) {
  SPI.beginTransaction(_spi);
  digitalWrite(_pins.dc, LOW);
  digitalWrite(_pins.cs, LOW);
  SPI.transfer(c);
  digitalWrite(_pins.cs, HIGH);
  SPI.endTransaction();
}

void EpdBus::data(uint8_t d) {
  SPI.beginTransaction(_spi);
  digitalWrite(_pins.dc, HIGH);
  digitalWrite(_pins.cs, LOW);
  SPI.transfer(d);
  digitalWrite(_pins.cs, HIGH);
  SPI.endTransaction();
}

void EpdBus::data(const uint8_t* d, uint16_t len) {
  SPI.beginTransaction(_spi);
  digitalWrite(_pins.dc, HIGH);
  digitalWrite(_pins.cs, LOW);
  SPI.writeBytes(d, len);
  digitalWrite(_pins.cs, HIGH);
  SPI.endTransaction();
}

void EpdBus::cmdData(uint8_t c, const uint8_t* d, uint16_t len) {
  SPI.beginTransaction(_spi);
  digitalWrite(_pins.cs, LOW);
  digitalWrite(_pins.dc, LOW);
  SPI.transfer(c);
  if (len > 0 && d != nullptr) {
    digitalWrite(_pins.dc, HIGH);
    SPI.writeBytes(d, len);
  }
  digitalWrite(_pins.cs, HIGH);
  SPI.endTransaction();
}

void EpdBus::cmdData2(uint8_t c, uint8_t d0, uint8_t d1) {
  const uint8_t d[2] = {d0, d1};
  cmdData(c, d, 2);
}

void EpdBus::beginTxn() {
  if (_coCs >= 0) {
    digitalWrite(_coCs, HIGH);
  }
  SPI.beginTransaction(_spi);
  digitalWrite(_pins.cs, LOW);
}

void EpdBus::endTxn() {
  digitalWrite(_pins.cs, HIGH);
  SPI.endTransaction();
}

void EpdBus::rawCmd(uint8_t c) {
  digitalWrite(_pins.dc, LOW);
  SPI.transfer(c);
  digitalWrite(_pins.dc, HIGH);
}

void EpdBus::rawData(uint8_t d) {
  digitalWrite(_pins.dc, HIGH);
  SPI.transfer(d);
}

void EpdBus::rawWriteBytes(const uint8_t* d, uint16_t len) {
  digitalWrite(_pins.dc, HIGH);
  SPI.writeBytes(d, len);
}

void EpdBus::waitBusy(const char* tag) { waitBusy(_busy, tag); }

void EpdBus::waitBusy(BusyPolarity p, const char* tag) {
  const unsigned long start = millis();
  // Both hooks engage lazily, only once the wait has proven long (see
  // setBusyWaitHooks). longWait gates the slice hook independently of the
  // begin hook's presence; hookFired guarantees the end hook is balanced.
  bool longWait = false;
  bool hookFired = false;
  bool x3SawLow = false;

  if (p == BusyPolarity::ActiveHigh) {
    while (digitalRead(_pins.busy) == HIGH) {
      busyIdle(longWait, HIGH, 1);
      if (!longWait && millis() - start > BUSY_WAIT_HOOK_THRESHOLD_MS) {
        longWait = true;
        if (_busyWaitBeginHook != nullptr) {
          hookFired = true;
          _busyWaitBeginHook();
        }
      }
      if (millis() - start > _busyTimeoutMs) break;
    }
  } else if (p == BusyPolarity::ActiveLow) {
    bool busy = digitalRead(_pins.busy) == LOW;
    if (!busy) {
      while (millis() - start < 100) {
        if (digitalRead(_pins.busy) == LOW) {
          busy = true;
          break;
        }
        delay(1);
      }
    }
    if (busy) {
      do {
        busyIdle(longWait, LOW, 10);
        if (!longWait && millis() - start > BUSY_WAIT_HOOK_THRESHOLD_MS) {
          longWait = true;
          if (_busyWaitBeginHook != nullptr) {
            hookFired = true;
            _busyWaitBeginHook();
          }
        }
        if (millis() - start > _busyTimeoutMs) break;
      } while (digitalRead(_pins.busy) == LOW);
    }
  } else {  // X3TwoPhase: wait for the LOW edge, then wait back to HIGH
    while (digitalRead(_pins.busy) == HIGH) {
      delay(1);
      if (millis() - start > 1000) break;
    }
    if (digitalRead(_pins.busy) == LOW) {
      x3SawLow = true;
      while (digitalRead(_pins.busy) == LOW) {
        busyIdle(longWait, LOW, 1);
        if (!longWait && millis() - start > BUSY_WAIT_HOOK_THRESHOLD_MS) {
          longWait = true;
          if (_busyWaitBeginHook != nullptr) {
            hookFired = true;
            _busyWaitBeginHook();
          }
        }
        if (millis() - start > _busyTimeoutMs) break;
      }
    }
  }

  if (hookFired && _busyWaitEndHook != nullptr) _busyWaitEndHook();
  if (p == BusyPolarity::X3TwoPhase && !x3SawLow) return;

  if (tag && Serial) {
    // [2026-10-23 BUSY 超时显式标记] 原实现超时(_busyTimeoutMs=30s)与正常完成都打
    //   "Wait complete: xxx (30006 ms)" —— 现场 log 里 30s 超时极易被看漏, 误以为刷新正常。
    //   现按耗时区分: >= _busyTimeoutMs 打 "Wait TIMEOUT"(控制器 BUSY 卡死铁证, 典型如
    //   电荷泵 0x04 软启动失败), 否则照旧 "Wait complete"。纯日志改动, 不影响任何时序。
    const unsigned long elapsed = millis() - start;
    if (elapsed >= _busyTimeoutMs) {
      Serial.printf("[%lu]   Wait TIMEOUT: %s (%lu ms >= limit %lu ms) -- controller BUSY stuck\n",
                    millis(), tag, elapsed, (unsigned long)_busyTimeoutMs);
    } else {
      Serial.printf("[%lu]   Wait complete: %s (%lu ms)\n", millis(), tag, elapsed);
    }
  }
}

void EpdBus::waitRefreshComplete(const char* tag) {
  // A host that installed a busy-wait slice hook (e.g. CrossPoint light-sleeping
  // through the refresh) must keep the polling path: waitBusy() invokes the slice
  // hook on each idle step, while this ISR path sleeps the task on a semaphore and
  // never calls it. Bypassing the hook costs that host its power policy (~9% more
  // per refresh, measured ~29 mC vs ~26.5 mC on X3), and is a latent hazard: edge
  // interrupts do not fire during light sleep, so a completion edge taken while the
  // host is slept would be missed and the wait would stall to its 30 s timeout. The
  // slice hook already delivers GPIO-precise wake, so the ISR path buys these hosts
  // nothing — fall back to the hooked poll.
  if (_busyWaitSliceHook != nullptr) {
    waitBusy(tag);
    return;
  }
  // ISR-driven completion wait: sleep the task on a semaphore and wake on the
  // exact BUSY completion edge, instead of polling every 1 ms. Falls back to
  // polling if the semaphore could not be created.
  if (!s_epdRefreshDone) {
    waitBusy(tag);
    return;
  }
  // Levels/edge by polarity. X4 (ActiveHigh): working HIGH, done on the HIGH->LOW
  // (FALLING) edge. X3 (X3TwoPhase) / ActiveLow: working LOW, done on the LOW->HIGH
  // (RISING) edge.
  const bool activeHigh = (_busy == BusyPolarity::ActiveHigh);
  const int doneEdge = activeHigh ? FALLING : RISING;
  const int doneLevel = activeHigh ? LOW : HIGH;
  const int workingLevel = activeHigh ? HIGH : LOW;
  const unsigned long start = millis();

  // Confirm the waveform is actually running (BUSY at the working level) before
  // arming, so the already-done fast path below can't mistake the pre-start idle
  // level for completion. Bounded poll: if BUSY never shows the working level the
  // refresh was a no-op or already finished, and the fast path handles it. This
  // is a no-op for X3 (displayStart already drove BUSY to LOW) and ~instant for
  // X4 (SSD1677 asserts BUSY within microseconds of MASTER_ACTIVATION).
  {
    const unsigned long c0 = millis();
    while (digitalRead(_pins.busy) != workingLevel && millis() - c0 < 20) delay(1);
  }

  xSemaphoreTake(s_epdRefreshDone, 0);  // drain any stale token
  attachInterrupt(digitalPinToInterrupt(_pins.busy), epdBusyIsr, doneEdge);

  // Fast path: the waveform already finished (edge passed before we armed, or a
  // no-op refresh) — BUSY sits at the done level. Nothing to wait for. Safe
  // against the arm/edge race: the binary semaphore latches a give from the ISR,
  // so a take below returns immediately if the edge fired just after arming.
  if (digitalRead(_pins.busy) == doneLevel) {
    detachInterrupt(digitalPinToInterrupt(_pins.busy));
    xSemaphoreTake(s_epdRefreshDone, 0);
    return;
  }

  // Long sleep — fire the power hooks (if any) around it, matching the poll path.
  const bool hook = (_busyWaitBeginHook != nullptr);
  if (hook) _busyWaitBeginHook();
  xSemaphoreTake(s_epdRefreshDone, pdMS_TO_TICKS(30000));
  if (hook && _busyWaitEndHook != nullptr) _busyWaitEndHook();

  detachInterrupt(digitalPinToInterrupt(_pins.busy));
  if (tag && Serial) {
    Serial.printf("[%lu]   Wait complete: %s (%lu ms)\n", millis(), tag, millis() - start);
  }
}

void EpdBus::writeMirroredPlane(const uint8_t* plane, uint16_t height, uint16_t widthBytes, bool invert) {
  uint8_t row[128];
  if (widthBytes > sizeof(row)) {
    widthBytes = sizeof(row);
  }
  for (uint16_t y = 0; y < height; y++) {
    const uint16_t srcY = static_cast<uint16_t>(height - 1 - y);
    const uint8_t* src = plane + static_cast<uint32_t>(srcY) * widthBytes;
    for (uint16_t x = 0; x < widthBytes; x++) {
      row[x] = invert ? static_cast<uint8_t>(~src[x]) : src[x];
    }
    data(row, widthBytes);
  }
}

void EpdBus::sendPlaneFlipped(uint8_t ramCmd, const uint8_t* plane, uint16_t height, uint16_t widthBytes) {
  cmd(ramCmd);  // own CS pulse
  beginTxn();   // single CS-low burst for the whole plane
  for (int y = static_cast<int>(height) - 1; y >= 0; y--) {
    rawWriteBytes(plane + static_cast<uint32_t>(y) * widthBytes, widthBytes);
  }
  endTxn();
}

void EpdBus::fillPlane(uint8_t ramCmd, uint8_t fillByte, uint16_t height, uint16_t widthBytes) {
  uint8_t row[128];
  if (widthBytes > sizeof(row)) widthBytes = sizeof(row);
  memset(row, fillByte, widthBytes);
  cmd(ramCmd);
  beginTxn();
  for (uint16_t y = 0; y < height; y++) {
    rawWriteBytes(row, widthBytes);
  }
  endTxn();
}

}  // namespace freeink
