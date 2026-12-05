#include "InputManager.h"

// [2026-11-20] LOG_WRITE_SDCARD: 按键事件落 SD 卡 /key_log.log(仅 e39p1_logger 构建参与)。
//   门控宏来自 platformio.ini 的 build_flags -DLOG_WRITE_SDCARD=1; 其它 env 本段整体编译为空,
//   不 include SDCardManager / 不定义函数 / 不写卡, 零开销, 不影响主流程。
//   本文件引入的头文件及其提供的【宏 / 类型 / 函数】(仅 logger 构建):
//     SDCardManager.h → SdMan 单例; SdMan.ready()/SdMan.open(path, oflag); FsFile(isOpen/write/close);
//                       O_APPEND|O_WRITE|O_CREAT(SdFat 打开标志)。
//     BatteryMonitor.h → BatteryMonitor 类; readMillivolts() → uint16_t(电池电压 mV, 已按板型
//                       分压/I2C 电量计换算, 与 powerManager.getBatteryMillivolts() 同一实现)。
#if defined(LOG_WRITE_SDCARD) && LOG_WRITE_SDCARD
#include <SDCardManager.h>   // 作用: 拿到 SdMan/FsFile, 把按键边沿追加写入 SD 卡
#include <BatteryMonitor.h>  // 作用: readMillivolts() 读当前电池电压, 附在每条按键日志尾部

// 【作用】把一次按键边沿信息追加写入 SD 卡根目录 /key_log.log, 格式与串口 [ADC] 行一致(带 millis
//   时间戳 + 当前电池电压 mV), 便于与串口日志逐行对照。SD 未挂载(开机 defer mount / U 盘独占)
//   或写失败时静默跳过, 绝不阻塞/影响按键主流程。仅编译进 -DLOG_WRITE_SDCARD=1 的构建。
// 【入参】pin — ADC 采样引脚号(本机 e39p1=9); raw — 12-bit ADC 原值(0..4095);
//         key — 物理键索引(-1=无键/松开); btnName — 逻辑键名(NONE/Left/Right/Up/Down/Confirm/Back);
//         dir — 边沿方向(PRESS/RELEASE/CHANGE)。
// 【返回值】无。
static void logKeyToSdCard(int pin, int raw, int key, const char* btnName, const char* dir) {
  if (!SdMan.ready()) return;  // 作用: 询问 SD 卡是否已初始化挂载; 未就绪直接跳过(避免无效 open)
  // [2026-11-20 开机清空日志] 本次开机(上电会话)首次写入前删除旧 /key_log.log,
  //   避免跨上电累积旧按键记录 —— 每次开机日志从零开始, 与串口日志逐行对照更干净。
  //   时机说明: SD 开机延迟挂载(main.cpp "SD not ready at boot; defer ... to
  //   on-demand mount"), begin() 阶段删除必然失败, 故放在首次写入前(此时 ready() 已为真)。
  //   remove 失败(文件不存在=正常首次开机 / 卡只读)不重试、不阻塞, 继续走追加写入。
  static bool s_logRotated = false;  // 会话级标记: 本次开机是否已清理过旧日志
  if (!s_logRotated) {
    s_logRotated = true;
    SdMan.remove("/key_log.log");  // 作用: 删除上次开机留下的 /key_log.log(不存在时返回 false, 属预期)
  }
  // 作用: 以 O_APPEND|O_WRITE|O_CREAT 追加模式打开 /key_log.log(不存在则创建), 本会话内保留历史按键
  FsFile f = SdMan.open("/key_log.log", O_APPEND | O_WRITE | O_CREAT);
  if (!f.isOpen()) return;  // 作用: 打开失败(卡满/只读/被占用)静默放弃本条, 不影响按键
  static const BatteryMonitor battery;  // 作用: 按 BoardConfig::ACTIVE 选分压 ADC / I2C 电量计路径
  // 作用: 读当前电池电压(mV, ~0.1ms ADC / I2C 略慢); 每条按键都采样, 与电量判定同一函数
  const uint16_t battMv = battery.readMillivolts();
  char line[160];           // 栈上缓冲, 不占 .bss(DRAM 铁律合规)
  // 作用: 格式化成与串口一致的一行(带 millis 时间戳 + vbatt), 参数同 Serial.printf 的 [ADC] 行
  const int n = snprintf(line, sizeof(line),
                         "[%8lu] [ADC] pin=%d raw=%d keyIdx=%d btn=%s dir=%s vbatt=% umV\n",
                         (unsigned long)millis(), pin, raw, key, btnName, dir, (unsigned)battMv);
  if (n > 0) f.write((const uint8_t*)line, (size_t)n);  // 作用: 整行一次性写入, 减少 FAT 操作次数
  f.close();  // 作用: 关闭并 flush, 确保掉电前数据落盘
}
#endif  // LOG_WRITE_SDCARD

// [2026-11-20 低电量按键错位修复] e39p1 键盘梯形网络顶端由 3.3V LDO 供电; 电池电压
// 低于 ~3.6V 时 LDO 进入 dropout, 梯形顶端电压随电池下降, 全部按键的 ADC 读数整体
// 缩小(实测 vbatt 4164->3080mV 时 raw 缩至 0.73~0.85 倍), 落入错误的固定阈值区间 ->
// 功能错位(确认/左/右尤其明显)。补偿实现在下方 e39p1CompensatedRaw()。
#include <BatteryMonitor.h>  // 作用: readMillivolts() 读电池电压(mV), 供低电量 ADC 补偿

// e39p1_touch 桥接层: 全局唯一实例指针(由 begin() 注册)。无论是否启用触摸,
// getInstance() 始终安全(nullptr 时桥层跳过喂数据)。
InputManager *InputManager::s_instance = nullptr;

#if FREEINK_CAP_TOUCH
#include <Wire.h>
#include <driver/gpio.h>
#endif
#if defined(TOUCH_PROBE_DEBUG)
#include <esp_rom_sys.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>
#endif

// Recorded ADC values from real devices
// BACK CONF LEFT RGHT   UP DOWN
// 3597 2760 1530    6 2300    6
// 3470 2666 1480    6 2222    5
// 3470 2655 1470    3 2205    3
//
// Averages
// BACK CONF LEFT RGHT   UP DOWN
// 3512 2694 1493    5 2242    5
//
// Setup ranges, if ADC value is between value `i` and `i + 1`, button `i` is
// being pressed. These ranges are based on real world values above, and are
// much more tolerant of different devices than a fixed threshold check. They
// are calculated by taking the midpoint of the pairs of averaged values above.
const int InputManager::ADC_RANGES_1[] = {ADC_NO_BUTTON, 3100, 2090, 750,
                                          INT32_MIN};
const int InputManager::ADC_RANGES_2[] = {ADC_NO_BUTTON, 1120, INT32_MIN};

// E39P1 6-key ladder on GPIO9 (ADC1_CH8), 12-bit / 12dB atten. Thresholds are the
// midpoints from e39p1 key_test.cpp expressed as descending upper-bounds: each
// index i matches ranges[i+1] < adc <= ranges[i]. The 7th entry (INT32_MIN) is the
// lower clamp for the lowest key (PU1). Index 0 = K4 (highest voltage) .. 5 = PU1
// (lowest). E39P1_KEY_TO_BTN maps the index to a logical BTN_*.
const int InputManager::E39P1_ADC_RANGES[] = {3536, 2724, 2270, 1773, 1204, 677,
                                              INT32_MIN};
// [UI 修正 2026-07-31] 用户实测 E39P1 上「选择键」与「Home 键」功能反了。
// 此处把物理 K1 / K2 的逻辑按键对调：K1→BTN_BACK(Home/返回)、K2→BTN_CONFIRM(选择/确认)。
// 索引 0..5 对应物理键 K4,K3,K2,K1,PD1,PU1（见 E39P1_ADC_RANGES 顺序）。
// 若你设备的「选择/Home」是别的物理键对，只改这一行里那两个 BTN_* 的位置即可。
const uint8_t InputManager::E39P1_KEY_TO_BTN[] = {
    BTN_RIGHT, BTN_LEFT, BTN_CONFIRM, BTN_BACK, BTN_DOWN, BTN_UP};
const char *InputManager::BUTTON_NAMES[] = {"Back", "Confirm", "Left", "Right",
                                            "Up",   "Down",    "Power"};

