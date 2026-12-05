#pragma once
#include <Arduino.h>
#include <EInkDisplay.h>

class HalDisplay {
 public:
  // Constructor with pin configuration
  HalDisplay();

  // Destructor
  ~HalDisplay();

  // Refresh modes
  enum RefreshMode {
    FULL_REFRESH,  // Full refresh with complete waveform
    HALF_REFRESH,  // Half refresh (1720ms) - balanced quality and speed
    FAST_REFRESH   // Fast refresh using custom LUT
  };

  // Pass seamless=true on any path where the panel already shows the
  // content it should after begin() returns (silent reboot's popup,
  // sleep-wake with a restored buffer). Skips the wakeup-gated
  // requestResync() and defuses the SDK's X3 _x3InitialFullSyncsRemaining
  // counter; otherwise the first two paints get promoted to FULL
  // (~770ms each on X3).
  void begin(bool seamless = false);

  // Display dimensions
  static constexpr uint16_t DISPLAY_WIDTH = EInkDisplay::DISPLAY_WIDTH;
  static constexpr uint16_t DISPLAY_HEIGHT = EInkDisplay::DISPLAY_HEIGHT;
  static constexpr uint16_t DISPLAY_WIDTH_BYTES = DISPLAY_WIDTH / 8;
  static constexpr uint32_t BUFFER_SIZE = DISPLAY_WIDTH_BYTES * DISPLAY_HEIGHT;

  // Frame buffer operations
  void clearScreen(uint8_t color = 0xFF) const;
  void drawImage(const uint8_t* imageData, uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                 bool fromProgmem = false) const;
  void drawImageTransparent(const uint8_t* imageData, uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                            bool fromProgmem = false) const;

