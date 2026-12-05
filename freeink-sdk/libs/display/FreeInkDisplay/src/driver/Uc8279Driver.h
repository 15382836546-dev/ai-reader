#pragma once

// UC8279 panel driver — E39P1 (ESP32-S3 + 4.2" 768x552 e-paper).
//
// Ported from the e39p1 ESP-IDF reference firmware (main/src/epd_driver.cpp):
//   * NZ12 register sequence (0x00 / 0x91+0x90 program-mode scan table / 0x01(0x43) /
//     0x06 / 0x82 / 0x30 / 0xE1); the 0x90 table replaces the older 0x61 TRES + 0x65.
//   * same BKLT (panel power-enable, GPIO12) power model — the panel is only
//     powered during a refresh (~1s) and sleeps between pages,
//   * same DU/GC waveform LUTs,
//   * Active-LOW BUSY (UC8279 pulls BUSY low while busy).
//
// 4-level grayscale (UC8279 "KW" mode):
//   The e39p1 PSR (0x00) byte0 = 0x3F already has the KW bit (bit4) SET, so the
//   controller is ALREADY 4-gray-capable. The B/W path only ever wrote a single
//   1bpp plane (DTM2 / 0x13) with a 2-level LUT, which is why it looked B/W.
//   True 4-gray just needs (a) BOTH bit-planes written — LSB -> OLD RAM (0x10),
//   MSB -> NEW RAM (0x13) — and (b) a 4-level waveform LUT. The whole path is
//   gated by BoardConfig::ACTIVE.enable4Gray so the proven B/W build is untouched
//   until the panel's own 4-gray LUT (LUT_GRAY_4LEVEL) is calibrated.
//   Geometry and SPI clock come from the E39P1 BoardProfile; nothing is hardcoded.

#include <BoardConfig.h>
#include "PanelDriver.h"

namespace freeink {

class UC8279Driver : public PanelDriver {
 public:
  UC8279Driver();

  uint32_t spiHz() const override;
  BusyPolarity busyPolarity() const override { return BusyPolarity::ActiveLow; }
  // [对齐 e39p1 2026-08-01] 返回 SPI mode 3 (CPOL=1/CPHA=1)，与 e39p1 参考固件
  // epd_driver.cpp initSpi() 的 `d.mode = 3` 一致（FreeInk 其它面板默认 mode 0）。
  uint8_t spiMode() const override { return 3; }
  PanelGeometry geometry() const override;

  void begin(EpdBus& bus) override;
  void deepSleep(EpdBus& bus) override;
  // [warm 保温热态 2026-10-21] 每帧刷新后的轻量驻车: 只发 0x02 关电荷泵(撤电场→防静止花屏,
  //   与原每帧 deepSleep() 的防花屏手段一致), 【不发】0x07/0xA5 —— 控制器保持醒着、寄存器配置
  //   完整保留 → 下一帧 display()/displayWindow() 头部走快速唤醒(跳 powerOn/RST/sendConfig)。
  //   真正的控制器深睡(0x07/0xA5)仍由 deepSleep() 承担: main.cpp 空闲断屏(screenPowerOff,
  //   kScreenIdleOffMs=5s, 按键/推屏即重置计时)与整机深睡(enterDeepSleep)两条路径调用。
  void enterWarm(EpdBus& bus);

  // Full-frame B/W refresh. RefreshMode::Full uses the GC (Global Clear) LUT for
  // a strong clean; Half/Fast use the DU LUT for a quick page turn. `prev` is
  // ignored (UC8279 has no host-managed differential plane in this build).
  void display(EpdBus& bus, const uint8_t* fb, const uint8_t* prev, RefreshMode mode, bool turnOff) override;

  // 【作用】[2026-10-22 白刷] 覆写 PanelDriver 预约钩子: 置位后下一次 display() 若走 GC 分支
  //   (Full/Half 模式)消费该预约。[2026-10-22 v2.1] display() 对 soft 预约走 LUT_SOFT
  //   (= LUT_GC 5 字节差: 全组 row0 B1 砍 22 帧不驱 padding + WW 去黑 kick, 极性位全部
  //   厂商原值; 基于 LUTEXP 四轮实证模型预期白刷 880→~600ms)。消费一次即复位。
  void armSoftClearNext() override { _softClearNext = true; }

  // 【作用】[2026-11-06 深度清屏 v2] 覆写预约钩子: 置位后下一次 display() 若走 GC 分支(Full/Half 模式)
  //   改用 LUT_GC_DEEP(= LUT_GC 仅 WW/BW/WB 三组 row1 加深: 白/黑恢复总功 24→58 帧, 拆散为
  //   ≤14 帧多相位, 全表无 >24 帧单相位, 极性位厂商语义原值)。
  //   v1(单相位白驱 46 帧)实测"刷完干净、撤场数百毫秒后满屏噪点"(过驱动+极性失衡致电荷漂移)已弃。
  //   时长: 组总帧 62→~87 → T ≈ 83ms + 87×12.86ms ≈ 1200ms(比普通 GC 慢 ~320ms)。消费一次即复位。
  void forceDeepClearNext() { _deepClearNext = 1; }