namespace {
int absInt(const int value) { return value < 0 ? -value : value; }

// [2026-11-20 低电量按键错位修复] 把 E39P1 按键 ADC 原始值按当前电池电压还原到
// 3.3V 满电刻度, 再交给固定阈值表 E39P1_ADC_RANGES 判定。
// 物理背景: 梯形网络顶端接 3.3V LDO。VBAT >= 3300+300=3600mV 时 LDO 稳压输出 3.3V,
// raw 与满电标定一致(补偿系数=1); VBAT 更低时 LDO dropout, 顶端电压 ≈ VBAT-300mV,
// 所有按键 raw 等比缩小。补偿: compRaw = raw * 3300 / (VBAT - 300)。
// 实测验证(低电 log, vbatt≈3080mV, 放大 1.187 倍): 311->369(Up) 760->902(Down)
// 1221->1449(Back) 1765->2095(Confirm) 2107->2501(Left) 2583->3066(Right),
// 六键全部落回正确阈值区间; 满电时行为与原版完全一致。
// 电池电压缓存 1s(电池变化极慢), 避免每轮轮询都读 ADC; 读数无效(过放/未接)时不
// 补偿, 保持原判定。纯整数运算无浮点, 无堆分配(仅函数级静态实例)。
int e39p1CompensatedRaw(int raw) {
  static constexpr int LDO_TARGET_MV = 3300;  // LDO 稳压输出(梯形顶端标称电压)
  static constexpr int LDO_DROPOUT_MV = 300;  // dropout 压差, 由低电实测数据标定
  static constexpr int VBAT_VALID_MIN_MV = 2500;  // 低于此值视为读数无效(过放/未接)
  static constexpr int VBAT_VALID_MAX_MV = 5000;
  static constexpr int RAIL_MIN_MV = 2000;  // rail 下限兜底, 防除以极小值爆表
  static constexpr unsigned long VBAT_REPOLL_MS = 1000;  // 电池电压缓存时长

  static uint16_t cachedMv = 0;       // 缓存的电池电压(mV), 0=尚未读到有效值
  static unsigned long readAtMs = 0;  // 上次读取电池电压的时间戳

  const unsigned long now = millis();
  if (cachedMv == 0 || (now - readAtMs) >= VBAT_REPOLL_MS) {
    static const BatteryMonitor battery;  // 函数级静态: 首次调用才构造
    cachedMv = battery.readMillivolts();
    readAtMs = now;
  }
  int rail = LDO_TARGET_MV;  // 默认满电刻度(=不补偿)
  if (cachedMv >= VBAT_VALID_MIN_MV && cachedMv <= VBAT_VALID_MAX_MV) {
    rail = (int)cachedMv - LDO_DROPOUT_MV;
    if (rail > LDO_TARGET_MV) rail = LDO_TARGET_MV;  // 满电/充电: 稳压态, 不放大
    if (rail < RAIL_MIN_MV) rail = RAIL_MIN_MV;      // 深度过放兜底
  }
  return raw * LDO_TARGET_MV / rail;  // 4095*3300≈1.35e7 < INT32_MAX, 安全
}

#if defined(TOUCH_PROBE_DEBUG)
void touchDebugPrintf(const char *format, ...) {
  char buf[192];
  va_list args;
  va_start(args, format);
  const int len = vsnprintf(buf, sizeof(buf), format, args);
  va_end(args);
  if (len < 0)
    return;
  const size_t n = strnlen(buf, sizeof(buf));
#if FREEINK_LOG_TRANSPORT == FREEINK_LOG_TRANSPORT_USB_CDC_WRITE
  Serial.write(reinterpret_cast<const uint8_t *>(buf), n);
#elif FREEINK_LOG_TRANSPORT == FREEINK_LOG_TRANSPORT_ROM_PRINTF
  esp_rom_printf("%s", buf);
#else
  if (Serial) {
    Serial.print(buf);
  }
#endif
}
#endif
} // namespace

InputManager::InputManager()
    : currentState(0), lastState(0), pressedEvents(0), releasedEvents(0),
      lastDebounceTime(0), buttonPressStart(0), buttonPressFinish(0),
      powerButtonPressStart(0), powerButtonPressFinish(0),
      confirmBackPressStart(0), confirmBackPhysicalPressed(false),
      confirmBackLongPressActive(false), confirmPowerPressStart(0),
      confirmPowerPhysicalPressed(false), confirmPowerLongPressActive(false) {}

void InputManager::begin() {
  s_instance = this;  // e39p1_touch 桥接层: 注册全局实例, 供 E39P1Touch.cpp 取得
  if (BoardConfig::ACTIVE.inputStyle ==
      BoardConfig::InputStyle::E39P1AdcLadder) {
    const int8_t adcPin = BoardConfig::ACTIVE.input.adcPin;
    if (adcPin >= 0) {
      pinMode(adcPin, INPUT);
      analogReadResolution(12);       // 12-bit, matching e39p1 reference (0..4095)
      analogSetAttenuation(ADC_11db); // 0..3.3V span
    }
    // Configure the dedicated digital power button (if one is wired). Without
    // this it stays floating and digitalRead() returns garbage.
    const int8_t powerPin = BoardConfig::ACTIVE.input.power;
    if (powerPin >= 0) {
      pinMode(powerPin,
              BoardConfig::ACTIVE.input.powerActiveHigh ? INPUT_PULLDOWN
                                                       : INPUT_PULLUP);
    }
    return;
  }
  if (BoardConfig::ACTIVE.inputStyle ==
      BoardConfig::InputStyle::XteinkAdcLadder) {
    pinMode(BUTTON_ADC_PIN_1, INPUT);
    pinMode(BUTTON_ADC_PIN_2, INPUT);
    pinMode(BoardConfig::ACTIVE.input.power,
            BoardConfig::ACTIVE.input.powerActiveHigh ? INPUT_PULLDOWN
                                                      : INPUT_PULLUP);
    analogSetAttenuation(ADC_11db);
    return;
  }

  const int8_t pins[] = {
      BoardConfig::ACTIVE.input.back, BoardConfig::ACTIVE.input.confirm,
      BoardConfig::ACTIVE.input.left, BoardConfig::ACTIVE.input.right,
      BoardConfig::ACTIVE.input.up,   BoardConfig::ACTIVE.input.down,
      BoardConfig::ACTIVE.input.power};
  for (const int8_t pin : pins) {
    if (pin >= 0) {
      pinMode(pin, INPUT_PULLUP);
    }
  }
}

int InputManager::getButtonFromADC(const int adcValue, const int ranges[],
                                   const int numButtons) {
  for (int i = 0; i < numButtons; i++) {
    if (ranges[i + 1] < adcValue && adcValue <= ranges[i]) {
      return i;
    }
  }

  return -1;
}

void InputManager::readButtonAdc(ButtonAdcSample &group1,
                                 ButtonAdcSample &group2) {
  group1 = {BUTTON_ADC_PIN_1, -1, -1};
  group2 = {BUTTON_ADC_PIN_2, -1, -1};
  if (BoardConfig::ACTIVE.inputStyle ==
      BoardConfig::InputStyle::XteinkAdcLadder) {
    group1.raw = analogRead(BUTTON_ADC_PIN_1);
    group1.button = getButtonFromADC(group1.raw, ADC_RANGES_1, NUM_BUTTONS_1);

    group2.raw = analogRead(BUTTON_ADC_PIN_2);
    const int b2 = getButtonFromADC(group2.raw, ADC_RANGES_2, NUM_BUTTONS_2);
    group2.button =
        b2 >= 0 ? b2 + 4 : -1; // map group-2 local 0/1 to BTN_UP / BTN_DOWN
    return;
  }
  if (BoardConfig::ACTIVE.inputStyle ==
      BoardConfig::InputStyle::E39P1AdcLadder) {
    const int8_t adcPin = BoardConfig::ACTIVE.input.adcPin;
    group1.pin = adcPin;
    group1.raw = -1;
    group1.button = -1;
    if (adcPin >= 0) {
      group1.raw = analogRead(adcPin);
      // [低电量按键错位修复] 与 getState() 使用同一电压补偿, 保证诊断采样
      // (按键测试页)的判定结果与实际输入路径一致。
      const int key = getButtonFromADC(e39p1CompensatedRaw(group1.raw),
                                       E39P1_ADC_RANGES, E39P1_NUM_KEYS);
      // Report the classified logical BTN_* (or -1 for no match).
      group1.button = (key >= 0) ? E39P1_KEY_TO_BTN[key] : -1;
    }
    return; // group2 stays unused on the single-ADC E39P1 ladder
  }
  // Other input styles: no ADC ladder.
}

