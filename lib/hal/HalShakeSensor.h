#pragma once

#include <Arduino.h>
#include <Wire.h>

// HalShakeSensor —— e39p1 家族(e39p1 / e39p1_42, 同一块 PCB)板载 MXC6655XA 三轴加速度计的"晃动翻页"检测。
//
// 【为什么单独做一个类, 而不复用 HalTiltSensor?】
//   HalTiltSensor 基于 6 轴 IMU(陀螺仪角速度)做"倾斜翻页", 且仅在 FREEINK_CAP_IMU
//   平台(X3/Sticky)可用; e39p1 没有 6 轴 IMU, 它的 HalTiltSensor.isAvailable() 恒 false,
//   所以"倾斜翻页"在 e39p1 是死路径。e39p1 只有 MXC6655XA 三轴加速度计(无陀螺仪),
//   本类直接读它的左右(X 轴)线性加速度来识别"晃动", 是一条独立于陀螺仪的新路径。
//
// 【电源策略(对应需求"加速度电源仅在阅读页通电, 退出断电, setup 先断电")】
//   MXC6655XA 没有可写待机寄存器(写寄存器在 e39p1 返回 ESP_ERR_INVALID_STATE),
//   也没有独立使能 GPIO; 所谓"通电/断电"即 I2C 总线(Wire)的 begin/end:
//     · setup()            —— begin() 不碰 I2C, powerOff() 显式确保未上电(满足"先断电")。
//     · 进入阅读页          —— update(enabled=true, inReader=true) 才 Wire.begin(GPIO3/2) 上电。
//     · 退出阅读页/关闭功能 —— update 检测到 !enabled || !inReader 立即 Wire.end() 断电。
//   深度睡眠时 VBAT_3P3 电源域整体断电, 芯片自动失电, 无需软件额外处理。
//
// 【检测语义】
//   读 X 轴 12-bit 加速度(左右), 用"相对静止基线的差值(delta)"判定晃动: 基线由 EMA 缓慢
//   跟踪当前握持倾角, 只对"相对基线突变"的左右晃/倾响应。这样无论设备以什么角度握持,
//   左右翻都对称, 且规避了绝对阈值在某一轴被静态重力顶到 ±1g 时单向难触发的问题。
//   当 |delta| 超过阈值(一次轻微晃/倾)且已超过冷却时间, 按方向发出"上一页/下一页"事件
//   (消费一次); 随后需回到接近静止(低于中性阈值)才允许下一次触发, 避免一次晃动连翻多页。

class HalShakeSensor;
extern HalShakeSensor halShakeSensor;  // Singleton

class HalShakeSensor {
  bool _supported = false;   // 本板是否有 MXC6655XA(isE39P1Family: e39p1 / e39p1_42 = true)
  bool _available = false;   // 探测可用(= _supported, 供 API 对称)
  bool _powered = false;     // I2C 总线当前是否已 begin
  bool _inShake = false;     // 正处于"超过阈值"状态, 等待回到中性
  bool _shakeNextEvent = false;  // 消费一次: 向右(下一页)
  bool _shakePrevEvent = false;  // 消费一次: 向左(上一页)
  bool _hadActivity = false;     // 非消费: 用于重置自动休眠计时
  unsigned long _lastPollMs = 0;
  unsigned long _lastShakeMs = 0;
  int16_t _baselineX = 0;        // 选中轴静止基线(EMA 缓慢跟踪握持倾角, 用于差值检测)
  bool _baselineValid = false;   // [2026-11-16 上电预热] 基线是否已用真实样本建立: 上电/重进阅读页时
                                 //   握持姿态与上次可能完全不同, 旧基线(或复位后的 0)与新姿态的重力
                                 //   投影差可达数百 LSB —— 首个样本直接拿去判 delta 会误触发翻页
                                 //   (实测 log: 上电首采样 ax=-654, base=0, delta=-654>400 → "Shake Prev"
                                 //   把当前页翻掉一页)。false 时首个样本只建基线、不判触发。