  // 【作用】[2026-11-06 双遍清屏] 预约"白刷→静置→黑刷"两遍独立刷新: 第一遍 LUT_SOFT 白闪(~600ms)
  //   → 0x02 断电静置 200ms(无电场, 粒子机械停稳+残余电荷泄放) → 第二遍 LUT_GC_DEEP 黑闪强驱钉死末态。
  //   与"单表两段式"的本质区别: 两遍之间夹一次完整 power-off 泄放+静置窗口, 这是单张 LUT 物理上
  //   做不到的(单 LUT 内相邻相位之间无断电)。实证背景: 单遍 GC_DEEP v1(46 帧过冲)/v2(对称 58 帧)
  //   用户实测均仍撤场噪点 → 新假设 = 撤场后需要"无场静置 + 二次驱动钉死"。
  //   代价: 退出过场 ~600+200+1190 ≈ 2000ms。消费一次即复位; 不支持的面板走基类空实现退化为普通 GC。
  void forceDoubleClearNext() { _deepClearNext = 2; }

  // 【作用】[2026-11-07 黑基准差分] 覆写基类钩子: 控制 prev==nullptr 时控制器 old RAM(0x10) 的写入。
  //   false(默认): prev==nullptr → old RAM 写全白(白基准差分, display() :730 既有分支)。
  //   true(黑基准模式): prev==nullptr → 跳过 0x10 写入, old RAM 保持上次内容(黑)。
  //   黑基准建立: FreeInkDisplay 黑基分支第一帧传 kBlackOldRamSentinel 作 prev → display()
  //   把 0x10 写成全黑(常量流, 不读指针)并 GC 驱黑+落内容帧; 此后每帧 prev=nullptr+skip →
  //   只写 0x13 新帧, DU 对比"黑 old vs 新帧"差分 → 黑底不驱动(无白闪)、文字正常翻转。
  // 【入参】skip —— true=跳过 0x10 写入; false=恢复默认写全白。
  void setSkipOldRamWrite(bool skip) override { _skipOldRamWrite = skip; }

  // [2026-11-28 回退] 2026-11-20 方案3 的 setSlowPll(bool) override 已整体撤回(用户实测黑影
  //   更容易出现, 怀疑 warm 分支每帧新增 0x30 写入所致), 详见 Uc8279Driver.cpp 同日注释。
  // [2026-11-09 已撤销 isWarm 覆写] 虚表中间插桩导致增量编译虚表槽位错位(isWarm 误派发到
  //   runLutExperimentSuite → LoadProhibited crash, 见 PanelDriver.h 同日注释), 已整体删除;
  //   RST 跟踪改由 FreeInkDisplay 内部 _panelResetPending 承担(begin/deepSleep 两个 RST 入口置位)。

  // 【作用】[2026-10-22 LUTEXP] 波形实验矩阵(串口 CMD:LUTEXP 专用调试入口, 产品路径绝不调用):
  //   基于 LUT_GC, 按 LutExpDef 逐项实验(单字节位改动 / 整组替换 / groupMask 多组补丁),
  //   每项: 白基准旧帧(0x10 全白) + 当前画面新帧 → 加载补丁 LUT 全清 → 5s 观察窗 →
  //   LUT_GC 恢复刷。串口打印实验号/标签/groupMask/补丁后 WW 组 49B hex, 实证波形语义。
  // 【入参】bus —— EPD 总线; fb —— 当前帧缓冲(作为实验的新帧内容, 需白底+黑内容)。
  //        套件每档刷新前会就地画入实验序号: fb 实际指向可变的 frameBuffer, 仅本签名与基类
  //        PanelDriver::runLutExperimentSuite 的 const 参数保持一致(否则不被视为 override, 虚分发
  //        会落到基类空实现导致 0 项实验); 函数内部用 const_cast 取可写指针画序号。
  // 【返回值】无(阻塞运行 ~数分钟/全项, 逐项串口日志; 仅回归时才需再跑)。
  void runLutExperimentSuite(EpdBus& bus, const uint8_t* fb) override;

