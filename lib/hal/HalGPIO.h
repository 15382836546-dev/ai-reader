#pragma once

#include <Arduino.h>
#include <InputManager.h>

// Display SPI pins (custom pins for XteinkX4, not hardware SPI defaults)
#define EPD_SCLK 8   // SPI Clock
#define EPD_MOSI 10  // SPI MOSI (Master Out Slave In)
#define EPD_CS 21    // Chip Select
#define EPD_DC 4     // Data/Command
#define EPD_RST 5    // Reset
#define EPD_BUSY 6   // Busy

#define SPI_MISO 7  // SPI MISO, shared between SD card and display (Master In Slave Out)

#define BAT_GPIO0 0  // Battery voltage

#define UART0_RXD 20  // Used for USB connection detection

// Xteink X3 Hardware
#define X3_I2C_SDA 20
#define X3_I2C_SCL 0
#define X3_I2C_FREQ 400000

// TI BQ27220 Fuel gauge I2C
#define I2C_ADDR_BQ27220 0x55  // Fuel gauge I2C address
#define BQ27220_SOC_REG 0x2C   // StateOfCharge() command code (%)
#define BQ27220_CUR_REG 0x0C   // Current() command code (signed mA)
#define BQ27220_VOLT_REG 0x08  // Voltage() command code (mV)

// Analog DS3231 RTC I2C
#define I2C_ADDR_DS3231 0x68  // RTC I2C address
#define DS3231_SEC_REG 0x00   // Seconds command code (BCD)

// QST QMI8658 IMU I2C
#define I2C_ADDR_QMI8658 0x6B        // IMU I2C address
#define I2C_ADDR_QMI8658_ALT 0x6A    // IMU I2C fallback address
#define QMI8658_WHO_AM_I_REG 0x00    // WHO_AM_I command code
#define QMI8658_WHO_AM_I_VALUE 0x05  // WHO_AM_I expected value

class HalGPIO {
#if CROSSPOINT_EMULATED == 0
  InputManager inputMgr;
#endif

  bool lastUsbConnected = false;
  bool usbStateChanged = false;

 public:
  enum class DeviceType : uint8_t { X4, X3 };

 private:
  DeviceType _deviceType = DeviceType::X4;

  // --- 合成按键状态机(详见 injectButton 注释) --------------------------------
  // 播放时序(单位: 一次 update() 调用, 即主 loop 的一轮):
  //   第 1 轮   按下沿(wasPressed=1) + 电平拉高(isPressed=1)
  //   第 2..N 轮 仅保持电平, 无新边沿(让既看 isPressed 又看 wasReleased 的界面都吃得到)
  //   第 N+1 轮 松开沿(wasReleased=1) + 电平拉低, 播完自动复位
  bool _synthActive = false;       // 是否正在播放
  uint8_t _synthButton = 0;        // 当前播放的 BTN_* 索引
  uint8_t _synthPhase = 0;         // 0=待播按下沿 1=保持中
  uint8_t _synthHoldLeft = 0;      // 剩余保持轮数
  uint8_t _synthRepeatLeft = 0;    // [2026-10-21] 剩余重复次数(CMD:KEY 连按 N 次: injectButton 置 repeatCount-1, 播完一次自减, 归零即停)
  uint8_t _synthLevelMask = 0;     // 本轮"按住"位图(isPressed 或运算)
  uint8_t _synthPressedMask = 0;   // 本轮"按下沿"位图(wasPressed 或运算)
  uint8_t _synthReleasedMask = 0;  // 本轮"松开沿"位图(wasReleased 或运算)

  // [2026-11-27 阻塞期按键沿锁存] 阻塞期补采样到的按下/松开沿(硬件位序), OR 累积,
  //   只增不减, 由 clearLatchedEdges() 在活动消费后清空(详见下方 sampleInputOnly 注释)。
  uint8_t _latchedPressedMask = 0;
  uint8_t _latchedReleasedMask = 0;

  // 长按(时间驱动)合成模式专用, 供串口 CMD:KEYHOLD 触发长按语义:
  //   _synthPressStart —— 按下时刻(millis), getHeldTime() 据它返回合成按住时长;
  //   _synthHoldUntil  —— 松开时刻(millis 绝对时间); 到达前保持电平, 到达后发松开沿。
  //   该字段 > 0 即表示本次是长按, getHeldTime() 才用合成时长(普通短按不计入, 沿用原设计)。
  unsigned long _synthPressStart = 0;
  unsigned long _synthHoldUntil = 0;