uint8_t InputManager::getState() {
  uint8_t state = 0;

  // --- E39P1: single ADC, 6-key resistor ladder on GPIO9 (ADC1_CH8) ---
  if (BoardConfig::ACTIVE.inputStyle ==
      BoardConfig::InputStyle::E39P1AdcLadder) {
    // One-time banner: confirms this firmware build is running and shows the pin
    // assignment. powerPin<0 means no digital power button is wired into the
    // profile (so the power key, if any, must live on the ADC ladder).
    static bool s_adcProbeReady = false;
    if (!s_adcProbeReady) {
      s_adcProbeReady = true;
      Serial.printf("[ADC] power-key probe ready: adcPin=%d powerPin=%d\n",
                    (int)BoardConfig::ACTIVE.input.adcPin,
                    (int)BoardConfig::ACTIVE.input.power);
    }
    const int8_t adcPin = BoardConfig::ACTIVE.input.adcPin;
    if (adcPin >= 0) {
      const int raw = analogRead(adcPin);
      // ── EARLY RAW LOG: log the raw ADC sample at the very first point, before
      // any classification / edge filter, so a physical press can never be
      // swallowed by a later conditional. Throttled by a small delta. ──
      static int s_lastRawLogged = -9999;
      const int rawDelta =
          (raw > s_lastRawLogged) ? (raw - s_lastRawLogged)
                                  : (s_lastRawLogged - raw);
      if (rawDelta > 12) {
        // Serial.printf("[ADC-RAW] adcPin=%d raw=%d\n", (int)adcPin, raw);
        s_lastRawLogged = raw;
      }
      // [低电量按键错位修复] 判定用补偿后的 raw(按电池电压还原到满电刻度)。
      // 下面的日志仍打印原始 raw, 便于与硬件实测对照。
      const int key = getButtonFromADC(e39p1CompensatedRaw(raw),
                                       E39P1_ADC_RANGES, E39P1_NUM_KEYS);
      if (key >= 0) {
        state |= (1 << E39P1_KEY_TO_BTN[key]);
      }
      // --- ADC debug log (E39P1): print raw value + classified key on each
      // press/release edge so you can map which physical key is the power key.
      // Prints only on change to avoid flooding the monitor while held. ---
      // --- 按键事件日志(统一覆盖所有 Activity) ---
      // 该分支在 E39P1 单 ADC 梯子下每拍轮询都会执行, 与"当前是哪个 Activity"无关,
      // 故在此打一行即可让 Home/Settings/Reader 等所有界面获得一致的关键按键日志,
      // 无需逐个 Activity 改代码(那样既重复又易漏)。
      // 方向判定: 从"无键"(key<0)切到某键(key>=0) = 用户按下(PRESS);
      //          从某键切回"无键" = 松开(RELEASE); 两键之间互切 = 切换(CHANGE, 阻力梯子罕见)。
      // 字段含义: pin=GPIO 引脚(本机 9); raw=12-bit ADC 电压值(0..4095);
      //          keyIdx=物理键索引(0..5); btn=逻辑键名(Left/Right/Up/Down/Confirm/Back);
      //          dir=按下/松开方向。注: "cancel" 即 BTN_BACK("Back")。
      static int s_lastAdcLogKey = -1; // 初始 -1: 首拍若本就无键(NONE)则不刷一行噪声
      if (key != s_lastAdcLogKey) {
        const char *btnName =
            (key >= 0) ? BUTTON_NAMES[E39P1_KEY_TO_BTN[key]] : "NONE";
        const char *dir = (key >= 0 && s_lastAdcLogKey < 0) ? "PRESS"
                         : (key < 0 && s_lastAdcLogKey >= 0) ? "RELEASE"
                         : "CHANGE";
        const char *isPower =
            (key >= 0 && E39P1_KEY_TO_BTN[key] == BTN_POWER) ? "  <<< BTN_POWER" : "";
        Serial.printf("[ADC] pin=%d raw=%d keyIdx=%d btn=%s dir=%s%s\n",
                      (int)adcPin, raw, key, btnName, dir, isPower);
#if defined(LOG_WRITE_SDCARD) && LOG_WRITE_SDCARD
        logKeyToSdCard((int)adcPin, raw, key, btnName, dir);  // 作用: 按键边沿落盘(仅 logger 构建)
#endif
        s_lastAdcLogKey = key;
      }
    }
    // If a digital power button is wired (powerPin >= 0), sample it too, so a
    // dedicated power key is visible even though it isn't on the ADC ladder.
    if (BoardConfig::ACTIVE.input.power >= 0) {
      const int lvl = digitalRead(BoardConfig::ACTIVE.input.power);
      const bool activeHigh = BoardConfig::ACTIVE.input.powerActiveHigh;
      const bool pressed = activeHigh ? (lvl == HIGH) : (lvl == LOW);
      static int s_lastPwr = -1;
      if (lvl != s_lastPwr) {
        Serial.printf("[ADC] powerPin=%d level=%d %s\n",
                      (int)BoardConfig::ACTIVE.input.power, lvl,
                      pressed ? "(PRESSED)" : "(released)");
        s_lastPwr = lvl;
      }
      // 作用: 仅在"按下"边沿(未按下→按下)打印一次按压事件日志,按住期间不重复刷屏。
      //       与上面的电平变化日志互补: 上面记录每一次电平升降,这里专门标记"按压事件",
      //       方便在串口监视器里一眼确认电源键被按下了(引脚号由 BoardConfig::ACTIVE.input.power 决定, 新设备=GPIO15)。
      //       调用: Serial.printf(fmt, ...) -> 往串口输出一行文本。
      //       参数: powerPin=当前 BoardConfig::ACTIVE.input.power(新设备=GPIO15); activeHigh 由配置决定
      //             (新设备 active-low→低电平有效, pressed 当 lvl==LOW, 静止态=高(未按=HIGH, GPIO15=1)); lvl=当前 GPIO 电平(0=低/1=高)。
      static bool s_lastPressed = false;
      if (pressed) {
        if (!s_lastPressed) {
          Serial.printf("[POWER-BTN] GPIO%d PRESSED (active-%s, level=%d)\n",
                        (int)BoardConfig::ACTIVE.input.power,
                        activeHigh ? "HIGH" : "LOW", lvl);
        }
        s_lastPressed = true;
        state |= (1 << BTN_POWER);  // feed the power event to the framework
      } else {
        s_lastPressed = false;
      }
    } else {
      static bool s_pwrWarn = false;
      if (!s_pwrWarn) {
        s_pwrWarn = true;
        Serial.printf("[ADC] input.power = PIN_UNASSIGNED(-1): no digital power "
                      "button configured. A separate power key will NOT be detected "
                      "until BoardConfig.input.power is set to its GPIO.\n");
      }
    }
    state |= serviceTouch();
    if (s_buttonHook)
      state |= s_buttonHook();
    return state;
  }

  // --- Xteink two-pin ladder ---
  if (BoardConfig::ACTIVE.inputStyle ==
      BoardConfig::InputStyle::XteinkAdcLadder) {
    // Read GPIO1 buttons
    const int adcValue1 = analogRead(BUTTON_ADC_PIN_1);
    const int button1 = getButtonFromADC(adcValue1, ADC_RANGES_1, NUM_BUTTONS_1);
    if (button1 >= 0) {
      state |= (1 << button1);
    }

    // Read GPIO2 buttons
    const int adcValue2 = analogRead(BUTTON_ADC_PIN_2);
    const int button2 = getButtonFromADC(adcValue2, ADC_RANGES_2, NUM_BUTTONS_2);
    if (button2 >= 0) {
      state |= (1 << (button2 + 4));
    }

    // Read power button (polarity per board; X4 active-LOW, de-link active-HIGH)
    const int powerActiveLevel =
        BoardConfig::ACTIVE.input.powerActiveHigh ? HIGH : LOW;
    if (digitalRead(BoardConfig::ACTIVE.input.power) == powerActiveLevel) {
      state |= (1 << BTN_POWER);
    }

    state |= serviceTouch();
    if (s_buttonHook)
      state |= s_buttonHook();
    return state;
  }

  // --- Digital buttons ---
  state = getDigitalState();
  state |= serviceTouch(); // run the touch machine; OR any synthesized button
  if (s_buttonHook)
    state |= s_buttonHook(); // board buttons (e.g. I2C expander)
  return state;
}

InputManager::ButtonHook InputManager::s_buttonHook = nullptr;

void InputManager::beginAsync(const uint8_t taskPriority, const uint32_t pollMs,
                              const uint8_t queueLen) {
  if (_asyncTask)
    return; // already running
  _asyncPollMs = pollMs;
  _asyncQueue = xQueueCreate(queueLen, sizeof(uint8_t));
  if (!_asyncQueue)
    return;
  _asyncTapQueue = xQueueCreate(queueLen, sizeof(float) * 2);
  _asyncSwipeQueue = xQueueCreate(queueLen, sizeof(float) * 4);
  xTaskCreate(asyncTaskTrampoline, "fi_input", 4096, this, taskPriority,
              &_asyncTask);
}

void InputManager::asyncTaskTrampoline(void *self) {
  static_cast<InputManager *>(self)->asyncPoll();
}

