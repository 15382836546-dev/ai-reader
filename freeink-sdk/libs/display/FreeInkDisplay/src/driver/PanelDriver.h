#pragma once

// FreeInk SDK — panel driver interface.
//
// One PanelDriver implementation exists per display controller (SSD1677,
// UC8253-X3, ED2208-M5, UC8253-Murphy). The FreeInkDisplay facade owns the
// framebuffer and selects a driver at begin(); the driver owns all
// controller-specific register sequences, LUTs, timing, and cross-call state.
//
// The facade does all framebuffer composition (clear/draw) itself and passes
// raw buffer pointers in here — drivers only touch hardware. `prev` is the
// previous frame in dual-buffer mode, or nullptr in single-buffer mode (the
// controller's own RAM holds the previous frame).

#include <Arduino.h>

#include "../bus/EpdBus.h"

namespace freeink {

enum class RefreshMode : uint8_t { Full, Half, Fast };
enum class GrayPlane : uint8_t { Lsb, Msb };

struct PanelGeometry {
  uint16_t width;
  uint16_t height;
  uint16_t widthBytes;
  uint32_t bufferSize;
};

class PanelDriver {
 public:
  virtual ~PanelDriver() = default;

  // --- bus configuration (consumed by the facade before begin()) ---
  virtual uint32_t spiHz() const = 0;
  virtual BusyPolarity busyPolarity() const = 0;
  virtual PanelGeometry geometry() const = 0;
  virtual int8_t spiMiso() const { return -1; }  // SSD1677 uses none; M5 shares MISO
  virtual int8_t coCs() const { return -1; }      // co-resident SPI CS to hold high (M5 SD)
  // SPI clock polarity/phase mode (Arduino SPI_MODE0..3). Default 0 (SPI_MODE0)
  // matches every other panel; the SSD1680/E39P1 override returns 3 to match the
  // e39p1 reference firmware's `d.mode = 3` (CPOL=1, CPHA=1). Kept per-driver so
  // switching E39P1 to mode 3 can't disturb the other boards that share EpdBus.
  virtual uint8_t spiMode() const { return 0; }

  // True for drivers backed by an external library that manages its own SPI /
  // display hardware (e.g. M5GFX, EPD_Painter). When true the facade does NOT
  // bring up its EpdBus — the driver owns the panel end to end.
  virtual bool usesExternalBus() const { return false; }

  // --- lifecycle ---
  virtual void begin(EpdBus& bus) = 0;
  virtual void deepSleep(EpdBus& bus) = 0;