  // 作用: 每轮 update() 开头推进一次状态机, 生成本轮的边沿/电平位图。
  void advanceSyntheticKey();

  // 保持轮数。取值理由: 主 loop 在渲染墨水屏时会阻塞数百毫秒, 且存在提前 return 的分支
  // (如电源+下键截图组合), 只保持 1 轮极易被整轮跳过 -> 界面完全收不到。取 3 轮留足余量;
  // 又不会长到被误判成长按(长按由 InputManager 对真实采样独立计时, 不受合成键影响)。
  static constexpr uint8_t SYNTH_HOLD_UPDATES = 3;

 public:
  HalGPIO() = default;

  // Inline device type helpers for cleaner downstream checks
  inline bool deviceIsX3() const { return _deviceType == DeviceType::X3; }
  inline bool deviceIsX4() const { return _deviceType == DeviceType::X4; }
  bool isXteinkDevice() const;

  // Start button GPIO and setup SPI for screen and SD card
  void begin();

  // Button input methods
  void update();

  // 作用: 清掉一次性输入边沿(真实按键 + 合成按键), 供 ActivityManager 在切换活动后调用,
  //   避免触发切换的那个松开沿泄漏到新活动(详见 InputManager::clearOneShotEdges 注释)。
  //   只清 one-shot 边沿位图, 不动 isPressed 电平态, 长按跨切换不受影响。
  void clearInputEdges();
  bool isPressed(uint8_t buttonIndex) const;
  bool wasPressed(uint8_t buttonIndex) const;
  bool wasAnyPressed() const;
  bool wasReleased(uint8_t buttonIndex) const;
  bool wasAnyReleased() const;
  unsigned long getHeldTime() const;
  unsigned long getPowerButtonHeldTime() const;

  // --- 合成按键注入(串口 CMD:KEY 远程调试用) ---------------------------------
  // 【作用】模拟一次完整的「按下 -> 保持数帧 -> 松开」按键, 供 PC 端脚本经串口驱动界面。
  //        真实按键由 InputManager 采样 ADC 电阻梯形/数字 IO 得到, 外部无法伪造; 故在 HAL
  //        层另存一份合成状态, 与真实采样结果【按位或】后上报, 上层 Activity 无需任何改动
  //        即可收到 wasPressed() / isPressed() / wasReleased() 三种信号。
  // 【入参】buttonIndex -- BTN_* 之一(0..6, 见本文件下方常量)
  // 【返回值】true  = 已排入播放队列, 将在随后几个 update() 周期内播出;
  //           false = 参数非法, 或上一次注入尚未播完(丢弃本次, 避免两键电平混叠成组合键)。
  //   repeatCount(默认 1) —— [2026-10-21] 连按次数: >1 时状态机会在播完一次后自动重按剩余次数,
  //        实现"CMD:KEY r 6 = 连按右键 6 次"的背靠背播放, 避免上层同步连调被 busy 丢弃。
  bool injectButton(uint8_t buttonIndex, uint8_t repeatCount = 1);

  // --- 合成按键长按注入(串口 CMD:KEYHOLD 远程调试用) -------------------------
  // 【作用】同 injectButton, 但按下后保持 holdMs 毫秒再松开 —— 用于触发长按语义
  //        (如 TXT 阅读器长按确认键加书签)。该按住时长会被 getHeldTime() 计入,
  //        故上层 Activity 能识别为长按(原 injectButton 短按不计入, 以防误判长按)。
  // 【入参】buttonIndex -- BTN_* 之一(0..6); holdMs -- 期望按住毫秒数(应 >= 上层长按阈值, 如 400ms)。
  // 【返回值】true = 已排入; false = 参数非法, 或上一次注入尚未播完(丢弃本次)。
  bool injectButtonHold(uint8_t buttonIndex, uint16_t holdMs);