  // ---- MXC6655XA I2C 配置(e39p1, 参考 PowerManager / runAccelTest) ----
  static constexpr uint8_t ACCEL_ADDR = 0x15;     // I2C 器件地址
  // [2026-12-03 撤回] r10 曾把引脚改为 SDA2/SCL1/INT13(与触摸共总线)并停用本模块,
  //   随"全套 r10 适配导致屏幕不动"一并回退旧板引脚 SDA3/SCL2/INT14。
  // [2026-12-04 注意] TP I2C(e39p1_42_touch) 已改用同一对脚 SDA=GPIO3/SCL=GPIO2(见
  //   hyn_cfg.h), 本模块在 42_touch env 已编译期停用(HalShakeSensor.cpp begin/update
  //   的 FREEINK_DEVICE_E39P1_42 分支, _supported 恒 false) —— 本组常量在该 env 下
  //   不会被使用(Wire 永不 begin); 其它 env 照常。
  static constexpr int kSda = 3;                  // I2C_SDA1 = GPIO3
  static constexpr int kScl = 2;                  // I2C_SCL1 = GPIO2
  static constexpr int kInt = 14;                 // ACCEL_INT1(GPIO14, 从机脚, 仅输入)
  static constexpr uint32_t kI2cFreq = 400000;    // 与 runAccelTest 一致 400kHz

  // ---- 检测调参(单位: 12-bit 合并后的 raw LSB, 即 (hi<<8|lo)>>4) ----
  //   检测用"相对基线差值 delta": 1g ≈ 1024 LSB; 选轴 X 静态抖动仅 ±20 LSB,
  //   阈值 400 ≈ 23° 倾斜或轻微一晃即触发。SHAKE_NEUTRAL 是"回到静止"带, 须 < 阈值。
  static constexpr int16_t SHAKE_THRESHOLD = 400;   // |delta| 超过该值 = 一次晃动(下一/上一页)
  static constexpr int16_t SHAKE_NEUTRAL = 150;     // |delta| 低于该值 = 回到静止, 允许再次触发 + 基线跟踪
  static constexpr unsigned long COOLDOWN_MS = 500;   // 两次触发最小间隔
  static constexpr unsigned long POLL_INTERVAL_MS = 40;  // 轮询周期(~25Hz)
  static constexpr int kShakeAxis = 0;     // 0=X,1=Y,2=Z; 板载轴映射若不符改此常量
  static constexpr bool kInvertDir = true;  // true = 左晃→下一页(页数+), 右晃→上一页(页数-)
  static constexpr int16_t kBaselineAlpha = 16;  // 基线 EMA 分母(1/16≈0.06), 慢跟踪握持倾角

  // 读指定轴的 12-bit 加速度(只读, 不写任何寄存器)。
  bool readAxis(int16_t& out) const;
  // 诊断用: 连读 X/Y/Z 三轴 12-bit 加速度(只读, IF_INC 自增 6 字节)。
  bool readAllAxes(int16_t& x, int16_t& y, int16_t& z) const;
  // 上电(Wire.begin GPIO3/2) / 断电(Wire.end), 幂等。
  bool ensurePowered(bool on);

 public:
  // 初始化: 仅判定本板是否支持, 不碰 I2C(保持断电)。
  void begin();

  // 显式断电(setup 调用, 满足"先给加速度电源断电")。
  void powerOff();

  // 每帧调用: 管理 I2C 上/下电并轮询加速度, 产生翻页事件。
  //   enabled  —— 功能是否开启(SETTINGS.shakePageTurn)
  //   inReader —— 当前是否处于阅读页(仅阅读页才通电)
  void update(const bool enabled, const bool inReader);

  // 消费一次: 本次轮询周期内是否检测到向右晃动(下一页)。
  bool wasShakenNext();

  // 消费一次: 本次轮询周期内是否检测到向左晃动(上一页)。
  bool wasShakenPrev();

  // 非消费: 自上次调用以来是否有晃动活动(用于重置自动休眠)。
  bool hadActivity();

  // 丢弃待处理事件(进入/退出阅读页时清掉, 避免跨页误触发)。
  void clearPendingEvents();

  // 本板是否具备 MXC6655XA(用于菜单项是否显示)。
  bool isSupported() const { return _supported; }

  // 探测可用性(= isSupported, 供 API 对称)。
  bool isAvailable() const { return _available; }
};