void InputManager::asyncPoll() {
  static const uint8_t kButtons[] = {BTN_BACK, BTN_CONFIRM, BTN_LEFT, BTN_RIGHT,
                                     BTN_UP,   BTN_DOWN,    BTN_POWER};
  for (;;) {
    update();
    for (const uint8_t b : kButtons) {
      if (wasPressed(b))
        xQueueSend(_asyncQueue, &b, 0);
    }
    float tap[2];
    if (_asyncTapQueue && wasTouchTap(tap[0], tap[1])) {
      xQueueSend(_asyncTapQueue, tap, 0);
    }
    float swipe[4];
    if (_asyncSwipeQueue && wasSwipe(swipe[0], swipe[1], swipe[2], swipe[3])) {
      xQueueSend(_asyncSwipeQueue, swipe, 0);
    }
    vTaskDelay(pdMS_TO_TICKS(_asyncPollMs));
  }
}

bool InputManager::popPress(uint8_t &button) {
  if (!_asyncQueue)
    return false;
  return xQueueReceive(_asyncQueue, &button, 0) == pdTRUE;
}

bool InputManager::popTouchTap(float &nx, float &ny) {
  if (!_asyncTapQueue)
    return false;
  float tap[2];
  if (xQueueReceive(_asyncTapQueue, tap, 0) != pdTRUE)
    return false;
  nx = tap[0];
  ny = tap[1];
  return true;
}

bool InputManager::popSwipe(float &nxStart, float &nyStart, float &nxEnd,
                            float &nyEnd) {
  if (!_asyncSwipeQueue)
    return false;
  float swipe[4];
  if (xQueueReceive(_asyncSwipeQueue, swipe, 0) != pdTRUE)
    return false;
  nxStart = swipe[0];
  nyStart = swipe[1];
  nxEnd = swipe[2];
  nyEnd = swipe[3];
  return true;
}

bool InputManager::isDigitalPressed(const int8_t pin) const {
  return pin >= 0 && digitalRead(pin) == LOW;
}

uint8_t InputManager::getDigitalState() const {
  uint8_t state = 0;

  if (BoardConfig::ACTIVE.inputStyle !=
          BoardConfig::InputStyle::DigitalConfirmBackHold &&
      BoardConfig::ACTIVE.inputStyle !=
          BoardConfig::InputStyle::DigitalConfirmPowerHold) {
    if (isDigitalPressed(BoardConfig::ACTIVE.input.back))
      state |= (1 << BTN_BACK);
    if (isDigitalPressed(BoardConfig::ACTIVE.input.confirm))
      state |= (1 << BTN_CONFIRM);
  }

  if (isDigitalPressed(BoardConfig::ACTIVE.input.left))
    state |= (1 << BTN_LEFT);
  if (isDigitalPressed(BoardConfig::ACTIVE.input.right))
    state |= (1 << BTN_RIGHT);
  if (isDigitalPressed(BoardConfig::ACTIVE.input.up))
    state |= (1 << BTN_UP);
  if (isDigitalPressed(BoardConfig::ACTIVE.input.down))
    state |= (1 << BTN_DOWN);
  if (isDigitalPressed(BoardConfig::ACTIVE.input.power) &&
      BoardConfig::ACTIVE.inputStyle !=
          BoardConfig::InputStyle::DigitalConfirmBackHold &&
      BoardConfig::ACTIVE.inputStyle !=
          BoardConfig::InputStyle::DigitalConfirmPowerHold) {
    state |= (1 << BTN_POWER);
  }

  return state;
}

void InputManager::applyStateChange(const uint8_t state,
                                    const unsigned long currentTime) {
  pressedEvents = state & ~currentState;
  releasedEvents = currentState & ~state;

  if (pressedEvents > 0 && currentState == 0) {
    buttonPressStart = currentTime;
  }

  if (releasedEvents > 0 && state == 0) {
    buttonPressFinish = currentTime;
  }

  if (pressedEvents & (1 << BTN_POWER)) {
    powerButtonPressStart = currentTime;
  }

  if (releasedEvents & (1 << BTN_POWER)) {
    powerButtonPressFinish = currentTime;
  }

  currentState = state;
  // Keep lastState in sync with the committed state so isDebouncePending() is
  // meaningful on every input style. A no-op for the debounced ADC path (state
  // already equals lastState at commit time), but the hold-style updates call
  // applyStateChange() directly without ever sampling through the debounce.
  lastState = state;
}

void InputManager::updateConfirmBackHold(const unsigned long currentTime) {
  const bool pressed = isDigitalPressed(BoardConfig::ACTIVE.input.confirm);
  const uint8_t nonSharedState = getDigitalState();
  bool emitConfirmClick = false;

  if (pressed && !confirmBackPhysicalPressed) {
    confirmBackPhysicalPressed = true;
    confirmBackLongPressActive = false;
    confirmBackPressStart = currentTime;
  }

  uint8_t nextState = nonSharedState;
  if (pressed && currentTime - confirmBackPressStart >= CONFIRM_BACK_HOLD_MS) {
    confirmBackLongPressActive = true;
    nextState |= (1 << BTN_BACK);
  }

  if (!pressed && confirmBackPhysicalPressed) {
    confirmBackPhysicalPressed = false;
    if (!confirmBackLongPressActive) {
      emitConfirmClick = true;
      buttonPressStart = confirmBackPressStart;
      buttonPressFinish = currentTime;
    }
    confirmBackLongPressActive = false;
  }

  applyStateChange(nextState, currentTime);

  if (emitConfirmClick) {
    pressedEvents |= (1 << BTN_CONFIRM);
    releasedEvents |= (1 << BTN_CONFIRM);
  }
}

void InputManager::updateConfirmPowerHold(const unsigned long currentTime) {
  const int8_t sharedPin = BoardConfig::ACTIVE.input.confirm >= 0
                               ? BoardConfig::ACTIVE.input.confirm
                               : BoardConfig::ACTIVE.input.power;
  const bool pressed = isDigitalPressed(sharedPin);
  uint8_t nonSharedState = getDigitalState();
  nonSharedState |= serviceTouch();
  if (s_buttonHook)
    nonSharedState |= s_buttonHook();
  bool emitConfirmClick = false;

  if (pressed && !confirmPowerPhysicalPressed) {
    confirmPowerPhysicalPressed = true;
    confirmPowerLongPressActive = false;
    confirmPowerPressStart = currentTime;
  }

  uint8_t nextState = nonSharedState;
  if (pressed && s_sharedConfirmPowerShortPressEmitsPower) {
    nextState |= (1 << BTN_POWER);
  } else if (pressed &&
             currentTime - confirmPowerPressStart >= CONFIRM_POWER_HOLD_MS) {
    confirmPowerLongPressActive = true;
    nextState |= (1 << BTN_POWER);
  }

  if (!pressed && confirmPowerPhysicalPressed) {
    confirmPowerPhysicalPressed = false;
    if (!confirmPowerLongPressActive) {
      if (!s_sharedConfirmPowerShortPressEmitsPower) {
        emitConfirmClick = true;
      }
      buttonPressStart = confirmPowerPressStart;
      buttonPressFinish = currentTime;
    }
    confirmPowerLongPressActive = false;
  }

  applyStateChange(nextState, currentTime);

  if (pressedEvents & (1 << BTN_POWER)) {
    powerButtonPressStart = confirmPowerPressStart;
  }

  if (emitConfirmClick) {
    pressedEvents |= (1 << BTN_CONFIRM);
    releasedEvents |= (1 << BTN_CONFIRM);
  }
}

void InputManager::update() {
  const unsigned long currentTime = millis();

  pressedEvents = 0;
  releasedEvents = 0;
  touchPressedEvent =
      false; // one-shot touch coord events, cleared each update()
  touchReleasedEvent = false;
  touchHomeKeyEvent = false;
  touchHomeKeyTapEvent = false;
  touchHomeKeyLongEvent = false;

  if (BoardConfig::ACTIVE.inputStyle ==
      BoardConfig::InputStyle::DigitalConfirmBackHold) {
    updateConfirmBackHold(currentTime);
    return;
  }
  if (BoardConfig::ACTIVE.inputStyle ==
      BoardConfig::InputStyle::DigitalConfirmPowerHold) {
    updateConfirmPowerHold(currentTime);
    return;
  }

  const uint8_t state = getState();

  // Debounce
  if (state != lastState) {
    lastDebounceTime = currentTime;
    lastState = state;
  }

  if ((currentTime - lastDebounceTime) > DEBOUNCE_DELAY) {
    if (state != currentState) {
      applyStateChange(state, currentTime);
    }
  }
}

bool InputManager::isPressed(const uint8_t buttonIndex) const {
  return currentState & (1 << buttonIndex);
}

bool InputManager::wasPressed(const uint8_t buttonIndex) const {
  return pressedEvents & (1 << buttonIndex);
}

bool InputManager::wasAnyPressed() const { return pressedEvents > 0; }

bool InputManager::wasReleased(const uint8_t buttonIndex) const {
  return releasedEvents & (1 << buttonIndex);
}

bool InputManager::wasAnyReleased() const { return releasedEvents > 0; }

