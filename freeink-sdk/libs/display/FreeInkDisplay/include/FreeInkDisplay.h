#pragma once

// FreeInk SDK — display facade.
//
// FreeInkDisplay is the stable, hardware-independent display API the firmware
// calls. It owns the framebuffer(s) and geometry and delegates every panel
// operation to a PanelDriver selected at begin(). Drivers per controller
// (SSD1677, UC8253-X3, ED2208-M5, UC8253-Murphy) live in standalone files and
// are linked per build; X3 and X4 are both linked in the generic ESP32-C3 bin
// and chosen at runtime (setDisplayX3()), so one binary drives both.
//
// The public surface below is byte-compatible with the EInkDisplay API, so
// firmware builds unchanged through the EInkDisplay.h alias.

#include <Arduino.h>
#include <BoardConfig.h>  // device flags (sizes the framebuffer for the largest panel)
#include <SPI.h>

#include "../src/bus/EpdBus.h"

namespace freeink {

class PanelDriver;

class FreeInkDisplay {
 public:
  FreeInkDisplay(int8_t sclk, int8_t mosi, int8_t cs, int8_t dc, int8_t rst, int8_t busy);
  ~FreeInkDisplay() = default;

  // Refresh modes (public contract — full / balanced-half / fast).
  enum RefreshMode { FULL_REFRESH, HALF_REFRESH, FAST_REFRESH };

  // Select panel geometry/controller before begin().
  void setDisplayX3();
  void setDisplayM5PaperColor();

  // M5 PaperColor: run the next refresh's OTP waveform to completion (one-shot).
  void requestCompleteWaveformNextRefresh();

  // M5 PaperColor: interrupted-refresh cutoff (ms). The cut freezes the gate
  void setFastRefreshCutoffMs(uint16_t ms);
  uint16_t fastRefreshCutoffMs() const;

  void begin();

  // Legacy compile-time dimensions kept for compatibility.
  static constexpr uint16_t DISPLAY_WIDTH = 800;
  static constexpr uint16_t DISPLAY_HEIGHT = 480;
  static constexpr uint16_t DISPLAY_WIDTH_BYTES = DISPLAY_WIDTH / 8;
  static constexpr uint32_t BUFFER_SIZE = DISPLAY_WIDTH_BYTES * DISPLAY_HEIGHT;
  static constexpr uint16_t X3_DISPLAY_WIDTH = 792;
  static constexpr uint16_t X3_DISPLAY_HEIGHT = 528;
  static constexpr uint16_t X3_DISPLAY_WIDTH_BYTES = X3_DISPLAY_WIDTH / 8;
  static constexpr uint32_t X3_BUFFER_SIZE = X3_DISPLAY_WIDTH_BYTES * X3_DISPLAY_HEIGHT;
  // Sized to the largest panel in the build — derived from the device set in the
  // registry (no device names here). One binary holds whichever panel is
  // runtime-selected; a single-device build gets exactly that panel's size.
  static constexpr uint32_t MAX_BUFFER_SIZE = BoardConfig::MAX_FRAMEBUFFER_BYTES;

  // Runtime dimensions
  uint16_t getDisplayWidth() const { return displayWidth; }
  uint16_t getDisplayHeight() const { return displayHeight; }
  uint16_t getDisplayWidthBytes() const { return displayWidthBytes; }
  uint32_t getBufferSize() const { return bufferSize; }

  // Frame buffer operations
  void clearScreen(uint8_t color = 0xFF) const;
  void drawImage(const uint8_t* imageData, uint16_t x, uint16_t y, uint16_t w, uint16_t h, bool fromProgmem = false) const;
  void drawImageTransparent(const uint8_t* imageData, uint16_t x, uint16_t y, uint16_t w, uint16_t h, bool fromProgmem = false) const;
  // Persistent black/white output inversion. Framebuffers remain in their
  // normal logical colors, so callers keep drawing exactly as before; the
  // facade transforms frames only while sending them to the panel. The first
  // refresh after a mode change is automatically promoted from FAST to HALF
  // so single-buffer differential panels cannot compare opposite polarities.
  void setInverted(bool inverted);
  bool toggleInverted();
  bool isInverted() const { return _inverted; }
#ifndef EINK_DISPLAY_SINGLE_BUFFER_MODE
  void swapBuffers();
#endif
  void setFramebuffer(const uint8_t* bwBuffer) const;

  // X3 grayscale preconditioning settle pass, windowed to the gray region in
  // physical panel coordinates; call after the BW base frame is displayed and
  // before the grayscale planes are written. The no-arg overload settles the
  // full frame. No-op on panels that do not need it. See
  // Uc8253X3Driver::preconditionGrayscale.
  void preconditionGrayscale();
  void preconditionGrayscale(uint16_t x, uint16_t y, uint16_t w, uint16_t h);

  // Display the framebuffer as the base frame for a grayscale overlay that
  // follows. X3 uses the OEM differential base waveform; other panels display
  // normally with `fallback` mode. See PanelDriver::displayGrayscaleBase.
  void displayGrayscaleBase(RefreshMode fallback = HALF_REFRESH, bool turnOffScreen = false);
  void copyGrayscaleBuffers(const uint8_t* lsbBuffer, const uint8_t* msbBuffer);
  void copyGrayscaleLsbBuffers(const uint8_t* lsbBuffer);
  void copyGrayscaleMsbBuffers(const uint8_t* msbBuffer);
  enum GrayPlane { GRAY_PLANE_LSB, GRAY_PLANE_MSB };
  void writeGrayscalePlaneStrip(GrayPlane plane, const uint8_t* rows, uint16_t yStart, uint16_t numRows);
  bool supportsStripGrayscale() const;
  bool supportsGrayscale() const;  // true if the panel can show grayscale at all
  // Restore controller RAM and frameBuffer to the given BW baseline after
  // grayscale. Available in both buffer modes (CrossPoint's dual-buffer HAL
  // wraps it directly).
  void cleanupGrayscaleBuffers(const uint8_t* bwBuffer);
#ifndef EINK_DISPLAY_SINGLE_BUFFER_MODE
  // Restore controller RAM and frameBuffer to the BW baseline after grayscale.
  // Uses frameBufferActive as the source (falls back to frameBuffer when the
  // secondary buffer has been released). Call once per page-turn after
  // displayGrayBuffer() to ensure the next BW draw targets a valid BW frame.
  void cleanupGrayscaleWithPreviousBuffer();
#endif