  void displayBuffer(RefreshMode mode = RefreshMode::FULL_REFRESH, bool turnOffScreen = false);
  // [e39p1 去重影 2026-08-03] 窗口化刷新：只刷新帧缓冲矩形 (x,y,w,h) 区域（GC 强波形），
  // 用于「选中行移动」等局部更新，避免整屏白闪且消除残影。坐标单位为帧缓冲像素。
  void displayWindow(uint16_t x, uint16_t y, uint16_t w, uint16_t h, bool turnOffScreen = false);
  // [e39p1 强制全清 2026-08-05] Activity 切换时由 ActivityManager 调一次：下一次 displayBuffer
  // 将差分基准清白并强制 FULL_REFRESH(LUT_GC 黑闪强清)，根治跨 Activity 残留重影。仅消费一次。
  void forceFullClearNext();
  // [2026-10-22 白刷] forceFullClearNext 的"白刷"变体：下一次 displayBuffer 照样清白基准 + 强制
  //   全清，白侧波形面板上全清过程整屏白闪而非黑闪。
  //   透传到 FreeInkDisplay::forceSoftClearNext()；不支持白侧波形的面板自动退化为普通 GC 黑闪。
  //   [2026-10-22 白刷回滚] UC8279 白刷表实测驱黑已删, 驱动侧 soft 预约现回落 LUT_GC(黑闪)。
  void forceSoftClearNext();
  // [2026-11-06 深度清屏 v2] forceFullClearNext 的"深度 GC"变体：下一次 displayBuffer 照样清白
  //   基准 + 强制全清，但 e39p1 波形改走 LUT_GC_DEEP(WW/BW/WB 恢复总功 24→58 帧, ~1200ms)。
  //   用途: 单遍 GC 清不动的累积残影(EPUB 退出)。透传 FreeInkDisplay::forceDeepClearNext();
  //   不支持的面板空实现退化为普通 GC 黑闪。
  void forceDeepClearNext();
  // [2026-11-06 双遍清屏] "白刷→断电静置→黑刷"两遍独立刷新: 下一次 displayBuffer 先 LUT_SOFT
  //   白闪(~600ms) → 0x02 断电静置 200ms → 再 LUT_GC_DEEP 黑闪(~1190ms), 总过场 ~2s。
  //   用途: 单遍 GC/GC_DEEP 仍撤场噪点的 EPUB 退出场景。透传 FreeInkDisplay::forceDoubleClearNext();
  //   不支持的面板空实现退化为普通 GC 黑闪。
  void forceDoubleClearNext();
  // [2026-10-22 LUTEXP] UC8279 波形实验矩阵(串口 CMD:LUTEXP 专用调试): 基于 LUT_GC 对 WW 组
  //   做单变量逐项实验(位/整组替换), 白基准全清 + 5s 观察窗 + GC 恢复刷, 实证解码相位格式。
  //   非 e39p1 面板 no-op; 阻塞约 55s; 调用方结束后自行恢复 facade 一致性。
  void runLutExperimentSuite();
  // [e39p1 切换纯黑屏 2026-08-06] Activity 切换时由 ActivityManager 调一次：下一次 displayBuffer
  // 先把切换过渡闪成纯黑屏(帧缓冲填黑+基准填白 → LUT_GC 强黑驱动整屏纯黑)，再渲染新 Activity。
  void clearToBlack();
  // [e39p1 低内存救急 2026-08-31] 释放 / 重建「差分基准帧缓冲」_prevFb(52992B = 51.75KB)。
  //   网络类 Activity(WebServer)运行期间屏幕断电(PWR GPIO12 OFF)，_prevFb 完全闲置却占内部
  //   DRAM 总容量(301.6KB) 的 17%。实测此时 free 仅 8.0KB，lwIP 连入站 TCP 包都分不出 pbuf →
  //   浏览器 ACK 被丢弃 → 发送窗口永不释放 → 大于 TCP_SND_BUF(5744B) 的响应永久卡死。
  //   进入高内存压力场景时 release，退出时 ensure + 再调 forceFullClearNext()(重建的基准是全白，
  //   必须强制一次 GC 全清才能与面板残留画面对齐，否则残影)。若期间发生刷新，displayBuffer()
  //   入口会自动 ensure，不会崩溃。非 e39p1 构建为空操作。
  // 【返回值】(ensure) true=_prevFb 可用；false=分配失败，调用方应放弃本帧刷新。
  void releasePrevFrameBuffer();
  bool ensurePrevFrameBuffer();
  // [2026-10-31 修复③] 释放【活动帧缓冲 frameBuffer0】+ 异步影子缓冲回堆(单缓冲 e39p1 即 52KB, 与已释放的
  //   _prevFb 空洞相邻合并为 ~104KB 连续块), 给退出时的阻塞 TLS 上报腾出干净大块。仅用于"上报后即软重启"
  //   的路径(调用后到重启不再做任何 displayBuffer); 面板保留最后画面, 下一次 boot 由 begin() 重建。
  //   非 e39p1 构建释放的是 SPIRAM 缓冲(对内部 DRAM 无影响, 但无害)。
  void releaseBuffers();
  // [e39p1 EPUB 图片解压适配 2026-09-22] 透传: 把 _prevFb 借出/收回给 buildscratch(保持分配不 free),
  //   供流式解压零堆占用地拿 state+window; 详见 FreeInkDisplay 同名方法注释。非 e39p1 构建为空操作。
  bool lendPrevFrameBufferStorage();
  void returnPrevFrameBufferStorage();
  // [e39p1 baseless 全刷模式 2026-09-15] 见 FreeInkDisplay::setBaselessMode(): 传书类界面(onEnter)
  //   调 setBaselessMode(true) 释放 52KB _prevFb 并进入全刷模式(后续所有刷新走 baseless FULL_REFRESH),
  //   退出(onExit)调 setBaselessMode(false) 恢复。透传到 FreeInkDisplay。
  void setBaselessMode(bool enabled);
  bool isBaselessMode() const;
  // [2026-11-07 黑基准差分] EPUB 深色模式专用"纯黑即默认页"刷新模式透传。控制器 old RAM(0x10)
  //   进入时经建立帧写一次全黑, 此后恒黑不再写; 每帧只写新帧(0x13), LUT_DU 对比"黑 old vs 黑底
  //   新帧"差分 → 翻页只有文字翻转、黑底不驱动 → 无整屏白闪; 差分基准为常量黑, 不需要 52KB
  //   帧缓存。完整语义(建立帧/清屏预约消费/残影兜底/退出顺序)详见 FreeInkDisplay::setBlackBaseMode。
  //   【顺序约定】onEnter: 先 setBaselessMode(true) 再本方法(true); onExit: 先本方法(false)
  //   再 setBaselessMode(false)。仅 e39p1 家族生效, 其它面板 no-op。
  void setBlackBaseMode(bool enabled);
  bool isBlackBaseMode() const;
  // [2026-11-07 全局深色模式] 全局黑底白字总开关透传。置 true 后所有推屏在 facade 层自动
  //   整帧取反(帧缓冲保持正常逻辑色, 绘制代码零改动); 灰度/异步/差分/baseless/黑基各路径
  //   均已内置 _inverted 处理。详见 FreeInkDisplay::setInverted。
  //   [2026-11-07 用户指令] 开机恒定深色已撤销(原 SETTINGS.readerDarkMode 成员已删除), 默认
  //   白底黑字; 本开关现仅由 TXT 菜单"深色"项运行时切换(不落盘, 重启回白底)。
  void setInverted(bool inverted);
  bool isInverted() const;
  // [e39p1 白刷周期 2026-11-03] 传书类界面(手机/电脑/热点传书)专用"白刷周期"取值: 单次会话刷新次数
  //   远小于本值, 使 baseless 降级分支的"每 N 次白刷后第 N+1 次黑刷(LUT_GC 黑闪 ~880ms)"在会话内几乎
  //   不可能触发 —— 等效"白刷-only"。活动层(activities)只依赖 HalDisplay 抽象、不直接 include FreeInkDisplay.h,
  //   故在此镜像 FreeInkDisplay::kWhiteFlashPeriodTransfer 同名常量(值保持一致 = 1000000), 供
  //   display.setWhiteFlashPeriod(HalDisplay::kWhiteFlashPeriodTransfer) 使用。EPUB 阅读器仍按需调 setWhiteFlashPeriod(3)(更频繁清残影, 见 EpubReaderActivity.cpp)。
  static constexpr int kWhiteFlashPeriodTransfer = 1000000;
  // [e39p1 白刷周期 2026-11-02] 透传：设置 baseless 降级分支的白刷周期(每 N 次白刷后第 N+1 次黑刷)。
  //   仅 EPUB 阅读器 onEnter 在 setBaselessMode(true) 之后调为 3; 传书界面(手机/电脑/热点)调为
  //   kWhiteFlashPeriodTransfer(极大, 几乎不黑刷, 消除"一会放一会就发黑"); 其余 baseless 活动保持默认 4。
  //   详见 FreeInkDisplay::setWhiteFlashPeriod / kWhiteFlashPeriodDefault / kWhiteFlashPeriodTransfer。
  void setWhiteFlashPeriod(int period);
  // [2026-11-28 回退] 2026-11-20 方案3 的 void setSlowPll(bool) 声明/实现已整体撤回
  //   (用户实测黑影更容易出现), 详见 FreeInkDisplay.h / Uc8279Driver.cpp 同日注释。
  // Non-blocking refresh (shadow-free): starts the panel waveform and returns
  // while the panel refreshes on its own. The framebuffer must stay untouched
  // until waitRefreshComplete(), and the caller must rebuild the differential
  // baseline before the next differential update (the tiled grayscale cleanup
  // does). Panels without deferral fall back to a blocking refresh.
  void displayBufferAsync(RefreshMode mode = RefreshMode::FULL_REFRESH);
  // Block until a pending deferred refresh completes (no-op when none is).
  void waitRefreshComplete();
  // True when displayBufferAsync() genuinely overlaps (panel driver defers);
  // false where it falls back to a blocking refresh.
  bool supportsAsyncRefresh() const;
  void refreshDisplay(RefreshMode mode = RefreshMode::FULL_REFRESH, bool turnOffScreen = false);