  // [e39p1 去重影 2026-08-03] 窗口化 GC 局部刷新（override PanelDriver 默认的"整屏 DU 快刷"）。
  // 只把帧缓冲矩形 (x,y,w,h) 对应的物理区域用 GC(0x97) 强波形重驱 → 无残影；
  // 其余区域保持原显示，所以「选中行移动」只刷一条带、不整屏白闪。
  // 坐标语义：x,y,w,h 为【帧缓冲像素坐标】，且因本面板固件做 90°CW 旋转 + 字节对齐
  // （由上层 GfxRenderer::screenRectToAlignedMemRect 完成），一个 UI 水平选中条带在 fb 里
  // 表现为「全高列带」(y=0,h=全高)。故本驱动只约束 RAM 的 X(列) 窗口 = [x/8,(x+w-1)/8]，
  // Y 保持控制器默认全高窗口，从而绕开 UC8279 的 Y 窗口 9-bit 寄存器限制(行数552>255)。
  // 行序反转规则与 writeFrame 一致：fb 行 (_h-1-row) → 物理行 row。
  void displayWindow(EpdBus& bus, const uint8_t* fb, const uint8_t* prev, uint16_t x, uint16_t y, uint16_t w,
                    uint16_t h, bool turnOff) override;

  // [4-gray 2026-08-03] 由 BoardConfig::ACTIVE.enable4Gray 门控：默认 false → 纯 B/W，
  // 阅读器跳过灰度 pass（与之前行为一致，零回归）。置 true 才暴露 4 灰能力，此时阅读器
  // 的 renderAntiAliased() 会真正产出 LSB/MSB 双 1bpp 平面并走下面的 4 灰路径。
  bool supportsGrayscale() const override { return BoardConfig::ACTIVE.enable4Gray; }

  // ── 4-level grayscale (UC8279 KW mode) overrides ──
  // Base frame for a grayscale overlay. The reader's renderAntiAliased() path does
  // NOT call this (it goes lsb -> msb -> displayGray); implement as a self-contained
  // gray base that whites both bit-planes so a following gray sequence is clean.
  void displayGrayscaleBase(EpdBus& bus, const uint8_t* fb, RefreshMode fallback, bool turnOff) override;
  // UC8279 KW mode self-conditions via its 4-gray LUT — no separate settle pass needed.
  void preconditionGrayscale(EpdBus& bus, uint16_t x, uint16_t y, uint16_t w, uint16_t h) override;
  // LSB bit-plane (1bpp) -> OLD RAM (DTM1, 0x10). First call of a gray page also
  // powers the panel on and whites both planes (enterGrayMode).
  void copyGrayscaleLsb(EpdBus& bus, const uint8_t* lsb) override;
  // MSB bit-plane (1bpp) -> NEW RAM (DTM2, 0x13). Only valid after the LSB was written.
  void copyGrayscaleMsb(EpdBus& bus, const uint8_t* msb) override;
  // Tiled grayscale: write `numRows` rows of one plane to DTM1/DTM2 (used by the
  // tiled AA reader path; the e39p1 full-frame reader uses the lsb/msb pair above).
  void writeGrayscalePlaneStrip(EpdBus& bus, GrayPlane plane, const uint8_t* rows, uint16_t yStart,
                                uint16_t numRows) override;
  // Fire the 4-level refresh: load the 4-gray LUT and trigger DISPLAY_REFRESH.
  void displayGray(EpdBus& bus, const uint8_t* fb, bool turnOff, const unsigned char* lut, bool factoryMode) override;
  // Re-base both bit-planes from the restored BW frame so the next page starts clean.
  void cleanupGrayscaleBuffers(EpdBus& bus, const uint8_t* bw) override;

 private:
  void powerOn(EpdBus& bus);    // assert BKLT (panel logic power)
  void powerOff(EpdBus& bus);   // de-assert BKLT (panel sleeps)
  void sendConfig(EpdBus& bus); // register init (0x00 .. 0xE1)
  void loadLut(EpdBus& bus, const uint8_t* lut, uint8_t vcom);
  void writeFrame(EpdBus& bus, const uint8_t* fb);
  // [2026-10-22 LUTEXP] 实验专用全清管线(产品路径不用): 全量唤醒(0x07+0x00 退睡 + RST +
  //   sendConfig, 确定性最强, 不依赖 warm 态) → 旧帧 RAM(0x10) 写全白 → 0x04 → 加载调用方
  //   给定的整表 LUT+VCOM → 写新帧 0x13 → 0x12 刷新等 BUSY → enterWarm 驻车。
  //   与 display() 的差异仅在: LUT/VCOM 由调用方指定、旧帧恒为全白、每次走全量唤醒。
  void displayCustomLutFull(EpdBus& bus, const uint8_t* fb, const uint8_t* lut, uint8_t vcom);
  // [e39p1 差分刷新 2026-08-03] 把「上一帧」写进旧 RAM(0x10)，行序反转与 writeFrame 的
  // 0x13 完全一致，使差分刷新的旧基准与新帧空间对齐。差分刷新靠它生效（之前旧 RAM 永远
  // 写全白，导致黑→白等变更像素被误判为白→白而不被驱动 → 余影）。
  void writeOldFrame(EpdBus& bus, const uint8_t* prev);