  void displayBuffer(RefreshMode mode = FAST_REFRESH, bool turnOffScreen = false);

  // Non-blocking refresh: pushes the frame, starts the panel waveform, and
  // returns (~25 ms) while the panel refreshes on its own (~0.3-2 s). Poll
  // refreshBusy(); the framebuffer is free to redraw the moment this returns
  // (the panel refreshes from its own RAM copy). Any blocking display call
  // waits out a pending async refresh first. In single-buffer mode this costs
  // one extra frame buffer (lazily heap-allocated) holding the last-displayed
  // frame as the differential baseline; if that allocation fails it falls
  // back to the blocking path.
  void displayBufferAsync(RefreshMode mode = FAST_REFRESH);
  // Async refresh without the single-buffer shadow (no extra RAM). The caller
  // promises (a) not to touch the framebuffer until the refresh completes
  // (waitRefreshComplete() / refreshBusy()==false / any blocking call), and
  // (b) to rebuild the controller's differential baseline itself before the
  // next differential update — e.g. the tiled-grayscale reader path, whose
  // cleanupGrayscaleBuffers() resyncs the baseline from the framebuffer.
  // In dual-buffer mode this is identical to displayBufferAsync().
  void displayBufferAsyncNoShadow(RefreshMode mode = FAST_REFRESH);
  // True while an async refresh is still running on the panel.
  bool refreshBusy();
  // Block until a pending refresh completes (no-op when none is): the async
  // window drains via the ISR edge wait (finishDisplayAsync), a trigger/complete
  // split via syncPendingAsync's displayFinish path.
  void waitRefreshComplete() {
    finishDisplayAsync();
    syncPendingAsync();
  }
  // True when the active driver's displayAsync() genuinely returns while the
  // panel refreshes; false where it falls back to a blocking refresh. Callers
  // can skip overlap scaffolding (e.g. whole-plane grayscale buffers) when
  // there is nothing to overlap.
  bool supportsAsyncRefresh() const;

  // ------------------------------------------------------------------------
  // CrossPoint EInkDisplay compatibility surface.
  //
  // These preserve the exact method names CrossPoint's HalDisplay / GfxRenderer
  // call, so that firmware builds unchanged through the EInkDisplay alias. Where
  // FreeInk's driver architecture already subsumes a CrossPoint optimization
  // (X4 RED-RAM baseline, single-buffer fast differential) the shim is a thin
  // state accessor; the real behavior lives in the driver.
  // ------------------------------------------------------------------------

  // Two-call refresh split. triggerDisplay() loads RAM and fires the waveform;
  // on X3 it returns while the ~130-770 ms waveform runs so the render task can
  // overlap non-SPI work, and completeDisplay() waits it out and performs the
  // post-waveform DTM1 sync + conditioning. On X4 the refresh completes inside
  // triggerDisplay() (short waveform, RED re-seeded inline) and completeDisplay()
  // is a no-op — matching CrossPoint's behavior. The framebuffer must not be
  // overwritten between the two calls; see PanelDriver::displayStart.
  void triggerDisplay(RefreshMode mode = FAST_REFRESH, bool turnOffScreen = false);
  void completeDisplay();

  // X4 async variant of the trigger/complete split (CrossPoint
  // EInkDisplay::triggerDisplayAsync/finishDisplayAsync). triggerDisplayAsync()
  // performs the full update (RAM writes, MASTER_ACTIVATION, buffer swap) but
  // returns while the waveform runs; finishDisplayAsync() sleeps until it
  // completes (busy-wait power/slice hooks active) and clears the pending
  // state. Between the calls the caller may do CPU/RAM-only work — the write
  // framebuffer is free (the swap already happened, the controller scans its
  // own RAM) — but must issue no display/bus operation; same-task contract as
  // triggerDisplay()/completeDisplay(). Every blocking display call self-heals
  // by waiting out an unfinished async refresh first (syncPendingAsync()).
  //
  // On X3, triggerDisplayAsync() falls back to triggerDisplay() — already
  // non-blocking there, with completeDisplay() as its finish — and
  // finishDisplayAsync() is a no-op.
  void triggerDisplayAsync(RefreshMode mode = FAST_REFRESH, bool turnOffScreen = false);
  void finishDisplayAsync();

  // True while a deferred refresh is in flight (any of the async/trigger entry
  // points until the finish/wait is consumed).
  bool isRefreshPending() const { return _refreshPending; }

  // Returns true (X4 only) when the controller's RED RAM holds the last-displayed
  // BW frame, i.e. a fast differential can diff against it. Always false on X3.
  // Diagnostic/advisory: FreeInk's SSD1677 driver keeps RED re-seeded after every
  // refresh, so the baseline is maintained without an explicit sync.
  bool isRedRamSynced() const { return _panelSel != PanelSel::X3 && _redRamSynced; }
  // Re-establish the X4 RED-RAM differential baseline from the displayed frame.
  // On FreeInk the SSD1677 driver already re-seeds RED after each single-buffer
  // refresh, so this only refreshes the advisory flag; kept for API parity.
  void syncRedRamFromFrameBuffer();