  // [2026-09-16 TWDT 修复] 把"长 BUSY 等待期间喂看门狗"的 slice 钩子透传到 FreeInkDisplay::EpdBus。
  //   所有 displayBuffer / displayGrayscaleBase 最终都经 EpdBus::waitBusy 同步等 BUSY(SSD1680 约 0.4~0.9s,
  //   上限 30s), 该等待内部只 delay(1) 不喂狗; 若一次 loop() 内"解码+渲染+刷新"叠加超过 5s TWDT 即 panic 重启。
  //   在 CrossPoint 侧装这个钩子: 每次 BUSY 长等到阈值(>BUSY_WAIT_HOOK_THRESHOLD_MS=20ms)就喂一次 TWDT,
  //   覆盖【全部】 100+ 处 displayBuffer 调用点(含本书封面首次打开这条重路径), 零改 SDK、零逐点改。
  //   钩子回调返回 false 表示"我没替你睡, 回落到普通 delay", 故不改变刷新时序, 只多喂狗。
  void setBusyWaitSliceHook(bool (*sliceHook)(int8_t busyPin, uint8_t busyLevel));

  // Power management
  void deepSleep();

  // Access to frame buffer
  uint8_t* getFrameBuffer() const;
  uint8_t* getPrevFrameBuffer() const;   // [诊断] 差分基线缓冲(上一帧),仅截屏差分用

