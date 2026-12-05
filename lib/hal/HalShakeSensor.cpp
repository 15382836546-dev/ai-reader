#include "HalShakeSensor.h"

#include <BoardConfig.h>
#include <Logging.h>

HalShakeSensor halShakeSensor;  // Singleton instance

bool HalShakeSensor::readAxis(int16_t& out) const {
  // MXC6655XA 三轴寄存器: 0x03/0x04 = X, 0x05/0x06 = Y, 0x07/0x08 = Z,
  // 每轴 12-bit(高字节 bits11:4 + 低字节 bits3:0), IF_INC 自增可连读。
  const uint8_t reg = static_cast<uint8_t>(0x03 + kShakeAxis * 2);
  Wire.beginTransmission(ACCEL_ADDR);  // 作用: 起写事务缓冲(尚未上总线)
  Wire.write(reg);                     // 作用: 指定要读的轴寄存器地址
  if (Wire.endTransmission(false) != 0) {  // false = 保持 repeated START(不发 STOP)
    return false;                      // NACK = 器件不在 / 总线异常
  }
  Wire.requestFrom(ACCEL_ADDR, 2, true);  // 作用: 连读 2 字节(STOP)
  if (Wire.available() < 2) {
    return false;
  }
  const uint8_t hi = Wire.read();
  const uint8_t lo = Wire.read();
  // 作用: 把 12-bit 补码拼成 int16(与 runAccelTest 一致: 高 12 位有效, >>4 保留符号)。
  out = static_cast<int16_t>((static_cast<int16_t>(hi) << 8) | lo) >> 4;
  return true;
}

bool HalShakeSensor::readAllAxes(int16_t& x, int16_t& y, int16_t& z) const {
  // 诊断专用: 与 runAccelTest 完全相同的连读序列(0x03 起, IF_INC 自增 6 字节)。
  Wire.beginTransmission(ACCEL_ADDR);
  Wire.write(0x03);
  if (Wire.endTransmission(false) != 0) {
    return false;
  }
  Wire.requestFrom(ACCEL_ADDR, 6, true);
  if (Wire.available() < 6) {
    return false;
  }
  uint8_t b[6];
  for (int i = 0; i < 6; i++) {
    b[i] = Wire.read();
  }
  x = static_cast<int16_t>((static_cast<int16_t>(b[0]) << 8) | b[1]) >> 4;
  y = static_cast<int16_t>((static_cast<int16_t>(b[2]) << 8) | b[3]) >> 4;
  z = static_cast<int16_t>((static_cast<int16_t>(b[4]) << 8) | b[5]) >> 4;
  return true;
}

bool HalShakeSensor::ensurePowered(bool on) {
  if (on && !_powered) {
    // 先释放可能占用 I2C0 的外设(如其它总线), 再用 SDA3/SCL2 重映射 GPIO Matrix。
    Wire.end();
    if (!Wire.begin(kSda, kScl, kI2cFreq)) {
      LOG_ERR("SHK", "Wire.begin(SDA=%d,SCL=%d) FAILED", kSda, kScl);
      return false;
    }
    pinMode(kInt, INPUT);  // INT 脚仅输入, 不配置中断
    delay(50);             // 给总线上拉一点稳定时间(实测 e39p1 需几十 ms)
    _powered = true;
    // [2026-11-16 上电预热] 每次上电都废弃旧基线: I2C 断电期间设备可能被移动/翻转,
    //   重新握持的 X 轴重力投影与旧基线无关。置 false 让 update() 的第一个真实样本
    //   重建基线(见 update 内 _baselineValid 分支), 消除"上电首采样误触发 Shake Prev"。
    _baselineValid = false;
  } else if (!on && _powered) {
    Wire.end();  // 释放 I2C0 外设, 交还总线给其它模块
    _powered = false;
    _baselineValid = false;  // 断电同样作废基线(下次上电重建), 与上电分支语义对称
  }
  return true;
}