  // Opt in to X4 fast differential against the controller's retained RED-RAM baseline
  // while the secondary buffer is released. When set, a FAST refresh with no secondary
  // buffer keeps diffing against RED — the caller must have seeded it with
  // syncRedRamFromFrameBuffer() before releasing. When clear, such a FAST refresh
  // downgrades to HALF (see resolveReleasedMode) so it can't ghost off a stale baseline.
  void setSingleBufferFastDiff(bool enabled) { _singleBufferFastDiff = enabled; }
  bool singleBufferFastDiff() const { return _singleBufferFastDiff; }

  // X3-only: pick the fast (community) vs accurate (OEM) grayscale LUT bank.
  // FreeInk's X3 driver currently carries the single community `_gc` bank, so
  // this stores the preference for getFastGrayscaleLut() but does not yet switch
  // banks; see Uc8253X3Driver. No effect on X4.
  void setFastGrayscaleLut(bool fast) { _fastGrayscaleLut = fast; }
  bool getFastGrayscaleLut() const { return _fastGrayscaleLut; }

  // True when the runtime-selected panel is the Xteink X3 (X4 returns false).
  bool isX3Mode() const { return _panelSel == PanelSel::X3; }

  // EXPERIMENTAL: Windowed update - display only a rectangular region
  void displayWindow(uint16_t x, uint16_t y, uint16_t w, uint16_t h, bool turnOffScreen = false);

  // [e39p1 强制全清 2026-08-05] Activity 切换时由上层( ActivityManager )调一次：置位标志后，
  // 下一次 displayBuffer 把差分基准 _prevFb 清成全白并强制 FULL_REFRESH(驱动走 LUT_GC 黑闪强清)，
  // 使 SSD1680 旧RAM=全白 → 所有像素走「白→新」、黑→黑(BB)也被强驱，根治跨 Activity 残留重影
  // （如「设置返回主页后图书黑底残留设置选项字」）。仅消费一次(闪一下)，之后 _prevFb 在末尾
  // memcpy 更新为新帧，恢复差分 DU 不闪。仅在 EINK_DISPLAY_SINGLE_BUFFER_MODE(e39p1) 生效。
  void forceFullClearNext();
  // 【作用】[2026-10-22 白刷] 与 forceFullClearNext() 同机制的"白刷"变体: 下一次 displayBuffer
  //   照样清白 _prevFb + 强制全清，白侧波形面板上过程整屏白闪而非黑闪。
  //   实现路径: 置 _forceFullClear(复用既有清白/强制分支) + 调 _driver->armSoftClearNext()(预约
  //   波形)。未覆写 armSoftClearNext 的面板为空实现 → 行为退化为普通 GC 黑闪。
  //   [2026-10-22 v2.1 生效] UC8279(e39p1) soft 预约真实走白刷(LUT_SOFT = LUT_GC 5 字节差,
  //   整屏白闪 ~600ms 过渡, 原 GC 黑闪 880ms), 见 Uc8279Driver.cpp 表定义处注释。仅消费一次。
  //   仅在 EINK_DISPLAY_SINGLE_BUFFER_MODE(e39p1) 生效。
  void forceSoftClearNext();
  // 【作用】[2026-11-06 深度清屏 v2] 与 forceFullClearNext() 同机制的"深度 GC"变体: 下一次
  //   displayBuffer 照样清白基准 + 强制全清, 但驱动波形改走 LUT_GC_DEEP(WW/BW/WB 恢复总功
  //   24→58 帧, 拆散 ≤14 帧多相位, 极性功对称)。
  //   用途: 单遍 GC 清不动的累积残影(EPUB 阅读期 SOFT 白刷欠驱动累积), 退出阅读器时使用。
  //   实现: 置 _forceFullClear(复用清白/强制分支) + _driver->forceDeepClearNext()(预约波形)。
  //   未覆写该钩子的面板为空实现 → 退化为普通 GC 黑闪, 零影响。
  //   代价: e39p1 上该次刷新 ~1200ms(普通 GC 880ms + 恢复相位加深)。仅消费一次。
  //   仅在 EINK_DISPLAY_SINGLE_BUFFER_MODE(e39p1) 生效。
  void forceDeepClearNext();
  // 【作用】[2026-11-06 双遍清屏] "白刷→断电静置→黑刷"两遍独立刷新的预约(详见 Uc8279Driver.h):
  //   下一次 displayBuffer 先 LUT_SOFT 白闪(~600ms) → 0x02 断电静置 200ms → 再 LUT_GC_DEEP
  //   黑闪(~1190ms)强驱钉死末态, 总过场 ~2s。用途: 单遍 GC/GC_DEEP 仍撤场噪点的 EPUB 退出场景。
  //   实现: 置 _forceFullClear(复用清白/强制分支) + _driver->forceDoubleClearNext()(预约档 2)。
  //   未覆写钩子的面板退化为普通 GC 黑闪。仅消费一次; 仅在 EINK_DISPLAY_SINGLE_BUFFER_MODE(e39p1) 生效。
  void forceDoubleClearNext();
  // 【作用】[2026-10-22 LUTEXP] UC8279 波形实验矩阵(串口 CMD:LUTEXP 专用调试入口, 产品路径
  //   绝不调用): 基于 LUT_GC 按 LutExpDef 逐项实验(单字节位改动/整组替换/groupMask 多组补丁),
  //   白基准旧帧 + 当前画面全清 → 5s 观察窗 → LUT_GC 恢复刷, 用于实证解码 UC8279 波形相位格式。
  //   非 e39p1/UC8279 面板 no-op。阻塞约 55s; 实验绕过 displayBuffer/_prevFb, 调用方
  //   (main.cpp)在套件结束后自行做一次 forceFullClearNext+displayBuffer 恢复 facade 一致性。
  void runLutExperimentSuite();
  // [e39p1 切换纯黑屏 2026-08-06] Activity 切换时由上层( ActivityManager )调一次：置位标志后，
  // 下一次 displayBuffer 先显示一块纯黑屏(帧缓冲填全黑、差分基准填全白 → LUT_GC 强黑驱动 BW 组
  // 把整屏驱成纯黑)，再正常渲染新 Activity(由 forceFullClearNext 决定 GC 重饱和内容)。用于把
  // 切换的「闪」从「灰白闪」改成「纯黑屏」，视觉上是干净的黑场过渡。仅消费一次，且仅在
  // EINK_DISPLAY_SINGLE_BUFFER_MODE(e39p1) 生效；其它面板走普通全清兜底。
  void clearToBlack();
  void displayGrayBuffer(bool turnOffScreen = false, const unsigned char* lut = nullptr, bool factoryMode = false);

