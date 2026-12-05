// e39p1_touch 桥接层实现 — 详见 E39P1Touch.h。
#include "E39P1Touch.h"

#ifdef ENABLE_E39P1_TOUCH
#include <Arduino.h>        // millis(): 心跳/边沿计时(loop 内每帧调用)
#include <Logging.h>         // LOG_INF / LOG_ERR: 固件串口日志(ESP_LOG* 被固件静默, 必须用这套)
#include "InputManager.h"    // 固件触摸状态机(注入目标): feedTouch / getInstance
#include "touch/hyn_core.h"  // 参考驱动 API: touch_init / touch_get_data / struct hyn_ts_data
                             //   (hyn_core.h 内含 hyn_cfg.h → TOUCH_PIN_RST / TOUCH_I2C_* 宏可见)
#include "BoardConfig.h"     // BoardConfig::ACTIVE.display.powerEnable: 屏电源轨引脚(e39p1 = GPIO12)

// 跨帧锁存按下态: rp_buf 由驱动 ISR 在每次触摸 IRQ 后刷新; 一旦探测到按下即锁存,
// 直到观测到一帧"无点"(rep_num==0)才在本帧发 release 并清锁存。这样即便 loop 因
// e-ink 刷新被阻塞、短于一次轮询间隔的点也能被捕获(tap 不丢)。
static bool s_latchedDown = false;
static uint16_t s_latchX = 0;
static uint16_t s_latchY = 0;

// [滑动分段修复 2026-11-04] CST826 在快速滑动/点按时触摸报告会"闪断": 中途冒出 1~2 帧
//   rep_num==0(手指并未离开), 旧逻辑见零即发 release → 一次手势被拆成多段"按下→松开"。
//   每段位移 < TOUCH_TAP_SLOP_PX(28px) 都被判成独立 tap → 阅读器"一滑翻两页"、
//   "点击透传到下一个 Activity"(第一段 tap 激活切换, 第二段 tap 落进新 Activity 再触发)。
//   修复: release 必须等 rep_num 连续为 0 达 TOUCH_RELEASE_DEBOUNCE_MS 才发; 40ms 内的
//   闪断全部桥接回同一次接触(桥接期间 down 保持 true, 坐标沿用最后接触点, slop 不误增)。
//   代价: 真实抬指的 release 延迟 ≤40ms, tap 手感无感知。
static unsigned long s_lastContactMs = 0;   // 最后一次观测到 rep_num>0 的时刻
static const unsigned long TOUCH_RELEASE_DEBOUNCE_MS = 40;
// [2026-11-14 滑动误触发点击修复] 拖动/长按住中的闪断窗口比短按长得多(实测 >40ms)。
//   仅当 InputManager 判定当前接触"不是干净 tap"时改用 180ms 去抖, 把一次手势的
//   rep_num==0 闪断全部桥接回同一次接触, 不再拆出"短位移末段"被误判成 tap。
//   普通短按仍走 40ms —— 点击响应延迟不变。
static constexpr unsigned long TOUCH_GESTURE_RELEASE_DEBOUNCE_MS = 180;

// 边沿/心跳日志用的状态量(仅用于串口分析, 不参与触发逻辑)
static bool s_prevDown = false;             // 上一帧"按下"判定(用于 down/up 边沿日志)
static unsigned long s_lastHeartbeatMs = 0; // 上次心跳打印时间(5s 周期)

// [轨迹诊断 2026-11-05] 点击被判成滑动排查: DOWN(177,347)->UP(416,365) 起止差 239px,
//   DOWN(218,330)->UP(558,392) 差 340px, 双双越过 swipe 阈值(60px/700ms)被误判滑动;
//   但同会话另一次 tap(561,259) 起止零漂移。DOWN/UP 两端点看不出中间过程 —— 本日志
//   把按下期间每一帧的 rp_buf 坐标/点数打出来, 一次复现即可分辨:
//   ① 渐漂(坐标逐帧滑向某方向) = 质心漂移/传感器噪声;
//   ② 跳变(某帧突然换坐标) = 多点混轨(pos_info[0] 在两个跟踪点间切换);
//   ③ rep_num>=2 = 真多点(手掌/第二触点)。
static uint16_t s_trajLastX = 0xFFFF;
static uint16_t s_trajLastY = 0xFFFF;