void HalShakeSensor::begin() {
  // [2026-10-26 改] isE39P1() -> isE39P1Family(): e39p1_42 与 e39p1 同一块 PCB(仅屏不同),
  //   MXC6655XA 同样板载(I2C SDA3/SCL2 addr0x15), 原判定漏了家族成员导致 42 上菜单无"晃动翻页"项
  //   (与 2026-10-23 首屏 GC 全清漏 E39P1_42 同款遗漏, 复用现成的 isE39P1Family())。
  //   不在此处上电(满足"setup 先断电")。
  // [2026-12-03 撤回] r10 曾在此停用本模块(加速度计与触摸共 GPIO1/2 总线), 随"全套 r10
  //   适配导致屏幕不动"一并回退: 恢复原判定逻辑, 引脚已回退为旧板 SDA3/SCL2/INT14(见 .h)。
  // [2026-12-04 屏蔽 e39p1_42_touch, 用户指令] TP I2C 已改到 SDA=GPIO3/SCL=GPIO2(见
  //   hyn_cfg.h TOUCH_I2C_SDA/SCL), 与本模块旧板加速度计引脚【完全重合】—— 两个 I2C 主控
  //   (TP=i2c_master I2C1 / 本模块=Wire I2C0)会抢同一对物理脚。42_touch env 编译期直接停用
  //   (仅 -DFREEINK_DEVICE_E39P1_42=1 生效): _supported 恒 false → update() 门控永远断电路径,
  //   Wire 永不 begin; 菜单"晃动翻页"项同步隐藏(isSupported()=false)。
  //   其余 env(3.98" e39p1 / e39p1_touch / 出厂无触摸 e39p1_42 等)不受影响, 行为不变。
#if FREEINK_DEVICE_E39P1_42
  _supported = false;
  _available = false;
  LOG_INF("SHK", "HalShakeSensor begin: DISABLED in e39p1_42_touch (TP owns GPIO3/2, see hyn_cfg.h)");
#else
  _supported = BoardConfig::isE39P1Family();
  _available = _supported;
  LOG_INF("SHK", "HalShakeSensor begin: supported=%d (MXC6655XA on I2C SDA3/SCL2 addr0x15)", _supported);
#endif
  _powered = false;
  _inShake = false;
  clearPendingEvents();
}

void HalShakeSensor::powerOff() {
  ensurePowered(false);
  clearPendingEvents();
}