  // [e39p1 低内存救急 2026-08-31] 临时释放 / 按需重建「差分基准帧缓冲」_prevFb(52992B = 51.75KB)。
  // 【为什么需要】WebServer 这类网络 Activity 运行时屏幕是断电的(PWR GPIO12 = OFF)，_prevFb 完全
  //   闲置，却占掉内部 DRAM 总容量(301.6KB)的 17%。实测此时 DRAM 只剩 free=8.0KB / largest=4.2KB，
  //   lwIP 连【入站 TCP 包】都分配不出 pbuf → 浏览器的 ACK 被丢弃 → 发送窗口永不释放 → 任何大于
  //   TCP_SND_BUF(5744B) 的响应都会永久卡死(实测 /files 48916B：20s 只发出 5840B)。
  // 【用法】上层进入高内存压力场景时调 releasePrevFrameBuffer()；退出后调 ensurePrevFrameBuffer()
  //   重建，并【务必】再调 forceFullClearNext() —— 重建的 _prevFb 是全白基准，与面板残留画面不一致，
  //   必须强制一次 GC 全清，否则会出现残影。
  // 【安全性】不必担心释放期间发生刷新：displayBuffer() 入口会自动 ensurePrevFrameBuffer()，
  //   重建成功则正常刷新，失败则本帧放弃刷新(早退)而不会崩溃。即"释放"只是尽力优化。
  // 【作用范围】仅在 EINK_DISPLAY_SINGLE_BUFFER_MODE(e39p1) 生效；双缓冲构建(X3)无 _prevFb，二者为空操作。
  // 【返回值】(ensure) true = _prevFb 可用；false = 分配失败(内存仍紧张，本帧将放弃刷新)。
  //   [2026-11-10 黑基常开化(FLASH_SOFT_DU)] 黑基模式下本函数恒返回 true 且【不分配】——黑台账
  //   (控制器 0x10 恒黑)就是差分基准, 52KB 全程退休; 图像豁免页(ImageViewer/BmpViewer)先
  //   setBlackBaseMode(false) 再调, 才会真实分配。begin() 也不再预分配(e39p1 NZ12)。
  //   [2026-11-16 v2] 曾试过"黑基下分配 52KB scratch 池"方案, 用户否决(堆太紧)——撤回。
  //   图片解压改走【渲染前借主帧缓冲】(EpubReaderActivity::renderContents 的 FrameBufferLoan
  //   pass), 不新增任何常驻分配, 本函数黑基语义保持"恒 true 不分配"不变。
  void releasePrevFrameBuffer();
  bool ensurePrevFrameBuffer();

  // [e39p1 EPUB 图片解压适配 2026-09-22] 把 _prevFb(差分基准帧缓冲, 52992B=51.75KB)的存储"借出"给
  //   buildscratch 注册表(保持分配、不 free), 供内存饥渴的流式解压阶段(InflateStream::init(true) 的
  //   ~43KB 状态+32KB 滑窗)零堆占用地借用, 替代 releasePrevFrameBuffer() 的 free + ensurePrevFrameBuffer
  //   的 realloc(后者会让最大连续块随会话衰减, 见 GfxRenderer.cpp:180; 且 realloc 失败时图片会空白)。
  //   EPUB 惰性提取在页面绘制中途同步执行、主帧缓冲并未借给 buildscratch(buildscratch 单槽为空),
  //   故本借出稳占该槽; init(true) 的 claim(43KB) 命中 52KB _prevFb → 滑窗零堆, 对任意 DEFLATED
  //   压缩图的 epub 都稳定出图(不再依赖脆弱的 52KB 连续空洞)。
  // 【入参】无。
  // 【返回值】bool —— true=已借出(_prevFb 存在且非 baseless 的 null); false=_prevFb 为 null(如 baseless
  //   模式), 此时调用方应回退到堆分配(与旧逻辑一致)。
  bool lendPrevFrameBufferStorage();
  // 【作用】收回 lendPrevFrameBufferStorage 借出的 _prevFb: 仅从 buildscratch 注销(不 free; _prevFb 仍持有
  //   解压期写入的 tinfl 状态/滑窗垃圾)。随后由调用方的 forceFullClearNext() 在下一次 displayBuffer 把
  //   _prevFb 清白 + 强制 FULL_REFRESH + 重存为新帧基准(见 displayBuffer 的 _forceFullClear 分支),
  //   不会残影。只在本实例确实借出了 _prevFb 时才 reclaim, 不误伤其它借出(如主帧缓冲的 FrameBufferLoan)。
  // 【入参】无。
  // 【返回值】无。
  void returnPrevFrameBufferStorage();