void InputManager::clearOneShotEdges() {
  // 一次性边沿: 这些会在 update() 开头被清零, 清掉它们等价于"本帧之后这个沿不再存在"。
  pressedEvents = 0;
  releasedEvents = 0;
  touchPressedEvent = false;
  touchReleasedEvent = false;
  touchHomeKeyEvent = false;
  touchHomeKeyTapEvent = false;
  touchHomeKeyLongEvent = false;
  // 注意: 不碰 currentState / touchPressed / touchHomeKeyDown(电平态), 长按跨切换仍由 isPressed 反映。
}

// 【作用】恢复本帧由 E39P1Touch.cpp::feedTouch() 注入后被"额外 update()"清掉的触摸边沿。
//   e39p1_touch 的触摸数据由桥接层每主循环帧喂一次(在 gpio.update() 之后),
//   InputManager::update() 开头的清零对它是【破坏性】的 —— 普通界面每帧只调一次
//   update() 无碍, 但 PhoneTransferActivity / CrossPointWebServerActivity 的
//   handleClient() 紧循环里每 64 次迭代额外调一次 mappedInput.update(), 于是本帧
//   touchReleasedEvent 在 Activity 查 wasScreenTapped() 之前就没了。
// 【入参】pressedEdge/releasedEdge —— update() 之前保存的 bool 边沿值(true=有边沿)。
// 【返回值】无。只写两个 one-shot 标志; 坐标(touchDownPoint/touchUpPoint)、
//   touchMovedBeyondTapSlop、lastTouchHeldDurationMs 均不改动, tap 判据保持原样。
void InputManager::restoreTouchEdges(const bool pressedEdge, const bool releasedEdge) {
  touchPressedEvent = pressedEdge;
  touchReleasedEvent = releasedEdge;
}

unsigned long InputManager::getHeldTime() const {
  // Still hold a button
  if (currentState > 0) {
    return millis() - buttonPressStart;
  }

  return buttonPressFinish - buttonPressStart;
}

unsigned long InputManager::getPowerButtonHeldTime() const {
  if (isPressed(BTN_POWER)) {
    return millis() - powerButtonPressStart;
  }

  return powerButtonPressFinish - powerButtonPressStart;
}

const char *InputManager::getButtonName(const uint8_t buttonIndex) {
  if (buttonIndex <= BTN_POWER) {
    return BUTTON_NAMES[buttonIndex];
  }
  return "Unknown";
}

bool InputManager::s_sharedConfirmPowerShortPressEmitsPower = false;

bool InputManager::isPowerButtonPressed() const { return isPressed(BTN_POWER); }

// ============================================================================
// Capacitive touch
//
// The public touch API is always available. Compiled only when
// FREEINK_CAP_TOUCH is set; the backend dispatches on
// BoardConfig::ACTIVE.touch.controller:
//   * CHSC6x (Murphy M3) — IRQ-driven, hand-rolled 16-byte frame decode.
//   * GT911  (LilyGo)    — polled status/point registers over I2C.
// Coordinates are delivered raw-panel-oriented; the app owns rotation.
// ============================================================================

bool InputManager::hasTouch() const {
#if FREEINK_CAP_TOUCH
  return touchDataEnabled;
#else
  return false; // touch code not compiled in (FREEINK_CAP_TOUCH=0)
#endif
}

InputManager::TouchPoint InputManager::getTouchPoint() const {
  return touchPoint;
}
bool InputManager::isTouchPressed() const { return touchPressed; }
bool InputManager::wasTouchPressed() const { return touchPressedEvent; }
bool InputManager::wasTouchReleased() const { return touchReleasedEvent; }

bool InputManager::wasTouchTap(float &nx, float &ny) const {
#if FREEINK_CAP_TOUCH
  if (!touchReleasedEvent)
    return false;
  if (touchMovedBeyondTapSlop)
    return false;
  // [2026-11-14 滑动误触发点击修复] 三重否决, 任何一条成立都不再产生 tap:
  //   ① 超长按(>2s)的静止接触: log 中 3.2s/3.3s/7.1s 按住后抬指误 toggle 开关。
  //      2s 上限保留所有已注册的长按语义(最长 GO_HOME_MS=1000)。
  //   ② 起止位移达到 swipe 阈值(>=60px): 即使拖动锁存被分段重置过, 滑动也绝不算 tap。
  //   ③ 上面的 touchMovedBeyondTapSlop(原有)。
  if (lastTouchHeldDurationMs > TOUCH_TAP_MAX_MS)
    return false;
  const int dx =
      static_cast<int>(touchUpPoint.x) - static_cast<int>(touchDownPoint.x);
  const int dy =
      static_cast<int>(touchUpPoint.y) - static_cast<int>(touchDownPoint.y);
  if (absInt(dx) >= TOUCH_SWIPE_MIN_PX || absInt(dy) >= TOUCH_SWIPE_MIN_PX)
    return false;
  // Tap position = the FIRST contact sample (touch-down), not the last: the
  // reported centroid drifts 10-20px as a finger rolls off during lift, which
  // made small targets (steppers) feel unreliable with release-point routing.
  // A tap routes to where the user touched, not where the finger let go.
  const auto &t = BoardConfig::ACTIVE.touch;
  const uint16_t w = (t.rawMaxX > t.rawMinX)
                         ? static_cast<uint16_t>(t.rawMaxX - t.rawMinX)
                         : 1;
  const uint16_t h = (t.rawMaxY > t.rawMinY)
                         ? static_cast<uint16_t>(t.rawMaxY - t.rawMinY)
                         : 1;
  float x = static_cast<float>(touchDownPoint.x) / w;
  float y = static_cast<float>(touchDownPoint.y) / h;
  nx = x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x);
  ny = y < 0.0f ? 0.0f : (y > 1.0f ? 1.0f : y);
  return true;
#else
  (void)nx;
  (void)ny;
  return false;
#endif
}

bool InputManager::wasTouchPressedAt(float &nx, float &ny) const {
#if FREEINK_CAP_TOUCH
  // Press-edge analogue of wasTouchTap: true on the frame a touch begins,
  // writing the touch-down position normalized 0..1 in the panel's native
  // frame. Lets the app highlight what's under the finger on touch-down (before
  // release).
  if (!touchPressedEvent)
    return false;
  const auto &t = BoardConfig::ACTIVE.touch;
  const uint16_t w = (t.rawMaxX > t.rawMinX)
                         ? static_cast<uint16_t>(t.rawMaxX - t.rawMinX)
                         : 1;
  const uint16_t h = (t.rawMaxY > t.rawMinY)
                         ? static_cast<uint16_t>(t.rawMaxY - t.rawMinY)
                         : 1;
  float x = static_cast<float>(touchDownPoint.x) / w;
  float y = static_cast<float>(touchDownPoint.y) / h;
  nx = x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x);
  ny = y < 0.0f ? 0.0f : (y > 1.0f ? 1.0f : y);
  return true;
#else
  (void)nx;
  (void)ny;
  return false;
#endif
}

bool InputManager::isTouchTapCandidate(float &nx, float &ny,
                                       unsigned long &heldMs) const {
#if FREEINK_CAP_TOUCH
  if (!touchPressed || touchMovedBeyondTapSlop)
    return false;
  // [2026-11-14 滑动误触发点击修复] "拖动意图"闸门: 一旦当前接触点相对落点位移
  //   超过 TOUCH_DRAG_INTENT_PX(12px), 立刻不再算 tap 候选 —— 列表/菜单的
  //   wasScreenTouchDown 选中/高亮就不会在滑动过程中跟着手指跑。
  //   用 touchPoint(每帧最新采样)而非 touchUpPoint(仅拖动分支更新)保证单帧快扫也能拦住。
  //   注意: 这里只否决"按下高亮"这类非激活反馈; 真正的 tap 激活仍由 wasTouchTap 的
  //   28px slop 判定, 抬指质心漂移 10-20px 的正常点击不受影响。
  const int dragDx =
      static_cast<int>(touchPoint.x) - static_cast<int>(touchDownPoint.x);
  const int dragDy =
      static_cast<int>(touchPoint.y) - static_cast<int>(touchDownPoint.y);
  if (absInt(dragDx) > TOUCH_DRAG_INTENT_PX ||
      absInt(dragDy) > TOUCH_DRAG_INTENT_PX)
    return false;
  const auto &t = BoardConfig::ACTIVE.touch;
  const uint16_t w = (t.rawMaxX > t.rawMinX)
                         ? static_cast<uint16_t>(t.rawMaxX - t.rawMinX)
                         : 1;
  const uint16_t h = (t.rawMaxY > t.rawMinY)
                         ? static_cast<uint16_t>(t.rawMaxY - t.rawMinY)
                         : 1;
  float x = static_cast<float>(touchDownPoint.x) / w;
  float y = static_cast<float>(touchDownPoint.y) / h;
  nx = x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x);
  ny = y < 0.0f ? 0.0f : (y > 1.0f ? 1.0f : y);
  heldMs = millis() - touchDownPoint.timestamp;
  return true;