  // --- core paint path (load RAM + refresh) ---
  virtual void display(EpdBus& bus, const uint8_t* fb, const uint8_t* prev, RefreshMode mode, bool turnOff) = 0;
  // 【作用】[2026-10-22 白刷] 预约"下一次 GC 全清改用白侧波形"(过程整屏白闪而非黑闪)。
  //   由面板驱动的 display() 消费一次；未覆写的驱动保持空实现 → forceFullClearNext()
  //   行为完全不变(仍走 GC 黑闪)，其它面板零影响。
  //   [2026-10-22 白刷回滚] UC8279 上手改的 LUT_SOFT 表实测把整屏驱黑(波形字节解读错误),
  //   已删表并回落 LUT_GC; 预约链路保留, 待厂商验证的白闪表到位后在 display() 单点恢复。
  virtual void armSoftClearNext() {}
  // 【作用】[2026-11-06 深度清屏 v2] 预约"下一次 GC 全清改用 LUT_GC_DEEP"(恢复相位加深的增强 GC)。
  //   背景: 厂商 GC 的恢复相位固定 24 帧, EPUB 阅读期被 SOFT 白刷欠驱动累积的文字残影,
  //   单遍 GC 清不干净(用户实测: 退出阅读器后列表仍见文字行残影)。
  //   v1(单相位白驱 46 帧)实测撤场后满屏噪点(过驱动+极性失衡), v2 改为: WW/BW(白恢复)与
  //   WB(黑驱)对称加深到 58 帧总功, 拆散为 ≤14 帧多相位, 全表无 >24 帧单相位。
  //   由面板驱动的 display() 消费一次; 未覆写的驱动保持空实现 → 其它面板零影响。
  virtual void forceDeepClearNext() {}
  // 【作用】[2026-11-06 双遍清屏] 预约"白刷→断电静置→黑刷"两遍独立刷新(详见 Uc8279Driver.h)。
  //   与 forceDeepClearNext 的区别: 两遍之间有完整 0x02 泄放+200ms 无场静置窗口, 粒子先停稳
  //   再被二次驱动——针对单遍 GC_DEEP 仍撤场噪点的新假设。未覆写的驱动空实现 → 退化为普通 GC。
  virtual void forceDoubleClearNext() {}
  // 【作用】[2026-11-07 黑基准差分] 控制 display() 对 prev==nullptr 时控制器 old RAM(0x10) 的写入策略。
  //   false(默认, 兼容现状): prev==nullptr → old RAM 写全白(白基准差分)。
  //   true(黑基准差分模式): prev==nullptr → 【跳过】0x10 写入, 控制器 old RAM 保持上次写入的内容
  //   (黑基准差分: 进入模式时上层经 kBlackOldRamSentinel 显式写一次全黑, 此后恒黑不再写)。
  //   用途: EPUB 深色模式翻页——黑底页面间 90%+ 像素"黑→黑", DU 差分下不驱动 → 无整屏白闪,
  //   且差分基准是常量黑、无需主机侧 52KB 帧缓存。
  //   仅 UC8279(e39p1) 有 old/new 双 RAM 结构, 未覆写的驱动空实现 → 其它面板零影响。
  // 【入参】skip —— true=跳过 old RAM 写入; false=恢复默认(prev==nullptr 写全白)。
  virtual void setSkipOldRamWrite(bool skip) { (void)skip; }
  // [2026-11-09 撤销 isWarm 虚钩子] 原计划在本处插入 virtual bool isWarm() 供 FreeInkDisplay
  //   黑基分支查询控制器是否将被 RST 唤醒; 实机 Crash 教训(Guru Meditation LoadProhibited,
  //   elf dfc51e735): 在虚表【中间】插桩使后续所有虚函数槽位后移, 增量编译下持有旧虚表的
  //   编译单元(.o 未重编)与新代码按新索引派发错位 —— isWarm(新槽位 k+1) 恰好命中旧虚表
  //   同槽位的 runLutExperimentSuite, 拿垃圾参数跑起 LUTEXP 实验矩阵后解引用垃圾 fb 崩溃。
  //   教训: 面板驱动基类虚表是全工程 ABI 契约, 加虚函数必须放【末尾】且改后全量重编;
  //   本需求改由 FreeInkDisplay 内部自跟踪 RST(_panelResetPending, 见 FreeInkDisplay.h)
  //   实现, 不动虚表。
  // 【作用】[2026-10-22 LUTEXP] 波形实验矩阵(串口 CMD:LUTEXP 专用调试入口, 产品路径绝不调用):
  //   基于 LUT_GC 对 WW 组做单变量逐项实验(单字节位改动/整组替换), 白基准旧帧 + 当前画面
  //   全清 → 5s 观察窗 → LUT_GC 恢复刷, 实证解码 UC8279 波形相位字节语义。
  //   默认空实现(其它面板 no-op, facade 侧已先行按 BoardConfig 拦截); 仅 UC8279Driver 覆写。
  // 【入参】bus —— EPD 总线; fb —— 当前帧缓冲(实验前由调用方画好白底+黑条+标记文字)。
  virtual void runLutExperimentSuite(EpdBus& bus, const uint8_t* fb) { (void)bus; (void)fb; }
  virtual void displayWindow(EpdBus& bus, const uint8_t* fb, const uint8_t* prev, uint16_t x, uint16_t y, uint16_t w,
                             uint16_t h, bool turnOff) {
    display(bus, fb, prev, RefreshMode::Fast, turnOff);
  }

  // True when displayStart() defers (returns true) rather than completing
  // inline. Lets the facade skip async scaffolding (shadow setup) on blocking
  // drivers without a trial call, and lets hosts size overlap buffers up
  // front. Must agree with what displayStart() actually returns.
  virtual bool supportsAsyncDisplay() const { return false; }

  // Two-call refresh split (CrossPoint EInkDisplay::triggerDisplay/completeDisplay).
  // For the shadowed async path the facade passes its own baseline copy as
  // `prev`, so the live fb may be redrawn immediately; otherwise `fb` must
  // stay intact until displayFinish() returns:
  // controllers whose post-waveform pipeline re-reads the host frame (UC8253 X3
  // syncs DTM1 and runs conditioning passes after BUSY) need it. The contract is
  // the caller does non-SPI CPU work in the gap and issues no other bus op until
  // displayFinish().
  //
  // displayStart() loads RAM, fires the waveform, and either:
  //   - returns true  -> a waveform is in flight; displayFinish() must run to
  //                      wait it out and do post-waveform work, or
  //   - returns false -> the refresh completed synchronously (nothing deferred);
  //                      displayFinish() is then a no-op.
  // The default is the fully-blocking display() (returns false), so a driver
  // gains the split only by overriding both. SSD1677 (X4) keeps the default:
  // its refresh is short and its post-waveform RED re-seed already lives inside
  // display(), matching CrossPoint's "X4 completes inline" behavior.
  virtual bool displayStart(EpdBus& bus, const uint8_t* fb, const uint8_t* prev, RefreshMode mode, bool turnOff) {
    display(bus, fb, prev, mode, turnOff);
    return false;
  }
  // `fb` is the just-displayed frame, re-supplied fresh by the facade at finish
  // time (not stashed at start): callers may release/realloc the buffer holding
  // it between the two calls, so the driver must not cache the pointer.
  virtual void displayFinish(EpdBus& bus, const uint8_t* fb) { (void)bus; (void)fb; }