  // [e39p1 baseless 全刷模式 2026-09-15] 传书/热点类界面(onEnter)调用进入"无基准全刷"模式:
  //   - 内部立即 releasePrevFrameBuffer()(回收 52KB 内部 DRAM);
  //   - 置 _baselessMode=true: 此后 displayBuffer()/displayBufferAsync() 不再重建 _prevFb,
  //     所有刷新走 baseless FULL_REFRESH(无 _prevFb 参与), 即"全刷"。
  //   用途: 传书类界面屏幕常断电(完全不需要差分), 释放 52KB 给 WebServer/lwIP 用,
  //   并彻底避免旧逻辑"首帧后 ensure 重建 _prevFb → 52KB 又被吃掉"的反复(以及靠 fragBuffer
  //   撑碎堆逼 malloc 失败的 hack)。退出时务必调 setBaselessMode(false) 恢复(下一界面首帧
  //   forceFullClearNext 会自动重建 _prevFb 并 GC 全清, 无残影)。
  void setBaselessMode(bool enabled);
  bool isBaselessMode() const { return _baselessMode; }
  // 【作用】[2026-11-07 黑基准差分] EPUB 深色模式(黑底白字)专用刷新模式 —— "纯黑即默认页":
  //   控制器 old RAM(0x10) 进入时写一次全黑, 此后恒黑不再写; 每帧只写新帧(0x13), 面板用
  //   LUT_DU 差分对比"黑 old vs 新帧"逐像素驱动。黑底页面间 90%+ 像素为"黑→黑"→ 不驱动 →
  //   【翻页无整屏白闪】; 且差分基准是常量黑, 不需要主机侧 52KB 帧缓存(_prevFb 保持释放,
  //   52KB 继续留给中文字形缓存)。
  //   建立时序: 置位后第一次 displayBuffer 为"建立帧"——驱动经 kBlackOldRamSentinel 把 0x10
  //   写全黑 + LUT_GC 强驱(清进入前旧画面 + 落深色内容帧, 该帧 ~880ms 黑闪, 每会话一次);
  //   之后每帧走 DU 差分(~480ms, 无白闪)。上层周期预约 forceFullClearNext(清残影)在本模式下
  //   消费为"跳过 0x10 的 GC": old RAM 仍黑, GC 把面板强驱回黑底新帧, 黑基准天然维持。
  //   残影说明: 上一页文字位置 new=黑 → LUT 判"黑→黑"仅 BB 组 1 帧黑驱维持, 残影淡出较慢,
  //   由周期 GC 兜底(EPUB 的 pagesUntilFullRefresh 节奏)。仅 e39p1 家族(UC8279 双 RAM)生效,
  //   其它面板 no-op。退出务必调 setBlackBaseMode(false)(恢复 old RAM 写全白语义, 下一界面
  //   forceFullClearNext 全清重建白底)。
  // 【入参】enabled —— true=进入黑基准差分模式; false=退出(恢复常规 baseless/差分路径)。
  // 【返回值】无。
  // 【前置】须在 setBaselessMode(true) 之后调用(黑基不使用 _prevFb; 退出时先 setBlackBaseMode(false)
  //   再 setBaselessMode(false))。
  //   [2026-11-10 黑基常开化(FLASH_SOFT_DU)] 定义 FLASH_SOFT_DU 后本模式成为全局默认: begin() 开机
  //   即置位(仅 e39p1 NZ12), 各页 onExit 不再关(调用方 false 分支在 FLASH_SOFT_DU 下被跳过), 唯一
  //   豁免 = 图像查看页(ImageViewer/BmpViewer, 进=关/出=重开)。未定义宏时本函数整体 no-op。
  void setBlackBaseMode(bool enabled);
  bool isBlackBaseMode() const { return _blackBaseMode; }
  // [2026-11-03 传书屏白刷周期 / 2026-11-06 已废弃] 传书类界面专用"白刷周期"取值: 单次会话刷新次数
  //   远小于本值, 使 baseless 降级分支在会话内几乎不黑刷 —— 等效"白刷-only"。
  //   [2026-11-06] 用户指令"所有触发白刷的操作都改成黑刷"后本常量已无调用方(传书页全部改
  //   setWhiteFlashPeriod(0), 默认周期也改 0), 保留定义仅供回滚参考。EPUB 阅读器显式 setWhiteFlashPeriod(7)。
  static constexpr int kWhiteFlashPeriodTransfer = 1000000;
  // [2026-11-02 EPUB 白刷周期 / 2026-11-06 全量白→黑] 设置 baseless 降级分支的白刷周期(每 N 次白刷后
  //   第 N+1 次黑刷)。默认 kWhiteFlashPeriodDefault(=0, 每帧黑刷), 覆盖即影响后续所有 baseless 帧;
  //   须在 setBaselessMode(true) 之后调用(因 setBaselessMode 会重置周期为默认 0)。
  //   仅 EPUB 阅读器调为 7 保留阅读期白刷; 其它 baseless 活动不再调用(=0, 全黑刷)。
  //   0 = 每帧都黑刷(禁白刷); 负值被钳回默认 0(等效全黑)。
  void setWhiteFlashPeriod(int period);

  // [2026-11-28 回退] 2026-11-20 方案3 的 void setSlowPll(bool) 声明/实现已整体撤回
  //   (用户实测黑影更容易出现), 详见 Uc8279Driver.cpp 同日注释。