  // 【作用】查询是否仍有合成按键在播放(未播完)。PC 端脚本可用它做"发下一个键前先等上
  //        一个播完"的节奏控制, 避免连发被丢弃。
  // 【入参】无。
  // 【返回值】true = 正在播出合成按键; false = 空闲, 可以再注入。
  bool isSyntheticKeyActive() const { return _synthActive; }
  bool hasTouch() const;
  bool wasTouchTap(float& nx, float& ny) const;
  bool wasTouchDown(float& nx, float& ny) const;
  bool isTouchTapCandidate(float& nx, float& ny, unsigned long& heldMs) const;
  bool isTouchHeldAt(float& nx, float& ny) const;
  unsigned long lastTouchHeldMs() const;
  bool wasSwipe(float& nxStart, float& nyStart, float& nxEnd, float& nyEnd) const;
  bool wasTouchActivity() const;
  // ── e39p1_touch 本帧触摸边沿保护(MappedInputManager::update() 用) ────────────
  // 【作用】读出/写回 InputManager 的一次性触摸按下、松开边沿。Activity 在紧循环里
  //   额外刷新按键时, 先读后写回, 保证桥接层注入的 tap 不在本帧中途丢失。
  // 【入参】wasTouchPressedEdge/wasTouchReleasedEdge 无入参; restoreTouchEdges 的
  //         pressedEdge/releasedEdge 为之前读到的 bool 值。
  // 【返回值】前两个返回 bool(true=本帧有该边沿); restoreTouchEdges 无返回值。
  bool wasTouchPressedEdge() const;
  bool wasTouchReleasedEdge() const;
  void restoreTouchEdges(bool pressedEdge, bool releasedEdge);
  void setSharedConfirmPowerShortPressEmitsPower(bool enabled);

  // ── [2026-11-27 阻塞期按键沿锁存] ────────────────────────────────────────────
  // 【背景】main.cpp 每轮主循环只采样一次按键(gpio.update()), 而 InputManager 的
  //   按下/松开沿只在【两次采样的电平差】上产生(applyStateChange: pressedEvents =
  //   state & ~currentState)。若活动在主循环里做长阻塞操作(阅读器排一整页 / 建索引,
  //   单页实测 ~1.3s), 阻塞窗口内"按下又松开"的短按在电平上完全无痕 →
  //   用户表现为"按键按很多遍才响应一次"(真机: [LOOP] New max loop duration: 1359 ms)。
  // 【修法】阻塞期额外采样一次真实按键, 把采到的【按下/松开沿】锁存进本对象
  //   (OR 累积, 只增不减), 阻塞结束后由活动统一取走消费。锁存与"本帧一次性边沿"
  //   是两套东西: 后者每帧清零, 前者跨帧存活到 clearLatchedEdges()。
  // 【线程】只允许在【采样线程】(主循环任务)调用 sampleInputOnly() —— InputManager
  //   非线程安全, 渲染任务并发采样会与主循环任务抢 currentState/去抖状态机。
  // 【入参】buttonIndex —— BTN_* 之一(0..6)。
  // 【返回值】latchedWasPressed/latchedWasReleased: 锁存里是否有该键的沿;
  //   latchedPressedMask/latchedReleasedMask: 锁存位图(硬件位序, 非逻辑键)。
  void sampleInputOnly();
  void latchEdges(uint8_t pressedMask, uint8_t releasedMask);
  bool latchedWasPressed(uint8_t buttonIndex) const;
  bool latchedWasReleased(uint8_t buttonIndex) const;
  uint8_t latchedPressedMask() const { return _latchedPressedMask; }
  uint8_t latchedReleasedMask() const { return _latchedReleasedMask; }
  void clearLatchedEdges();

  // Verify power button was held long enough after wakeup.
  // Returns true if verification succeeded, false if device should return to sleep.
  // Should only be called when wakeup reason is PowerButton.
  bool verifyPowerButtonWakeup(uint16_t requiredDurationMs, bool shortPressAllowed);

  // Check if USB is connected
  bool isUsbConnected() const;

  // Returns true once per edge (plug or unplug) since the last update()
  bool wasUsbStateChanged() const;

  enum class WakeupReason { PowerButton, AfterFlash, AfterUSBPower, Other };

  WakeupReason getWakeupReason() const;

  // Button indices
  static constexpr uint8_t BTN_BACK = 0;
  static constexpr uint8_t BTN_CONFIRM = 1;
  static constexpr uint8_t BTN_LEFT = 2;
  static constexpr uint8_t BTN_RIGHT = 3;
  static constexpr uint8_t BTN_UP = 4;
  static constexpr uint8_t BTN_DOWN = 5;
  static constexpr uint8_t BTN_POWER = 6;
};

extern HalGPIO gpio;