#else
  (void)nx;
  (void)ny;
  (void)heldMs;
  return false;
#endif
}

bool InputManager::isTouchHeldAt(float &nx, float &ny) const {
#if FREEINK_CAP_TOUCH
  // Live drag tracking: the latest contact sample (touchUpPoint is refreshed on
  // every sample while pressed), with no tap-slop gate.
  if (!touchPressed)
    return false;
  const auto &t = BoardConfig::ACTIVE.touch;
  const uint16_t w = (t.rawMaxX > t.rawMinX)
                         ? static_cast<uint16_t>(t.rawMaxX - t.rawMinX)
                         : 1;
  const uint16_t h = (t.rawMaxY > t.rawMinY)
                         ? static_cast<uint16_t>(t.rawMaxY - t.rawMinY)
                         : 1;
  float x = static_cast<float>(touchUpPoint.x) / w;
  float y = static_cast<float>(touchUpPoint.y) / h;
  nx = x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x);
  ny = y < 0.0f ? 0.0f : (y > 1.0f ? 1.0f : y);
  return true;
#else
  (void)nx;
  (void)ny;
  return false;
#endif
}

unsigned long InputManager::lastTouchHeldMs() const {
#if FREEINK_CAP_TOUCH
  return lastTouchHeldDurationMs;
#else
  return 0;
#endif
}

bool InputManager::wasTouchActivity() const {
#if FREEINK_CAP_TOUCH
  return touchPressedEvent || touchReleasedEvent;
#else
  return false;
#endif
}

bool InputManager::wasSwipe(float &nxStart, float &nyStart, float &nxEnd,
                            float &nyEnd) const {
#if FREEINK_CAP_TOUCH
  if (!touchReleasedEvent)
    return false;
  // A flick: travelled past a distance threshold within a time window. Distance
  // is measured in native px; the dominant axis is left to the app (after
  // mapping to its logical frame).
  if (lastTouchHeldDurationMs > TOUCH_SWIPE_MAX_MS)
    return false;
  const int dx =
      static_cast<int>(touchUpPoint.x) - static_cast<int>(touchDownPoint.x);
  const int dy =
      static_cast<int>(touchUpPoint.y) - static_cast<int>(touchDownPoint.y);
  const int adx = absInt(dx);
  const int ady = absInt(dy);
  if (adx < TOUCH_SWIPE_MIN_PX && ady < TOUCH_SWIPE_MIN_PX)
    return false;
  const auto &t = BoardConfig::ACTIVE.touch;
  const uint16_t w = (t.rawMaxX > t.rawMinX)
                         ? static_cast<uint16_t>(t.rawMaxX - t.rawMinX)
                         : 1;
  const uint16_t h = (t.rawMaxY > t.rawMinY)
                         ? static_cast<uint16_t>(t.rawMaxY - t.rawMinY)
                         : 1;
  auto clamp01 = [](float v) {
    return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
  };
  nxStart = clamp01(static_cast<float>(touchDownPoint.x) / w);
  nyStart = clamp01(static_cast<float>(touchDownPoint.y) / h);
  nxEnd = clamp01(static_cast<float>(touchUpPoint.x) / w);
  nyEnd = clamp01(static_cast<float>(touchUpPoint.y) / h);
  return true;
#else
  (void)nxStart;
  (void)nyStart;
  (void)nxEnd;
  (void)nyEnd;
  return false;
#endif
}

bool InputManager::wasHomeKeyPressed() const { return touchHomeKeyEvent; }

bool InputManager::wasHomeKeyTapped() const { return touchHomeKeyTapEvent; }

bool InputManager::wasHomeKeyLongPressed() const {
  return touchHomeKeyLongEvent;
}


uint8_t InputManager::serviceTouch() {
#if FREEINK_CAP_TOUCH
  if (!touchDataEnabled) {
    return 0;
  }
  const unsigned long now = millis();
  const auto &t = BoardConfig::ACTIVE.touch;

  if (t.controller == BoardConfig::TouchController::Gt911) {
    pollGt911(now);
  } else if (t.controller == BoardConfig::TouchController::Hynitron) {
    pollHynitron(now);
  } else {
    updateTouchFromIrq(now, 0); // detection polls I2C; the IRQ is unused now
    // Synthesized confirm tracks an actually-detected press, not the IRQ line.
    if (touchPressedEvent)
      touchIrqPulseUntil = now + TOUCH_IRQ_PULSE_MS;
  }

  return (t.synthesizeConfirm && now < touchIrqPulseUntil) ? (1 << BTN_CONFIRM)
                                                           : 0;
#else
  return 0;
#endif
}

#if FREEINK_CAP_TOUCH

void InputManager::updateTouchFromIrq(const unsigned long now,
                                      const int irqRaw) {
  // Poll the controller over I2C on a fixed cadence, independent of the IRQ.
  // The CHSC6x IRQ is a brief (~24ms) pulse at touch-down, not a level held for
  // the contact, so edge/level-gated reads missed quick taps. readChsc6xPoint
  // only returns true for a real touch (data[3] touch bit), so polling can't
  // latch the idle phantom frame. A valid read sets the press and refreshes the
  // release deadline; once reads stop coming, the touch releases after a short
  // hold-over.
  (void)irqRaw;
  if (now >= touchReadAt) {
    touchReadAt = now + TOUCH_SAMPLE_DELAY_MS;
    TouchPoint point = {false, 0, 0, 0};
    if (readChsc6xPoint(point)) {
      touchPoint = point;
      if (!touchPressed) {
        touchPressed = true;
        touchPressedEvent = true;
        touchDownPoint = point; // first contact sample, used for tap routing
        touchUpPoint = point;
        touchMovedBeyondTapSlop = false;
      } else {
        touchUpPoint = point;
        const int dx = static_cast<int>(touchUpPoint.x) -
                       static_cast<int>(touchDownPoint.x);
        const int dy = static_cast<int>(touchUpPoint.y) -
                       static_cast<int>(touchDownPoint.y);
        if (absInt(dx) > TOUCH_TAP_SLOP_PX || absInt(dy) > TOUCH_TAP_SLOP_PX) {
          touchMovedBeyondTapSlop = true;
        }
      }
      touchReleaseAt = now + TOUCH_IRQ_PULSE_MS;
    }
  }

  if (touchPressed && now >= touchReleaseAt) {
    touchPressed = false;
    touchReleasedEvent = true;
    lastTouchHeldDurationMs = now - touchDownPoint.timestamp;
  }
}

bool InputManager::readChsc6xPoint(TouchPoint &point) {
  const uint8_t addr = BoardConfig::ACTIVE.touch.i2cAddress;
  Wire.beginTransmission(addr);
  Wire.write(TOUCH_READ_COMMAND);
  if (Wire.endTransmission(false) != 0) {
    return false;
  }

  uint8_t data[TOUCH_FRAME_SIZE] = {};
  const uint8_t received =
      Wire.requestFrom(addr, TOUCH_FRAME_SIZE, static_cast<uint8_t>(true));
  if (received != TOUCH_FRAME_SIZE) {
    while (Wire.available())
      Wire.read();
    return false;
  }
  for (uint8_t i = 0; i < TOUCH_FRAME_SIZE; ++i) {
    data[i] = Wire.read();
  }
  return decodeChsc6xFrame(data, TOUCH_FRAME_SIZE, point);
}

bool InputManager::decodeChsc6xFrame(const uint8_t *data, const size_t len,
                                     TouchPoint &point) const {
  if (len < 7) {
    return false;
  }
  // data[3] bit 7 is the touch-present flag: 0x80 while a finger is down, 0x00
  // when idle. The controller keeps returning a stale coordinate frame between
  // touches, so without this gate every read looks like a phantom touch (which
  // is why polling reported a fixed point and IRQ-gated reads were needed to
  // dodge it). Release transitions briefly show 0x40/0xff — both fail this test
  // or the coordinate sanity check below.
  if ((data[3] & 0x80) == 0) {
    return false;
  }
  const uint16_t rawX = data[4]; // X: one byte
  const uint16_t rawY =
      (static_cast<uint16_t>(data[5]) << 8) | data[6]; // Y: 16-bit big-endian
  if ((rawX == 0 && rawY == 0) || (rawX == 0xff && rawY == 0xffff)) {
    return false;
  }
  const auto &t = BoardConfig::ACTIVE.touch;
  point.valid = true;
  // Panel-native coordinates (the calibrated raw range, in the touch panel's
  // own orientation); the app maps to its display/logical frame. See the touch
  // note in the README.
  point.x = mapTouchAxis(rawX, t.rawMinX, t.rawMaxX, t.rawMaxX - t.rawMinX);
  point.y = mapTouchAxis(rawY, t.rawMinY, t.rawMaxY, t.rawMaxY - t.rawMinY);
  point.timestamp = millis();
  return true;
}