  void refreshDisplay(RefreshMode mode = FAST_REFRESH, bool turnOffScreen = false);

  // Hint the X3 policy to run a one-shot full resync on next update.
  void requestResync(uint8_t settlePasses = 0);
  void skipInitialResync();

  // debug function
  void grayscaleRevert();

  // LUT control
  void setCustomLUT(bool enabled, const unsigned char* lutData = nullptr);

  // Power management
  void deepSleep();

  // Optional hooks fired around long BUSY waits (~0.3-2 s per refresh), so host
  // firmware can apply its own power policy (e.g. reduce the CPU clock) for the
  // wait window. Forwards to the bus, which owns every driver's busy-polling.
  // See EpdBus::setBusyWaitHooks for firing semantics.
  void setBusyWaitHooks(void (*beginHook)(), void (*endHook)()) { _bus.setBusyWaitHooks(beginHook, endHook); }

  // Optional slice hook replacing the BUSY poll delay once a wait has proven
  // long, so host firmware can sleep through the refresh instead of polling.
  // See EpdBus::setBusyWaitSliceHook for the contract.
  void setBusyWaitSliceHook(bool (*sliceHook)(int8_t busyPin, uint8_t busyLevel)) {
    _bus.setBusyWaitSliceHook(sliceHook);
  }

  // Access to frame buffer
  uint8_t* getFrameBuffer() const { return frameBuffer; }
  // [诊断 2026-08-04] 差分刷新基线缓冲(上一帧)访问器:仅用于截屏差分诊断,
  // 暴露 _prevFb 给上层,便于 PC 端对比"驱动窗口实际会送哪些像素"。
  uint8_t* getPrevFrameBuffer() const { return _prevFb; }
  bool framebufferReady() const { return frameBuffer != nullptr; }

  // Copy the just-displayed frame (frameBufferActive) back into the write buffer.
  // displayBuffer() ends with swapBuffers(), so the write buffer would otherwise
  // hold the frame from two refreshes ago. Call this before patching a few regions
  // and re-displaying instead of fully re-rendering. No-op in single-buffer mode.
  void syncWriteBufferFromActive() const;

  // Release the framebuffer(s) — and the single-buffer async shadow — back to
  // the heap. After this call no display operations may be performed until
  // reallocBuffers() (or begin()) runs; the panel keeps showing its last
  // refreshed image. Two intended uses: transient sessions that reboot on
  // exit (e.g. a web UI), and lending ~48-100 KB to a memory-hungry phase
  // such as a chapter layout build. Safe no-op if already released.
  void releaseBuffers();

  // Reallocate after releaseBuffers(): buffers come back white (0xFF), so the
  // caller must fully redraw before the next display call. Returns false if
  // the heap cannot supply the buffers (the display is then unusable).
  bool reallocBuffers();

  // Lend the primary framebuffer's STORAGE to a transient in-heap build (a
  // chapter/catalog layout) WITHOUT freeing it. Unlike releaseBuffers() +
  // reallocBuffers(), the allocation never moves: freeing and re-mallocing
  // the 48 KB relocated it to a fresh heap position each cycle and
  // progressively fragmented the (PSRAM-less) heap until large arenas could
  // no longer be allocated. Here the caller borrows the framebuffer's own
  // bytes as build scratch; rendering is unavailable (getFrameBuffer() is
  // null) until returnBuildStorage(). Returns the buffer and its usable byte
  // length; null if already lent. Single-buffer path only (the C3 case).
  uint8_t* lendBuildStorage(uint32_t* sizeOut);

  // Reclaim the storage lent by lendBuildStorage(): re-enables rendering and
  // clears the framebuffer to white (the build overwrote it), so the caller
  // must fully redraw. Cannot fail (no allocation). No-op if not lent.
  void returnBuildStorage();

#ifndef EINK_DISPLAY_SINGLE_BUFFER_MODE
  // Release only the secondary (previous-frame) buffer to free ~48-52 KB
  // temporarily — e.g. during chapter compilation when no rendering is
  // happening. Available on every dual-buffer build (not just PSRAM ones):
  // CrossPoint's C3 lends the buffer out of internal DRAM. BW display keeps working.
  // Fast differential refresh continues only if the caller opts in with
  // setSingleBufferFastDiff(true) after seeding RED (syncRedRamFromFrameBuffer) just
  // before the release; the SSD1677 driver then diffs against — and re-seeds — the
  // controller's retained RED plane. Without the opt-in a FAST refresh downgrades to
  // HALF (resolveReleasedMode) so it can't ghost off a stale baseline. Grayscale AA is
  // unavailable until restored with reallocSecondaryBuffer(). No-op if already released.
  // Returns true if freed.
  bool releaseSecondaryBuffer();

  // Reallocate the secondary buffer after releaseSecondaryBuffer(). Seeds it
  // from the live framebuffer — the on-screen frame in released mode — so the
  // previously-displayed-frame contract holds and the next FAST refresh diffs
  // against a correct RED baseline (seeding white ghosts the first post-realloc
  // page; see the .cpp). Call BEFORE drawing the next frame into the
  // framebuffer. Returns true on success; false if malloc fails.
  bool reallocSecondaryBuffer();

  // Returns true if the secondary buffer is currently allocated.
  bool hasSecondaryBuffer() const;

  // Lend the secondary buffer's memory to the host WITHOUT freeing it: the
  // display drops to single-buffer mode exactly like releaseSecondaryBuffer()
  // (same fast-diff/refresh semantics apply), but the block stays owned here
  // and is handed to the caller for scratch use (e.g. a section-build arena).
  // Unlike release/realloc, the memory never enters the heap, so nothing can
  // allocate inside it and returnSecondaryBuffer() CANNOT fail — the
  // realloc-failure / fragmented-hole class of bugs is impossible by
  // construction. Returns nullptr if there is no secondary buffer or it is
  // already lent. *size receives the block size.
  uint8_t* borrowSecondaryBuffer(size_t* size);