// [IO 口上拉探测 2026-12-03 e39p1_42_touch] 判定 TP 侧 4 根 IO(SDA/SCL/INT/RST,
//   具体引脚见 hyn_cfg.h: 4.2"=GPIO3/2, 3.98"=GPIO47/48)
//   是"接着东西"还是"空线"——现有日志分不清的歧义: SDA/SCL 读高电平, 可能是板级上拉电阻拽的
//   (TP 没接也可能有), 也可能是 TP 模组内部上拉拽的(海栎创 COB 通常集成上拉挂 TP 自己 VDD,
//   那反而是"TP 有电"的旁证)。方法: 每根脚先后配内部上拉/内部下拉(ESP32-S3 内部 ~45kΩ),
//   各等 5ms 让 RC 稳定后读电平, 三种判读:
//     上拉读1 + 下拉读0 → FLOATING 空线: 没有任何强外部网络, 内部 45k 想拽哪边就哪边
//                         → 这根脚大概率没走线到 TP(引脚序不同/没接);
//     上拉读1 + 下拉读1 → STRONG PULLUP: 有强上拉拽着(板级上拉电阻, 或 TP 内部上拉且 TP 已上电)
//                         → 线接着东西, 嫌疑转向"TP 没电/地址不对"而非"线没走";
//     两种配置都读0     → CLAMPED LOW: 线被强拉低(与日志 t=0ms 秒回 NAK 的"未钳死"特征矛盾, 出现即异常)。
//   注: ① INT/RST 是 TP 的输入脚(TP 不主动驱动), 探测只反映板级网络, 判读价值低于 SDA/SCL;
//       ② 探测放在供电轨拉高 + 100ms 爬升之后、RST 脉冲之前 —— 此时 TP 已得电, 且引脚仍是
//         上电原始态(GPIO 模式, 未被 I2C 主控/中断配置接管), 探测不影响后续 touch_init 的初始化
//         (touch_init → hyn_i2c_init 会重新配置 SDA/SCL, INT/RST 也在其内重配);
//       ③ 3.98" 健康机上同样运行, 结果可作健康参照(预期 SDA/SCL = STRONG PULLUP)。
static void e39p1TouchIoPullProbe() {
  const gpio_num_t pins[] = {TOUCH_I2C_SDA, TOUCH_I2C_SCL, TOUCH_PIN_INT, TOUCH_PIN_RST};
  // [2026-12-04 引脚改 GPIO3/2] 标签带实际 GPIO 号, 避免日志与宏脱节误导排查:
  char sdaName[6], sclName[6];
  snprintf(sdaName, sizeof(sdaName), "SDA%d", (int)TOUCH_I2C_SDA);
  snprintf(sclName, sizeof(sclName), "SCL%d", (int)TOUCH_I2C_SCL);
  const char* names[] = {sdaName, sclName, "INT18", "RST21"};
  LOG_INF("TOUCH", "IO pull-probe (internal ~45k up/down, 5ms settle):");
  for (int i = 0; i < 4; i++) {
    gpio_config_t cfg = {};
    cfg.pin_bit_mask = 1ULL << pins[i];
    cfg.mode = GPIO_MODE_INPUT;
    cfg.intr_type = GPIO_INTR_DISABLE;
    cfg.pull_up_en = GPIO_PULLUP_ENABLE;
    cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    gpio_config(&cfg);
    delay(5);
    const int up = gpio_get_level(pins[i]);
    cfg.pull_up_en = GPIO_PULLUP_DISABLE;
    cfg.pull_down_en = GPIO_PULLDOWN_ENABLE;
    gpio_config(&cfg);
    delay(5);
    const int down = gpio_get_level(pins[i]);
    const char* verdict = (up == 1 && down == 0) ? "FLOATING (no ext. network -> wire likely absent)"
                          : (up == 1 && down == 1) ? "STRONG PULLUP present (wired, TP-side pullup alive?)"
                          : (up == 0 && down == 0) ? "CLAMPED LOW! (unexpected, contradicts t=0ms NAK)"
                                                   : "UNDEFINED";
    LOG_INF("TOUCH", "  %s: pullup=%d pulldown=%d  -> %s", names[i], up, down, verdict);
  }
}