  // Re-seed the controller's host-managed previous-frame plane (SSD1677 RED RAM)
  // with `buf`, WITHOUT triggering a refresh. A dual-buffer fast refresh only
  // writes RED from `prev` at its start, so between refreshes RED holds the frame
  // BEFORE the one on the panel. That is fine while paging (the next refresh
  // rewrites RED) but wrong at the moment the host releases its secondary buffer
  // for single-buffer fast-diff: the first prev==nullptr refresh reuses whatever
  // RED holds. Callers seed the on-screen frame here just before releasing so that
  // first differential diff has a correct baseline. Default no-op: controllers with
  // no host-managed previous-frame plane (X3 DTM1, M5) keep their own baseline.
  virtual void seedPreviousFrame(EpdBus& bus, const uint8_t* buf) { (void)bus; (void)buf; }

  // --- grayscale (dual-plane LSB/MSB) ---
  virtual bool supportsStripGrayscale() const { return false; }
  // True if the panel can display grayscale AT ALL (strip path or the base/copy
  // fallback). Pure B/W panels whose grayscale virtuals are no-ops (e.g.
  // SSD1680/E39P1) MUST return false so the reader skips the grayscale pass and
  // shows the page as plain B/W instead of going black. Defaults to strip
  // support so every strip-capable driver keeps working without an override.
  virtual bool supportsGrayscale() const { return supportsStripGrayscale(); }
  // Display `fb` as the base frame for a grayscale overlay that follows.
  // X3 runs the OEM pipeline (the "AA-pre-BW(mid)" bank as a differential
  // base update with calibrated drives); panels without a dedicated base
  // waveform fall back to a plain display() with `fallback` mode, preserving
  // their previous behavior.
  virtual void displayGrayscaleBase(EpdBus& bus, const uint8_t* fb, RefreshMode fallback, bool turnOff) {
    display(bus, fb, nullptr, fallback, turnOff);
  }

  // Grayscale preconditioning settle pass (OEM X3 "AA-pre-BW(mid)"), windowed
  // to the panel rect [x, x+w) x [y, y+h) like the OEM's PTL usage; fire after
  // the BW base frame is displayed, before grayscale planes are written.
  // Default no-op for panels whose grayscale needs no conditioning.
  virtual void preconditionGrayscale(EpdBus& bus, uint16_t x, uint16_t y, uint16_t w, uint16_t h) {
    (void)bus; (void)x; (void)y; (void)w; (void)h;
  }
  virtual void copyGrayscaleLsb(EpdBus& bus, const uint8_t* lsb) { (void)bus; (void)lsb; }
  virtual void copyGrayscaleMsb(EpdBus& bus, const uint8_t* msb) { (void)bus; (void)msb; }
  virtual void writeGrayscalePlaneStrip(EpdBus& bus, GrayPlane plane, const uint8_t* rows, uint16_t yStart,
                                        uint16_t numRows) {
    (void)bus; (void)plane; (void)rows; (void)yStart; (void)numRows;
  }
  virtual void displayGray(EpdBus& bus, const uint8_t* fb, bool turnOff, const unsigned char* lut, bool factoryMode) {
    (void)lut;
    (void)factoryMode;
    display(bus, fb, nullptr, RefreshMode::Fast, turnOff);
  }
  virtual void cleanupGrayscaleBuffers(EpdBus& bus, const uint8_t* bw) { (void)bus; (void)bw; }

  // --- optional, controller-specific hooks (no-op by default) ---
  virtual void requestResync(uint8_t settlePasses) { (void)settlePasses; }
  virtual void skipInitialResync() {}
  virtual void requestCompleteWaveformNextRefresh() {}
  // Interrupted-refresh cutoff tuning (ED2208: where the gate scan freezes).
  virtual void setFastRefreshCutoffMs(uint16_t ms) { (void)ms; }
  virtual uint16_t fastRefreshCutoffMs() const { return 0; }
  virtual void grayscaleRevert(EpdBus& bus, const uint8_t* fb) { (void)bus; (void)fb; }
  virtual void setCustomLut(EpdBus& bus, bool enabled, const unsigned char* data) { (void)bus; (void)enabled; (void)data; }
  // [2026-11-28 回退] 2026-11-20 曾在此(类末尾)新增 virtual void setSlowPll(bool) 供低电 PLL
  //   放慢门控(方案3), 用户实测黑影更容易出现, 已整体撤回 —— 虚表槽位随之消失, PlatformIO
  //   头依赖触发全量重编, 无旧虚表残留。详见 Uc8279Driver.cpp 同日注释。
};

}  // namespace freeink