  // Take the lent block back and restore dual-buffer mode. Seeds the buffer
  // from the live framebuffer and arms the one-shot RED-baseline handling,
  // identical to reallocSecondaryBuffer() (the build clobbered the contents).
  // Returns false only if nothing was lent.
  bool returnSecondaryBuffer();
#endif  // !EINK_DISPLAY_SINGLE_BUFFER_MODE

  // Save the current framebuffer to a PBM file (desktop/test builds only)
  void saveFrameBufferAsPBM(const char* filename);

 private:
  void selectDriver();
  // Block until a pending async refresh completes (no-op when none is).
  // Every blocking panel operation calls this before touching the bus.
  void syncPendingAsync();
  // Shared body of displayBufferAsync() / triggerDisplayAsync(): fire the
  // update and return while the waveform runs (_asyncPending set).
  void displayAsyncImpl(RefreshMode mode, bool turnOffScreen, bool noShadow = false);
  // One framebuffer-sized heap block (runtime panel's bufferSize, not
  // MAX_BUFFER_SIZE): PSRAM-first where available. Valid only after begin()
  // has seeded geometry / panel selection is final.
  uint8_t* allocFrameBufferStorage() const;
#ifndef EINK_DISPLAY_SINGLE_BUFFER_MODE
  // Downgrade a FAST request to HALF when the secondary (previous-frame) buffer is
  // released and the caller hasn't opted into single-buffer fast-diff — mirrors the
  // open-x4 EInkDisplay::triggerDisplay downgrade. X4 only; see the .cpp for rationale.
  RefreshMode resolveReleasedMode(RefreshMode mode) const;
#endif

  EpdPins _pins;
  EpdBus _bus;
  PanelDriver* _driver = nullptr;

  // Async refresh state: pending flag + (single-buffer mode) a lazily
  // allocated shadow of the last-displayed frame, used as the differential
  // baseline while the app redraws the live framebuffer. _shadowValid drops
  // whenever a blocking display path runs (the controller RAM then holds the
  // baseline again).
  // One pending flag for every deferred refresh (X4 async fire, X3 split);
  // drained by syncPendingAsync() through the driver's displayFinish().
  bool _refreshPending = false;
  uint8_t* _asyncShadow = nullptr;
  bool _shadowValid = false;
  bool _buildLent = false;  // framebuffer storage lent to a build (see lendBuildStorage)

#ifndef EINK_DISPLAY_SINGLE_BUFFER_MODE
  // Secondary buffer lent to the host (see borrowSecondaryBuffer): the block
  // this points at is still owned by frameBuffer0/1; frameBufferActive is null
  // while lent so all released-mode display semantics apply unchanged.
  uint8_t* _secondaryLent = nullptr;
  // One-shot, armed by reallocSecondaryBuffer(): the controller's RED RAM still
  // holds the on-screen frame (host allocation never touches controller RAM),
  // while the fresh secondary may not — the host may have scribbled or cleared
  // the framebuffer between release and realloc (blocking section builds do:
  // image warm + clearScreen before the realloc), so the seed copied there is
  // unproven. The next full-frame FAST must diff against the retained RED
  // baseline (prev = nullptr, single-buffer path; the driver's post-refresh
  // resync then re-establishes BW/RED from the displayed frame) instead of
  // pushing the unproven secondary into RED — pushing a wrong baseline leaves
  // undriven pixels: a baked-in ghost of whatever the panel showed (e.g. the
  // indexing popup) until the next absolute waveform. A non-fast update
  // rewrites RED absolutely anyway and just clears the flag.
  bool _redBaselineAuthoritative = false;
  // Consume the one-shot for a full-frame update: returns the prev pointer the
  // driver should diff against for `effectiveMode`.
  const uint8_t* consumePrevFrameFor(RefreshMode effectiveMode);
#endif

  enum class PanelSel : uint8_t { X4, X3, M5 };
  PanelSel _panelSel = PanelSel::X4;

  // CrossPoint compatibility state (see the compatibility surface above).
  // _redRamSynced mirrors whether the X4 RED-RAM baseline is current (advisory);
  // the other two are caller preferences echoed back to CrossPoint's HAL.
  bool _redRamSynced = false;
  bool _singleBufferFastDiff = false;
  bool _fastGrayscaleLut = false;
  bool _inverted = false;
  bool _inversionDirty = false;

  // Runtime display geometry (seeded from the driver at begin()).
  uint16_t displayWidth = DISPLAY_WIDTH;
  uint16_t displayHeight = DISPLAY_HEIGHT;
  uint16_t displayWidthBytes = DISPLAY_WIDTH_BYTES;
  uint32_t bufferSize = BUFFER_SIZE;