// 【作用】初始化 Hynitron CST826 触摸控制器(自建 I2C bus1, 引脚/地址/分辨率见 hyn_cfg.h / hyn_core.c)。
// 【入参】无。
// 【返回值】无(芯片缺失/NAK 仅打日志, 不阻塞开机)。
void e39p1TouchInit() {
  // [触摸上电时序根治 2026-11-05] TP(CST826) 的 VDD 挂在屏电源轨 GPIO12 上(触摸 COB 在显示 FPC 上),
  //   而原时序里 GPIO12 要到 display.begin()(setup 尾段 setupDisplayAndFonts)才拉高 —— 触摸 init
  //   在此之前执行, 整个窗口 TP 无电: 欠压芯片经 ESD 二极管把 SDA47/SCL48/INT18 钳死在低,
  //   15 次事务全部超时(16s), 三次重试全败。监护实证: GPIO12 上电后(VDD 稳定)一发 RST 脉冲
  //   芯片即复活(0x15 ACK)。三个顽症同源:
  //     - 烧录首 boot 必败: 66s 下载模式 GPIO12 高阻悬空, 轨放完电;
  //     - 深睡唤醒必败: powerDownRailsForSleep 把 GPIO12 拉低数小时;
  //     - CMD:RESTART 必成功: 软重启仅 ~300ms 断驱, 轨电容未放完, TP 一直活着。
  //   修复: 触摸 init 前先把屏电源轨拉高(与 display.begin() 同一引脚, 幂等), 给 TP 上电爬升
  //   时间, 再补一发"供电稳定后"的标准 RST 脉冲让芯片从 ROM 干净启动。深睡唤醒场景芯片
  //   刚来电可能仍在启动, touch_init 内已有的 3 次重试(每次 RST+200ms)兜底。
  {
    const int tpRailPin = BoardConfig::ACTIVE.display.powerEnable;  // e39p1 运行时 = GPIO12(屏/TP 供电轨)
    pinMode(tpRailPin, OUTPUT);
    digitalWrite(tpRailPin, HIGH);   // 作用: 提前上屏电源轨, TP 随之得电(后续 display.begin() 再拉高一次, 幂等)
    delay(100);                      // TP VDD 爬升 + 上电内部复位(Hynitron 上电到 I2C 就绪典型 ~50-100ms)
    // [2026-12-03 e39p1_42_touch] IO 口上拉探测: 在引脚还是上电原始态时体检 4 根 IO,
    //   判定"接着东西/空线"——见函数头注释。必须在此处(任一外设接管引脚之前)做。
    e39p1TouchIoPullProbe();
    pinMode(TOUCH_PIN_RST, OUTPUT);
    digitalWrite(TOUCH_PIN_RST, LOW);
    delay(10);                       // RST# 低 10ms(标准复位宽度, 与驱动内重试路径一致)
    digitalWrite(TOUCH_PIN_RST, HIGH);
    delay(50);                       // 释放复位, 留 50ms 给 ROM 启动
  }
  // 构建指纹: 确认这是触摸分支固件(后续从串口 log 一眼可辨面板家族, 区别于出厂无触摸 e39p1)。
  //   [2026-12-03 e39p1_42_touch] 按编译进本固件的面板设备宏区分 3.98"(e39p1_touch)与 4.2"(e39p1_42_touch)。
#if FREEINK_DEVICE_E39P1_42
  // [2026-12-04 引脚改 GPIO3/2 按用户指令] 日志数字与 hyn_cfg.h 宏保持同步(手工核对项)。
  LOG_INF("TOUCH", ">>> [BUILD=e39p1_42_touch] Hynitron CST init  SDA=3 SCL=2 INT=18 RST=21 addr=0x2C bus=I2C_NUM_1");
#else
  LOG_INF("TOUCH", ">>> [BUILD=e39p1_touch] Hynitron CST826 init  SDA=47 SCL=48 INT=18 RST=21 addr=0x15 bus=I2C_NUM_1");
#endif
  touch_init();
  // 打印芯片身份 + 量程, 供后续 touch 分析: 确认固件确实挂到真芯片, 还是 I2C NAK 空跑。
  //   注意: 参考驱动在 NAk 后仍会用全 0 填充 ts_data, 故 touch_get_data() 可能返回非空指针但字段全 0;
  //   必须用 fw_project_id/ictype==0 判定"芯片未找到", 否则会误报 init done。
  struct hyn_ts_data *d = touch_get_data();
  if (!d) {
    LOG_ERR("TOUCH", "init FAILED: touch_get_data() returned NULL (driver not initialized)");
  } else if (d->hw_info.fw_project_id == 0 && d->hw_info.fw_chip_type == 0) {
    // 芯片未应答(本设备无触摸面板时必然走这里): 属预期, 不阻塞开机。
    LOG_ERR("TOUCH", "touch chip NOT found (fw_project_id=0x0000 ictype=0x0000, I2c NAk) — expected if board has no touch panel");
  } else {
    LOG_INF("TOUCH", "init done: hyn_data=%p  fw_project_id=0x%04x  chip_type=0x%04x  fw_ver=0x%x  res=%ux%u",
            (void *)d,
            d->hw_info.fw_project_id, d->hw_info.fw_chip_type, d->hw_info.fw_ver,
            d->plat_data.x_resolution, d->plat_data.y_resolution);
  }
}