uint16_t InputManager::mapTouchAxis(uint16_t raw, const uint16_t rawMin,
                                    const uint16_t rawMax,
                                    const uint16_t outMax) const {
  if (raw <= rawMin)
    return 0;
  if (raw >= rawMax)
    return outMax;
  return static_cast<uint32_t>(raw - rawMin) * outMax / (rawMax - rawMin);
}

// --- GT911 (LilyGo) ---------------------------------------------------------

bool InputManager::gt911ReadReg(const uint16_t reg, uint8_t *buf,
                                const uint8_t len) {
  Wire.beginTransmission(gt911Addr);
  Wire.write(static_cast<uint8_t>(reg >> 8));
  Wire.write(static_cast<uint8_t>(reg & 0xFF));
  if (Wire.endTransmission(false) != 0) {
    return false;
  }
  const uint8_t got =
      Wire.requestFrom(gt911Addr, len, static_cast<uint8_t>(true));
  if (got != len) {
    while (Wire.available())
      Wire.read();
    return false;
  }
  for (uint8_t i = 0; i < len; ++i) {
    buf[i] = Wire.read();
  }
  return true;
}

void InputManager::gt911ClearStatus() {
  Wire.beginTransmission(gt911Addr);
  Wire.write(0x81);
  Wire.write(0x4E);
  Wire.write(static_cast<uint8_t>(0x00));
  Wire.endTransmission();
}

void InputManager::pollGt911(const unsigned long now) {
  if (gt911Addr == 0) {
    return;
  }
  uint8_t status = 0;
  if (!gt911ReadReg(0x814E, &status, 1)) {
    return;
  }

  // Capacitive home key long-press (status bit 0x10). Fire from the LATCHED
  // down-state + wall clock, BEFORE the buffer-ready gate below: a motionless
  // hold stops producing new-data frames (0x80 stays clear), so gating the hold
  // timer on fresh frames would never let it cross the threshold. The
  // press/release EDGES still come from fresh frames (handled after the gate).
  if (touchHomeKeyDown && !touchHomeKeyLongFired &&
      now - touchHomeKeyDownAt >= HOME_KEY_LONG_PRESS_MS) {
    touchHomeKeyLongEvent = true; // crossed the threshold (a hold shortcut)
    touchHomeKeyLongFired =
        true; // once per hold; also suppresses the release tap
  }

  if (!(status & 0x80)) { // buffer not ready
    return;
  }

  // Home-key press/release edges (need a fresh frame). Short tap = primary
  // "home" action, fires on release; the long hold above suppresses it.
  const bool homeKeyDown = (status & 0x10) != 0;
  if (homeKeyDown && !touchHomeKeyDown) { // press edge
    touchHomeKeyEvent = true;
    touchHomeKeyDownAt = now;
    touchHomeKeyLongFired = false;
  } else if (!homeKeyDown && touchHomeKeyDown && !touchHomeKeyLongFired) {
    touchHomeKeyTapEvent = true; // release edge of a short press
  }
  touchHomeKeyDown = homeKeyDown;

  const uint8_t count = status & 0x0F;
  if (count > 0) {
    uint8_t pt[8] = {};
    if (gt911ReadReg(0x8150, pt, 8)) {
      // Coordinate bytes start at 0 (no track-id, e.g. M5Paper) or 1 (datasheet
      // standard, e.g. LilyGo) depending on the board's GT911 config.
      const uint8_t o = BoardConfig::ACTIVE.touch.gt911CoordsAtByte0 ? 0 : 1;
      const uint16_t rawX = static_cast<uint16_t>(pt[o]) |
                            (static_cast<uint16_t>(pt[o + 1]) << 8);
      const uint16_t rawY = static_cast<uint16_t>(pt[o + 2]) |
                            (static_cast<uint16_t>(pt[o + 3]) << 8);
      const auto &t = BoardConfig::ACTIVE.touch;
      touchPoint.valid = true;
      // Panel-native coordinates (calibrated raw range, touch panel's
      // orientation); the app maps to its display/logical frame. Correct
      // digitizer mounting so the touch frame matches the display NATIVE
      // (panel) frame before any orientation mapping: swap axes first (rotated
      // 90° sensor), then map with the panel-axis ranges, then per-axis flip.
      const uint16_t sx = t.swapXY ? rawY : rawX;
      const uint16_t sy = t.swapXY ? rawX : rawY;
      touchPoint.x =
          mapTouchAxis(sx, t.rawMinX, t.rawMaxX, t.rawMaxX - t.rawMinX);
      touchPoint.y =
          mapTouchAxis(sy, t.rawMinY, t.rawMaxY, t.rawMaxY - t.rawMinY);
      if (t.flipX)
        touchPoint.x =
            static_cast<uint16_t>((t.rawMaxX - t.rawMinX) - touchPoint.x);
      if (t.flipY)
        touchPoint.y =
            static_cast<uint16_t>((t.rawMaxY - t.rawMinY) - touchPoint.y);
      touchPoint.timestamp = now;
      if (!touchPressed) {
        touchPressedEvent = true;
        touchDownPoint = touchPoint; // first contact sample, used for tap
                                     // routing (wasTouchTap)
        touchMovedBeyondTapSlop = false;
      }
      touchUpPoint = touchPoint;
      const int dx =
          static_cast<int>(touchUpPoint.x) - static_cast<int>(touchDownPoint.x);
      const int dy =
          static_cast<int>(touchUpPoint.y) - static_cast<int>(touchDownPoint.y);
      if (absInt(dx) > TOUCH_TAP_SLOP_PX || absInt(dy) > TOUCH_TAP_SLOP_PX) {
        touchMovedBeyondTapSlop = true;
      }
#ifdef TOUCH_PROBE_DEBUG
      if (!touchPressed)
        touchDebugPrintf("[touch] press pt=[%02X %02X %02X %02X %02X %02X %02X "
                         "%02X] raw=(%u,%u) mapped=(%u,%u)\n",
                         pt[0], pt[1], pt[2], pt[3], pt[4], pt[5], pt[6], pt[7],
                         rawX, rawY, touchPoint.x, touchPoint.y);
#endif
      touchPressed = true;
    }
  } else {
    if (touchPressed) {
      touchReleasedEvent = true;
      lastTouchHeldDurationMs = now - touchDownPoint.timestamp;
      touchUpPoint = touchPoint; // last contact sample, used for swipe routing
    }
    touchPressed = false;
    touchPoint.valid = false;
  }

  gt911ClearStatus(); // GT911 requires clearing 0x814E after each read
}

// --- Hynitron CST836U (E39P1) ----------------------------------------------
//
// Polled read of the report register 0x00. The controller returns a 3-byte
// header followed by up to two 6-byte point descriptors. Per the e39p1
// cst7xx_report protocol:
//   rep_num  = buf[2] & 0x0F
//   per point (base = 3 + i*6):
//     event   = buf[base+0] & 0xC0          (0x40 = touch down)
//     pos_x   = ((buf[base+0] & 0x0F) << 8) | buf[base+1]
//     pos_y   = ((buf[base+2] & 0x0F) << 8) | buf[base+3]
// We drive the same touch state machine the other backends use, so tap/swipe/
// synthesize-confirm all behave identically across controllers.
void InputManager::pollHynitron(const unsigned long now) {
  if (hynitronAddr == 0) {
    return;
  }
  const uint8_t addr = hynitronAddr;

  // Write the report register address, then read 15 bytes (3 header + 2*6).
  Wire.beginTransmission(addr);
  Wire.write(0x00);
  if (Wire.endTransmission(false) != 0) {
    return;
  }
  uint8_t buf[15] = {};
  const uint8_t received =
      Wire.requestFrom(addr, static_cast<uint8_t>(15), static_cast<uint8_t>(true));
  if (received != 15) {
    while (Wire.available())
      Wire.read();
    return;
  }
  for (uint8_t i = 0; i < 15; ++i) {
    buf[i] = Wire.read();
  }

  const int repNum = buf[2] & 0x0F;
  if (repNum == 0) {
    if (touchPressed) {
      touchReleasedEvent = true;
      lastTouchHeldDurationMs = now - touchDownPoint.timestamp;
      touchUpPoint = touchPoint; // last contact sample, used for swipe routing
    }
    touchPressed = false;
    touchPoint.valid = false;
    return;
  }

  // Use the first reported point (point 0).
  const uint8_t b0 = buf[3];
  const uint8_t b1 = buf[4];
  const uint8_t b2 = buf[5];
  const uint8_t b3 = buf[6];
  const uint16_t rawX = (static_cast<uint16_t>(b0 & 0x0F) << 8) | b1;
  const uint16_t rawY = (static_cast<uint16_t>(b2 & 0x0F) << 8) | b3;

  const auto &t = BoardConfig::ACTIVE.touch;
  TouchPoint point = {true, 0, 0, now};
  // Panel-native coordinates (calibrated raw range, touch panel's orientation);
  // the app maps to its display/logical frame. Correct digitizer mounting with
  // swap-axes first, then per-axis flip, like the GT911 backend.
  const uint16_t sx = t.swapXY ? rawY : rawX;
  const uint16_t sy = t.swapXY ? rawX : rawY;
  point.x = mapTouchAxis(sx, t.rawMinX, t.rawMaxX, t.rawMaxX - t.rawMinX);
  point.y = mapTouchAxis(sy, t.rawMinY, t.rawMaxY, t.rawMaxY - t.rawMinY);
  if (t.flipX)
    point.x = static_cast<uint16_t>((t.rawMaxX - t.rawMinX) - point.x);
  if (t.flipY)
    point.y = static_cast<uint16_t>((t.rawMaxY - t.rawMinY) - point.y);
  touchPoint = point;

  if (!touchPressed) {
    touchPressed = true;
    touchPressedEvent = true;
    touchDownPoint = point; // first contact sample, used for tap routing
    touchMovedBeyondTapSlop = false;
  } else {
    touchUpPoint = point;
    const int dx =
        static_cast<int>(touchUpPoint.x) - static_cast<int>(touchDownPoint.x);
    const int dy =
        static_cast<int>(touchUpPoint.y) - static_cast<int>(touchDownPoint.y);
    if (absInt(dx) > TOUCH_TAP_SLOP_PX || absInt(dy) > TOUCH_TAP_SLOP_PX) {
      touchMovedBeyondTapSlop = true;
    }
  }
}