  // Frame buffer (facade-owned), heap-allocated in begin() on every build:
  // PSRAM-first on devices with it (see FREEINK_FB_PSRAM in BoardConfig.h),
  // internal DRAM otherwise. Heap-backed even without PSRAM so hosts with a
  // single tight heap (ESP32-C3) can lend the buffer out via
  // releaseBuffers()/reallocBuffers() during memory-hungry phases.
  uint8_t* frameBuffer0 = nullptr;
  uint8_t* frameBuffer = nullptr;
  // [e39p1 差分刷新 2026-08-03] 单缓冲构建只有一块帧缓冲，额外分配「上一帧」基准块，
  // 作为差分刷新的旧 RAM 内容来源（双缓冲构建用 frameBufferActive 承担此角色）。
  // 仅在 EINK_DISPLAY_SINGLE_BUFFER_MODE 下分配（见 begin()）。
  uint8_t* _prevFb = nullptr;
  // [e39p1 冷启动白清屏 2026-08-03] e-ink 断电保留上一帧图像；若上次停在 4gray/异常画面，
  // 冷启动首屏只做「白→内容」差分会保留那张残图（你看到的「暗磨砂」）。故首屏强制一次
  // GC 全清建立干净白底，之后所有刷新走差分 DU（不闪、无余影）。仅上电后第一次 displayBuffer 触发。
  bool _firstDisplaySinceBoot = true;
  // [e39p1 强制全清 2026-08-05] ActivityManager 在 Activity 切换时置位；displayBuffer 消费一次
  // (把 _prevFb 清白 + 强制 FULL_REFRESH) 后清位。用于跨 Activity 残留重影的根治。
  bool _forceFullClear = false;
  // [e39p1 baseless 黑闪全清 2026-10-27] 与 _forceFullClear 配套, 但专门给"无基准降级分支"用:
  //   forceFullClearNext() 现在同时置本标志, 使 displayBuffer 的 baseless 降级分支跳过白刷预约 →
  //   驱动走 LUT_GC 默认 = 黑闪全清(周期全刷/Activity 切换)。forceSoftClearNext() 不置本标志 → 白刷不变。
  //   (baseless 降级分支原本无条件 armSoftClearNext, 把 _forceFullClear 的黑闪意图吞掉, 这是 bug)
  bool _forceGcNext = false;
  // [e39p1 baseless 全刷模式 2026-09-15] 见 setBaselessMode(): true=无基准全刷模式(永不重建 _prevFb)。
  bool _baselessMode = false;
  // [2026-11-07 黑基准差分] 黑基准模式状态(仅 e39p1 家族置位, 见 setBlackBaseMode):
  //   _blackBaseMode = 模式开关(置位时 displayBuffer 走黑基分支, 不用 _prevFb/白刷周期);
  //   _blackBaseEstablished = 控制器 old RAM 是否已写入全黑(建立帧 sentinel 消费后置 true;
  //   退出模式/重新进入时复位 → 下次 displayBuffer 重建)。各 1 字节 DRAM, 零增量合规。
  bool _blackBaseMode = false;
  bool _blackBaseEstablished = false;
  // [2026-11-09 黑基准 RST 跟踪] 控制器自上次黑基建立帧以来是否发生过(或即将发生)RST 复位。
  //   RST 会把控制器 RAM(0x10 黑基准)打回不确定态, 黑基模式却持续跳过 0x10 写入 → 必须
  //   重建。两个 RST 来源入口置位: begin()(RST 脉冲, screenPowerOn/boot 路径)与 deepSleep()
  //   (0x07/0xA5 后下一次推屏必走 RST 全量唤醒, screenPowerOff 路径)。黑基分支消费一次
  //   (转建立帧)后清零。注意: 刻意【不】用虚钩子查驱动 _warm —— 虚表中间插桩 + 增量编译
  //   曾致槽位错位 crash(2026-11-09 LoadProhibited, 见 PanelDriver.h 同日注释)。
  //   1 字节 DRAM, 零增量合规。
  bool _panelResetPending = false;
  // [e39p1 白刷周期黑闪 2026-10-31 / 2026-11-02] 无基准(baseless)降级分支的"白刷计数器": 每 _whiteFlashPeriod
  //   次白刷(LUT_SOFT)后, 第 (_whiteFlashPeriod+1) 次自动改为黑刷(LUT_GC 黑闪全清), 周期性
  //   清残影、防长期白刷累积的灰底/鬼影。仅 baseless 降级分支(_prevFb 缺失)累积; 上层显式
  //   forceFullClearNext()(黑刷)或进入 baseless 模式(setBaselessMode(true))会重置计数。非零 PSRAM /
  //   双缓冲构建不走本分支, 计数无用。
  uint32_t _whiteFlashCount = 0;
  // [e39p1 白刷周期 2026-11-03 / 2026-11-06 全量白→黑] baseless 降级分支的"白刷周期"(每 N 次白刷后
  //   第 N+1 次改黑刷)。默认 kWhiteFlashPeriodDefault(=0, 每帧黑刷禁白刷) —— 用户指令"所有触发白刷的
  //   操作都改成黑刷"后, 所有 baseless 界面(PhonePush/CloudBookDownload/VRCode/SystemUpdate/传书页)
  //   统一每帧黑闪; 唯一例外 EPUB 阅读器显式 setWhiteFlashPeriod(7) 保留阅读期白刷。
  //   须在 setBaselessMode(true) 之后调用, 因 setBaselessMode() 会把本周期重置回默认(0)。
  int _whiteFlashPeriod = 0;
  // [e39p1 切换纯黑屏 2026-08-06] ActivityManager 在 Activity 切换时(与 forceFullClearNext 同点)置位；
  // displayBuffer 消费一次：先把当前帧暂存、帧缓冲填全黑 + 基准填全白 → LUT_GC 强黑驱动整屏纯黑，
  // 恢复帧内容并把基准置黑，随后 forceFullClearNext 决定新 Activity 走 GC/DU。用于切换过渡黑场纯黑化。
  bool _forceBlackScreen = false;
#ifndef EINK_DISPLAY_SINGLE_BUFFER_MODE
  uint8_t* frameBuffer1 = nullptr;
  uint8_t* frameBufferActive = nullptr;
#endif
};

}  // namespace freeink