  // 4-gray helpers / state
  // Power-on + config + white both planes, once per gray page (idempotent via _inGrayMode).
  void enterGrayMode(EpdBus& bus);
  // Write one 1bpp bit-plane to a RAM command (0x10=LSB/old, 0x13=MSB/new), row-reversed
  // to match writeFrame()'s mirror mapping. Each plane is w*h/8 bytes (1bpp), identical
  // in size to a B/W frame — KW mode splits the 2bpp pixel across DTM1(lsb)+DTM2(msb).
  void writeGrayPlane(EpdBus& bus, const uint8_t* plane, uint8_t ramCmd);
  // Load the 4-level waveform (registers 0x20..0x27 + VCOM 0x50). ⚠️ placeholder, see .cpp.
  void loadLut4Gray(EpdBus& bus);
  bool _inGrayMode = false;   // controller configured for the current gray page
  bool _lsbValid = false;     // LSB plane written since last cleanup

  uint16_t _w;
  uint16_t _h;
  uint16_t _wb;
  uint32_t _bufferSize;
  bool _screenOn = false;
  // [2026-10-09 每帧深睡回归] 控制器当前是否处于 0x07/0xA5 深睡(状态 A)——即上一帧刷新结尾
  //   display()/displayWindow() 调 deepSleep() 留下的状态。
  //   用途: deepSleep() 的幂等守卫。控制器睡着时再发 0x02 会被吞 → BUSY 停在"忙"电平 →
  //   waitBusy 空转到 30s 硬超时(实测 [38101] Wait complete: uc8279 power-off (30001 ms),
  //   调用方 main.cpp:1491 screenPowerOff() 空闲熄屏)。已睡 = 已是"不刷新 + 高压全关"的
  //   终极静止态, 重复进入零收益, 直接跳过(不发任何 SPI、不碰 BUSY)。
  //   清零点: begin() / display() / displayWindow() / enterGrayMode() 完成 reset+sendConfig 之后。
  bool _inDeepSleep = false;
  // [warm 保温热态 2026-10-21] 控制器处于"0x02 已关电荷泵但未发 0x07/0xA5"的醒着驻车态。
  //   与 _inDeepSleep 互斥: 每帧刷新尾巴 enterWarm() 置位; display()/displayWindow() 头部据此
  //   走快速唤醒分支并清零; deepSleep()/begin()/enterGrayMode() 等全量路径同步清零。
  bool _warm = false;
// [2026-10-22 白刷 v2.1] armSoftClearNext() 置位, display() 消费一次: e39p1 走 LUT_SOFT
//   (= LUT_GC 5 字节差: 全组 row0 B1 砍 22 帧不驱 padding + WW 去黑 kick, 极性位全部
//   厂商原值; LUTEXP 四轮实证模型预期白刷 880→~600ms, 见 Uc8279Driver.cpp 表定义处注释)。
bool _softClearNext = false;
// [2026-11-06 双遍清屏] 预约档位(原 bool 升级 uint8_t, 同 1 字节 DRAM 零增量):
//   0=无预约; 1=forceDeepClearNext() 单遍 → LUT_GC_DEEP; 2=forceDoubleClearNext() 双遍
//   → 第一遍 LUT_SOFT 白刷 → 0x02 断电静置 200ms → 第二遍 LUT_GC_DEEP 黑刷(见 display())。
//   display() 消费一次即归零。
uint8_t _deepClearNext = 0;
// [2026-11-07 黑基准差分] prev==nullptr 时是否跳过控制器 old RAM(0x10) 写入(见 setSkipOldRamWrite)。
//   false=默认(写全白); true=黑基准差分模式(0x10 恒黑, 进入模式时经 sentinel 显式写一次黑)。
//   1 字节 DRAM, 零增量合规。
bool _skipOldRamWrite = false;
// [2026-11-28 回退] 2026-11-20 方案3 的 _slowPll/_slowPllValue/_slowPllProbeArmed/
//   _slowPllProbeDone 成员与 kPllSlowCandidate 常量已整体撤回(见 Uc8279Driver.cpp 同日注释)。

// 【作用】[2026-11-07 黑基准差分] "old RAM 写全黑"哨兵指针: FreeInkDisplay 黑基分支建立帧把本值
//   作为 prev 传给 display(), 驱动识别后把控制器 old RAM(0x10) 写成【全黑常量流】(不读指针本身,
//   传任意非空假地址都不会被解引用)。之后每帧 prev=nullptr + setSkipOldRamWrite(true) → 0x10
//   不再写, 黑基准常驻控制器。inline 函数形式(不能用 constexpr reinterpret_cast)。
inline const uint8_t* kBlackOldRamSentinel() { return reinterpret_cast<const uint8_t*>(1); }
};

// Singleton accessor (Meyers, zero-heap).
PanelDriver& uc8279Driver();

}  // namespace freeink