// e39p1_touch 桥接接口: 外部 Hynitron CST826 驱动把触摸点注入本状态机(详见头文件注释)。
// 协议与 pollHynitron() 一致——仅 I2C 读取由外部驱动完成, 这里只维护触摸状态机。
void InputManager::feedTouch(bool down, uint16_t rawX, uint16_t rawY) {
  const unsigned long now = millis();
  const auto &t = BoardConfig::ACTIVE.touch;
  TouchPoint point = {true, 0, 0, now};
  // 调用方(参考驱动)已在其 ISR 内完成 swap_xy, 故此处 TouchConfig 用 swapXY=false, 不再二次 swap;
  // 仅按面板原始量程归一化(横屏 768x552 → rawMaxX=767 / rawMaxY=551)。
  point.x = mapTouchAxis(rawX, t.rawMinX, t.rawMaxX, t.rawMaxX - t.rawMinX);
  point.y = mapTouchAxis(rawY, t.rawMinY, t.rawMaxY, t.rawMaxY - t.rawMinY);
  if (t.flipX) point.x = static_cast<uint16_t>((t.rawMaxX - t.rawMinX) - point.x);
  if (t.flipY) point.y = static_cast<uint16_t>((t.rawMaxY - t.rawMinY) - point.y);
  touchPoint = point;

  // [幻影修复 2026-11-04] 旧代码这里没有 down 条件: e39p1TouchPoll() 空闲时每帧喂
  //   feedTouch(false, x, y), 旧逻辑每帧都会走"按下沿"(touchPressed=true) 紧接着走下面的
  //   释放分支(touchReleasedEvent=true) —— 空闲期每帧凭空造一对 press/release 边沿。
  //   wasSwipe()/wasTouchTap() 据此每帧触发, touchUpPoint 又停留在旧值(快速抬指时从未被
  //   跟手分支更新), 与新按下点相减得到恒定方向的假滑动 → 首页"选项自动循环切换"
  //   (Home selected index saved 以 ~14ms 刷屏)。修复: 按下沿必须由 down=true 驱动,
  //   down=false 且未按下时空转返回, 不产生任何边沿。
  if (down && !touchPressed) {
    // [2026-11-14 滑动误触发点击修复] 手势续段(joined gesture):
    //   CST826 在拖动/长按时会闪断 rep_num==0 超过桥接层的 40ms 去抖窗口, 一次手势被拆成
    //   多段"按下→松开"。旧代码每个新按下沿都重置 touchDownPoint + touchMovedBeyondTapSlop,
    //   于是末段(起止位移常 <28px)丢掉拖动锁存被判成 tap → 设置项被误 toggle、列表误选中。
    //   判定: 上一段松开时刻 = 上段落点时间戳 + 上段持续时长(无需新增成员变量);
    //         若上一段"不是干净 tap"(拖动过 或 超长按)且间隔 <= TOUCH_GESTURE_JOIN_MS,
    //         视为同一次手势续段 —— 保留原落点与拖动锁存, 绝不重新变成 tap 候选。
    //   反之(干净短 tap 后的快速连点)不接续, 两次点击仍是两次 tap。
    const unsigned long prevReleaseMs =
        touchDownPoint.timestamp + lastTouchHeldDurationMs;
    const bool prevWasNonTap =
        touchMovedBeyondTapSlop || lastTouchHeldDurationMs > TOUCH_TAP_MAX_MS;
    const int gapDx = absInt(static_cast<int>(point.x) -
                            static_cast<int>(touchUpPoint.x));
    const int gapDy = absInt(static_cast<int>(point.y) -
                            static_cast<int>(touchUpPoint.y));
    const bool resumedNearLastPoint =
        gapDx <= TOUCH_GESTURE_JOIN_MAX_PX && gapDy <= TOUCH_GESTURE_JOIN_MAX_PX;
    const bool joined = touchDownPoint.valid && prevWasNonTap &&
                        resumedNearLastPoint &&
                        (now - prevReleaseMs) <= TOUCH_GESTURE_JOIN_MS;
    touchPressed = true;
    touchPressedEvent = true;                  // 一次性按下边沿
    if (!joined) {
      touchDownPoint = point;                  // tap 路由用: 落点=按下处
      touchMovedBeyondTapSlop = false;
    }
    // 单帧接触/续段都补齐端点: 旧实现按下沿不写 touchUpPoint, 快速轻扫会拿陈旧端点算假 swipe
    touchUpPoint = point;
  } else if (down && touchPressed) {
    touchUpPoint = point;                       // 持续接触: 跟手坐标(拖拽)
    const int dx = static_cast<int>(touchUpPoint.x) - static_cast<int>(touchDownPoint.x);
    const int dy = static_cast<int>(touchUpPoint.y) - static_cast<int>(touchDownPoint.y);
    if (absInt(dx) > TOUCH_TAP_SLOP_PX || absInt(dy) > TOUCH_TAP_SLOP_PX)
      touchMovedBeyondTapSlop = true;
  }

  if (!down && touchPressed) {                  // 仅"已按下→松开"转跳发 release, 避免空闲帧重复触发
    // 释放点=最后接触点(与 pollHynitron L1144 同语义): 单帧快速 tap 时 touchUpPoint 从未
    // 被跟手分支更新过, 若不在此补齐, wasSwipe 会拿陈旧 touchUpPoint(如开机零值 (0,0))
    // 与 touchDownPoint 相减, 把一次普通 tap 误判成 ≥60px 的方向性滑动。
    touchUpPoint = point;
    // [滑动误判修复 2026-11-04] 单帧接触(整个手势只被采样到 1 帧)时跟手分支从未运行,
    //   touchMovedBeyondTapSlop 保持 false —— 若该帧内手指已位移很大(快速轻扫), 会被
    //   wasTouchTap 误判成 tap(阅读器一滑翻页/透传)。松开时按起止位移补一次 slop 校验:
    //   超 TOUCH_TAP_SLOP_PX 就标记为移动, 使其不算 tap(仍可被 wasSwipe 按 ≥60px 识别)。
    //   正常 tap 起止同点(latch 语义), delta≈0, 不受影响。
    {
      const int dx = static_cast<int>(touchUpPoint.x) - static_cast<int>(touchDownPoint.x);
      const int dy = static_cast<int>(touchUpPoint.y) - static_cast<int>(touchDownPoint.y);
      if (absInt(dx) > TOUCH_TAP_SLOP_PX || absInt(dy) > TOUCH_TAP_SLOP_PX)
        touchMovedBeyondTapSlop = true;
    }
    touchPressed = false;
    touchReleasedEvent = true;                  // 一次性松开边沿(wasTouchTap 据此触发)
    lastTouchHeldDurationMs = now - touchDownPoint.timestamp;
    // [2026-11-14] 留一行取证日志: 拖动/超长按的松开明确标注"已抑制 tap", 便于实机复核。
    //   普通短 tap 不打, 不刷屏。
    if (touchMovedBeyondTapSlop || lastTouchHeldDurationMs > TOUCH_TAP_MAX_MS) {
      Serial.printf("[TOUCH] gesture release: drag=%d held=%lums -> tap suppressed\n",
                    (int)touchMovedBeyondTapSlop, lastTouchHeldDurationMs);
    }
  }
}

#endif // FREEINK_CAP_TOUCH