  // Lend the framebuffer's ~48 KB STORAGE to a memory-hungry phase (chapter
  // builds) without freeing it: the allocation never moves, so repeated loans
  // cannot fragment the heap (free+realloc measurably did). No display calls
  // between lend and return; the panel keeps its last refreshed image. The
  // buffer comes back white — redraw fully. Returns nullptr if already lent.
  uint8_t* lendFrameBufferStorage(uint32_t* sizeOut);
  void returnFrameBufferStorage();

  // X3 grayscale preconditioning (OEM "AA-pre-BW(mid)" settle pass), windowed
  // to the gray region in physical panel coordinates (no-arg = full frame).
  // Call after the BW base frame is displayed and before the grayscale planes
  // are written; no-op on X4. See EInkDisplay::preconditionGrayscale.
  void preconditionGrayscale();
  void preconditionGrayscale(uint16_t x, uint16_t y, uint16_t w, uint16_t h);

  // Display the framebuffer as the base frame for a grayscale overlay that
  // follows. On X3, HALF fallback first requests a resync to match
  // displayBuffer(HALF); FAST fallback keeps the OEM differential base waveform
  // ("AA-pre-BW(mid)"). Other panels display normally with `fallback` mode.
  void displayGrayscaleBase(RefreshMode fallback = HALF_REFRESH, bool turnOffScreen = false);

  void copyGrayscaleBuffers(const uint8_t* lsbBuffer, const uint8_t* msbBuffer);
  void copyGrayscaleLsbBuffers(const uint8_t* lsbBuffer);
  void copyGrayscaleMsbBuffers(const uint8_t* msbBuffer);
  void cleanupGrayscaleBuffers(const uint8_t* bwBuffer);

  void displayGrayBuffer(bool turnOffScreen = false);

  // Tiled grayscale: stream one band of a plane (lsbPlane selects LSB/MSB RAM)
  // straight to the controller; supportsStripGrayscale() gates the path. See
  // EInkDisplay::writeGrayscalePlaneStrip.
  void writeGrayscalePlaneStrip(bool lsbPlane, const uint8_t* rows, uint16_t yStart, uint16_t numRows);
  bool supportsStripGrayscale() const;
  bool supportsGrayscale() const;  // true if the panel can show grayscale at all

  // Runtime geometry passthrough
  uint16_t getDisplayWidth() const;
  uint16_t getDisplayHeight() const;
  uint16_t getDisplayWidthBytes() const;
  uint32_t getBufferSize() const;

 private:
  EInkDisplay einkDisplay;
};

extern HalDisplay display;