void HalShakeSensor::update(const bool enabled, const bool inReader) {
  const unsigned long now = millis();

  // ===== [DIAG] 门控心跳(临时诊断, 定位后删除) =====
  // 放在门控判断之前: 即使门控永远不通过, 也能确认 update() 每帧被调用,
  // 并打印 supported / e39p1family / enabled / inReader / powered 各条件的真假。
  static unsigned long lastGateDiag = 0;
  if (now - lastGateDiag >= 2000) {
    lastGateDiag = now;
    LOG_INF("SHK", "[DIAG] gate supported=%d e39p1fam=%d enabled=%d inReader=%d powered=%d",
            (int)_supported, (int)BoardConfig::isE39P1Family(), (int)enabled, (int)inReader, (int)_powered);
  }

  // [DIAG] 若 begin() 时 ACTIVE 尚未就绪(selectDevice 晚于 setup 的 begin 调用)导致
  // _supported 误判为 false, 这里实时纠正并打日志, 既能定位又能顺手修复。
  // [2026-12-04] e39p1_42_touch 的停用必须【绕过本自愈】—— 否则进阅读页一帧后 _supported
  //   被强行置回 true, Wire.begin(GPIO3/2) 照样与 TP 抢脚, 停用形同虚设。
  if (!_supported && BoardConfig::isE39P1Family()) {
#if FREEINK_DEVICE_E39P1_42
    // 42_touch env: 编译期停用(见 begin() 注释), 不自愈。
#else
    _supported = true;
    LOG_INF("SHK", "[DIAG] recovered _supported=true (begin ran before board select?)");
#endif
  }

  // 功能关闭或不在阅读页: 确保断电并返回。
  if (!(_supported && enabled && inReader)) {
    if (_powered) {
      ensurePowered(false);
      clearPendingEvents();
    }
    return;
  }

  // 阅读页 + 功能开启: 确保已上电。
  if (!_powered) {
    if (!ensurePowered(true)) {
      return;  // 上电失败, 下次再说
    }
    _lastPollMs = millis();
    _lastShakeMs = millis();
    LOG_INF("SHK", "[DIAG] powered ON (Wire.begin SDA3/SCL2 ok)");
  }

  if (now - _lastPollMs < POLL_INTERVAL_MS) {
    return;  // 未到轮询周期
  }
  _lastPollMs = now;

  int16_t ax = 0;
  if (!readAxis(ax)) {
    // [DIAG] 读失败(NACK / 总线异常)节流打印, 避免刷屏。
    static unsigned long lastReadFail = 0;
    if (now - lastReadFail >= 1000) {
      lastReadFail = now;
      LOG_ERR("SHK", "[DIAG] readAxis FAILED (NACK / bus error)");
    }
    return;
  }
  if (kInvertDir) {
    ax = static_cast<int16_t>(-ax);
  }
  // [2026-11-16 上电首样本预热] 基线尚未建立时(刚上电/重进阅读页), 第一个真实样本
  //   就是"当前握持姿态的静止读数" —— 直接拿它当基线, 本帧不判触发。
  //   【修的 bug】旧逻辑上电后 _baselineX 仍为 0(或上次会话残值), 首采样 delta =
  //   ax - 0 可达数百 LSB(实测 ax=-654), 远超阈值 400 → 立即误发 "Shake Prev" 翻掉
  //   一页(2026-11-12 设备 log [37256]: 进阅读器上电即 Shake Prev, 页码 13→12)。
  //   且首样本 delta 落在中性带之外时基线 EMA(:182)不更新, 误触发后基线要等姿态
  //   回静止才能慢慢收敛 —— 首样本建基线一步到位。
  if (!_baselineValid) {
    _baselineX = ax;  // 作用: 用第一帧真实读数建立静止基线(= 当前握持姿态的 X 轴重力投影)
    _baselineValid = true;
    return;           // 本帧只建基线, 不进入晃动判定(防上电首采样误触发翻页)
  }
  // delta = 当前轴值相对静止基线(EMA 慢跟踪握持倾角)的突变; 只对"相对变化"响应,
  // 与设备以什么角度握持无关, 左右翻对称。
  const int16_t delta = static_cast<int16_t>(ax - _baselineX);
  const int16_t adelta = static_cast<int16_t>(delta < 0 ? -delta : delta);

  // [DIAG] 每 5000ms 打印三轴原始值 + 选中轴 delta/基线: 看真实量程、选轴、静态偏置、定阈值。
  static unsigned long lastAxisDump = 0;
  if (now - lastAxisDump >= 5000) {
    lastAxisDump = now;
    int16_t dx = 0, dy = 0, dz = 0;
    if (readAllAxes(dx, dy, dz)) {
      LOG_INF("SHK", "[DIAG] xyz=%d,%d,%d ax=%d delta=%d base=%d thr=%d neutral=%d",
              dx, dy, dz, ax, delta, _baselineX, SHAKE_THRESHOLD, SHAKE_NEUTRAL);
    }
  }

  if (_inShake) {
    // 等待回到接近静止(delta 落回中性带), 才允许下一次触发(避免一次晃动连翻)。
    if (adelta < SHAKE_NEUTRAL) {
      _inShake = false;
    }
  } else if (now - _lastShakeMs >= COOLDOWN_MS) {
    // |delta| 超过阈值即视为一次晃动, 按方向发事件(左晃→Next/页数+, 右晃→Prev/页数-)。
    if (delta > SHAKE_THRESHOLD) {
      _shakeNextEvent = true;
      _hadActivity = true;
      _inShake = true;
      _lastShakeMs = now;
      LOG_INF("SHK", "Shake Next (delta=%d LSB)", delta);
    } else if (delta < -SHAKE_THRESHOLD) {
      _shakePrevEvent = true;
      _hadActivity = true;
      _inShake = true;
      _lastShakeMs = now;
      LOG_INF("SHK", "Shake Prev (delta=%d LSB)", delta);
    }
  }

  // 基线 EMA 慢跟踪: 仅当 delta 落在中性带(接近静止)时更新, 让基线跟随握持倾角但不被
  // 一次晃动瞬间拉偏 —— 这样"从任意握持角度做轻微晃动"都能产生足够 delta 触发。
  if (adelta < SHAKE_NEUTRAL) {
    _baselineX = static_cast<int16_t>(_baselineX + (ax - _baselineX) / kBaselineAlpha);
  }
}


bool HalShakeSensor::wasShakenNext() {
  const bool val = _shakeNextEvent;
  _shakeNextEvent = false;
  return val;
}

bool HalShakeSensor::wasShakenPrev() {
  const bool val = _shakePrevEvent;
  _shakePrevEvent = false;
  return val;
}

bool HalShakeSensor::hadActivity() {
  const bool val = _hadActivity;
  _hadActivity = false;
  return val;
}

void HalShakeSensor::clearPendingEvents() {
  _shakeNextEvent = false;
  _shakePrevEvent = false;
  _hadActivity = false;
}