// 【作用】每帧把触摸数据喂进 InputManager 触摸状态机。须放在 gpio.update() 之后调用,
//         因为 InputManager::update() 每帧开头会清零一次性触摸边沿事件(touchPressedEvent / touchReleasedEvent)。
// 【入参】无(数据取自 touch_get_data()->rp_buf)。
// 【返回值】无。
void e39p1TouchPoll() {
  struct hyn_ts_data *d = touch_get_data();
  if (!d) return;

  // 驱动 ISR 已 swap_xy=1(3.98" 实测校准 2026-11-04; 4.2" e39p1_42_touch 初值沿用, 待实机校准):
  //   rp_buf x=竖持纵轴 / y=竖持横轴, 量程归一化由 InputManager::feedTouch 按 BoardConfig
  //   (rawMaxX/Y、flipY 等, 运行期读 ACTIVE.touch) 完成 —— 3.98"=767/551, 4.2"=799/479。
  const bool rawDown = d->rp_buf.rep_num > 0;
  const unsigned long nowMs = millis();
  if (rawDown) {
    s_latchX = d->rp_buf.pos_info[0].pos_x;
    s_latchY = d->rp_buf.pos_info[0].pos_y;
    s_latchedDown = true;
    s_lastContactMs = nowMs;  // 每次见到真实接触点都刷新桥接计时基准
    // [轨迹诊断 2026-11-05] 按下期间逐帧打印坐标变化(>=6px 才打, 防刷屏) + 多点报告。
    //   松开后复位基准(0xFFFF 保证下次按下第一帧必打, 即 DOWN 帧原始坐标)。
    //   用途: 分辨"点击被判滑动"的根因 —— ① 渐漂=质心漂移/噪声; ② 跳变=多点混轨;
    //   ③ rep_num>=2=真多点(手掌/第二触点)。必须在 latch 更新之后执行(本帧坐标)。
    if (s_trajLastX == 0xFFFF ||
        abs((int)s_latchX - (int)s_trajLastX) >= 6 ||
        abs((int)s_latchY - (int)s_trajLastY) >= 6) {
      LOG_INF("TOUCH", "TRAJ x=%u y=%u (rep=%u)%s", s_latchX, s_latchY,
              d->rp_buf.rep_num, d->rp_buf.rep_num > 1 ? " MULTI!" : "");
      s_trajLastX = s_latchX;
      s_trajLastY = s_latchY;
    }
  } else {
    s_trajLastX = 0xFFFF;
    s_trajLastY = 0xFFFF;
  }

  bool down = s_latchedDown;
  if (!rawDown && s_latchedDown) {
    // [滑动分段修复 2026-11-04] rep_num 归零后不再立刻松开: 距最后接触点不足
    //   TOUCH_RELEASE_DEBOUNCE_MS 时视为报告闪断, 保持按下(桥接); 超时才发 release。
    //   [2026-11-14] 拖动/长按住中用更长的 180ms 窗口(见常量注释): 这类手势的 IC
    //   闪断实测超过 40ms, 旧窗口会把一次手势拆成多段, 末段被当成 tap 误触发点击。
    InputManager *im = InputManager::getInstance();
    const unsigned long debounceMs = (im && im->isTouchDragActive())
                                        ? TOUCH_GESTURE_RELEASE_DEBOUNCE_MS
                                        : TOUCH_RELEASE_DEBOUNCE_MS;
    if (nowMs - s_lastContactMs >= debounceMs) {
      s_latchedDown = false;  // 真实松开, 触发 release
      down = false;
    }
  }

  // 边沿日志(down/up)——后续 touch 分析用: 落点原始坐标 + 是否成 tap 由消费端判定。
  if (down && !s_prevDown) {
    LOG_INF("TOUCH", "TOUCH_DOWN rawX=%u rawY=%u", s_latchX, s_latchY);
  } else if (!down && s_prevDown) {
    LOG_INF("TOUCH", "TOUCH_UP   rawX=%u rawY=%u", s_latchX, s_latchY);
  }
  s_prevDown = down;

  // 心跳(每 5s): 确认 poll 在跑 + 驱动 ISR 在喂数据。rep_num>0 表示当前有手指接触;
  //   若心跳里 rep_num 恒为 0 但手在摸, 说明 IRQ 没进 ISR(引脚/中断服务问题);
  //   若心跳根本不出现, 说明 poll 没被调到(接线位置错)。
  const unsigned long now = millis();
  if (now - s_lastHeartbeatMs >= 5000) {
    s_lastHeartbeatMs = now;
    LOG_INF("TOUCH", "HEARTBEAT rep_num=%u latched=%d prevDown=%d",
            d->rp_buf.rep_num, (int)s_latchedDown, (int)s_prevDown);
  }

  InputManager *im = InputManager::getInstance();
  if (im) im->feedTouch(down, s_latchX, s_latchY);
}
#endif
