#pragma once

#include <EpdFontFamily.h>
#include <HalDisplay.h>

namespace BidiUtils {
// Paragraph base direction for the Unicode BiDi algorithm (UAX#9).
// AUTO: scan text for first strong directional character (P2/P3 rules)
// LTR:  force left-to-right paragraph embedding level
// RTL:  force right-to-left paragraph embedding level
enum class BidiBaseDir : signed char { AUTO = -1, LTR = 0, RTL = 1 };
}  // namespace BidiUtils

class FontCacheManager;
class SdCardFont;

#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "Bitmap.h"

// Color representation: uint8_t mapped to 4x4 Bayer matrix dithering levels
// 0 = transparent, 1-16 = gray levels (white to black)
enum Color : uint8_t { Clear = 0x00, White = 0x01, LightGray = 0x05, DarkGray = 0x0A, Black = 0x10 };

// [PWR-SAVE 2026-08-19] 推屏前回调钩子类型: 由 main.cpp 通过 GfxRenderer::setPanelPushHook 注册,
//   在每次把帧缓冲推到面板(显示)前调用, 用于"断电节能"时先给屏幕供电再推送。
typedef void (*PanelPushHook)();

class GfxRenderer {
 public:
  enum RenderMode { BW, GRAYSCALE_LSB, GRAYSCALE_MSB };

  // Logical screen orientation from the perspective of callers
  enum Orientation {
    Portrait,                  // 480x800 logical coordinates (current default)
    LandscapeClockwise,        // 800x480 logical coordinates, rotated 180° (swap top/bottom)
    PortraitInverted,          // 480x800 logical coordinates, inverted
    LandscapeCounterClockwise  // 800x480 logical coordinates, native panel orientation
  };

 private:
  static constexpr size_t BW_BUFFER_CHUNK_SIZE = 8000;  // 8KB chunks to allow for non-contiguous memory

  HalDisplay& display;
  RenderMode renderMode;
  Orientation orientation;
  bool fadingFix;
  uint8_t* frameBuffer = nullptr;
  uint16_t panelWidth = HalDisplay::DISPLAY_WIDTH;
  uint16_t panelHeight = HalDisplay::DISPLAY_HEIGHT;
  uint16_t panelWidthBytes = HalDisplay::DISPLAY_WIDTH_BYTES;
  uint32_t frameBufferSize = HalDisplay::BUFFER_SIZE;
  std::vector<uint8_t*> bwBufferChunks;
  std::map<int, EpdFontFamily> fontMap;
  // Mutable because ensureSdCardFontReady() is const (called from layout code
  // that holds a const GfxRenderer&) but triggers SD card reads and heap
  // allocation inside the SdCardFont objects. Same pragmatic compromise as
  // fontCacheManager_ below.
  mutable std::map<int, SdCardFont*> sdCardFonts_;
  mutable std::map<int, uint16_t> sdCardFontScales_;  // fontId -> 8.8 fixed point scale (256=1.0x)

  // Mutable because drawText() is const but needs to delegate scan-mode
  // recording to the (non-const) FontCacheManager. Same pragmatic compromise
  // as before, concentrated in a single pointer instead of four fields.
  mutable FontCacheManager* fontCacheManager_ = nullptr;

  // Tiled grayscale strip target. When active, drawPixel()/clearScreen()
  // operate on a caller-owned scratch holding one horizontal band of physical
  // rows [_stripY0, _stripY0 + _stripRows) (panelWidthBytes wide) instead of
  // the shared framebuffer, clipping pixels outside the band. Lets grayscale
  // planes render band-by-band straight to the controller without destroying
  // the BW framebuffer (no storeBwBuffer). Mutable because the render path is
  // const. See beginStripTarget()/endStripTarget().
  mutable uint8_t* _stripBuf = nullptr;
  mutable int _stripY0 = 0;
  mutable int _stripRows = 0;
  mutable bool _stripActive = false;

  // CJK UI font fallback map: primary (built-in, Latin-only) UI font id -> a
  // size-matched SD-card font id that carries CJK glyphs. When a string drawn
  // or measured with a mapped primary font contains a CJK codepoint the primary
  // cannot render, the whole string is routed to the mapped fallback so it
  // appears at the same point size as the surrounding UI text. Populated by the
  // app-level SD font setup when an SD family is loaded. See resolveTextFontId().
  std::map<int, int> fallbackFontMap_;

  // [2026-11-11 空闲全卸载] CJK fallback 结构性缺失时的惰性重载钩子(见 setCjkFallbackMissHook
  //   处的完整注释)。裸函数指针 + 宿主一次性注册, 无所有权/无 std::function 开销;
  //   resolveTextFontId 为 const, 经指针回调不破坏 const 语义(钩子副作用在宿主侧)。
  void (*cjkFallbackMissHook_)() = nullptr;

  // [2026-12-01 truncatedText 跨帧结果缓存(方案B, 用户批准)]
  // 背景: drawList 每帧对全部行重复跑 truncatedText——二分截断虽已 O(log n) 次测宽,
  //   但每次测宽都是整串逐字查字库 advance(SD 浏览页中文文件名走 14pt SD fallback,
  //   一行 40 字 × ~6 次二分 ≈ 240 次查表), 实测 trunc 桶热态 253ms / 冷态 726ms,
  //   是 SD 页每次按键 ~0.9s 响应中画帧段的大头。按键只改选中行, 其余行的截断结果
  //   每帧重算纯属浪费。
  // 方案: 固定 12 槽 LRU 结果缓存, key = (字体代数, fontId, style, maxWidth, 原文全文)。
  //   - 换字体/字号 = SD 字体卸载重装走 insertFont/removeFont → truncCacheEpoch_++ 整批作废;
  //   - fallback 增删/SD 注册与缩放变更同样 bump 代数(全部 mutation 入口都收口在本类);
  //   - 换页/改名 = key 变化自然 miss → 现算并记录, 命中语义永远正确, 无陈旧风险;
  //   - 内存闸门: 写入前查 heap largest >= 12KB(与 wideCachePut 同规矩), 不足则旁路缓存
  //     退回现算慢路径, 绝不在低水位切堆;
  //   - 原文 > 256 字节不入缓存(单条内存上限封顶);
  //   - 【生命周期·按界面开关 2026-12-01 用户要求】缓存本体懒分配: 仅当宿主界面(目前只有
  //     SD 文件浏览页)onEnter 调 setTruncCacheEnabled(true) 时才 new 出 12 槽数组, onExit
  //     调 setTruncCacheEnabled(false) 时整块 delete[] 释放, 堆占用归零 —— 开机零堆驻留,
  //     其他界面(首页/设置/阅读器菜单等)一律走无缓存的原路径;
  //   - 分配同样过堆闸门(largest>=12KB), 不足则本次会话缓存保持关闭(只慢不崩);
  // 线程安全: s_truncCacheMtx(GfxRenderer.cpp 文件级 static std::mutex)保护查/写/开关
  //   全部状态——开关瞬间若有在途渲染(渲染任务正执行 truncatedText), 双方在互斥量上
  //   串行, 释放数组不可能被并发访问到, 无 UAF。与 HttpDownloader/WifiCredentialStore
  //   的 std::mutex 先例同式。
  struct TruncCacheEntry {
    uint32_t epoch = 0;      // 写入时的字体代数, 与 truncCacheEpoch_ 不符即视为空槽回收
    uint32_t lastUseMs = 0;  // LRU 时间戳(0 = 空槽)
    int fontId = 0;
    int style = 0;
    int maxWidth = 0;
    std::string text;    // key: 原文全文
    std::string result;  // value: 截断结果(含省略号)
  };
  static constexpr size_t kTruncCacheSlots = 12;
  static constexpr size_t kTruncCacheMaxTextBytes = 256;
  mutable TruncCacheEntry* truncCache_ = nullptr;  // 懒分配: setTruncCacheEnabled(true) 时 new[] / false 时整块 delete[]
  mutable bool truncCacheEnabled_ = false;         // 界面开关, 默认 false(开机零堆驻留)
  mutable uint32_t truncCacheEpoch_ = 0;  // 字体代数: fontMap/fallback/SD 注册变更时 ++

  void renderChar(const EpdFontFamily& fontFamily, uint32_t cp, int* x, int* y, bool pixelState,
                  EpdFontFamily::Style style) const;
  void freeBwBufferChunks();
  template <Color color>
  void drawPixelDither(int x, int y) const;
  template <Color color>
  void fillArc(int maxRadius, int cx, int cy, int xDir, int yDir) const;
  // Byte-aligned, orientation-specialized rectangle fill. Rotates the rect's
  // two opposing corners into physical-framebuffer space once, then walks each
  // physical row with head-mask / middle memset / tail-mask byte writes — no
  // per-pixel rotation, no per-pixel RMW.
  template <Color color>
  void fillRectImpl(int x, int y, int width, int height) const;

 public:
  explicit GfxRenderer(HalDisplay& halDisplay)
      : display(halDisplay), renderMode(BW), orientation(Portrait), fadingFix(false) {}
  ~GfxRenderer() { freeBwBufferChunks(); }

  static constexpr int VIEWABLE_MARGIN_TOP = 9;
  static constexpr int VIEWABLE_MARGIN_RIGHT = 3;
  static constexpr int VIEWABLE_MARGIN_BOTTOM = 3;
  static constexpr int VIEWABLE_MARGIN_LEFT = 3;

  // Setup
  void begin();  // must be called right after display.begin()
  void insertFont(int fontId, EpdFontFamily font);
  // Clears both the flash-font map and any SD-font registration for fontId.
  // Coupled to avoid dangling SdCardFont* in sdCardFonts_ when callers free
  // the underlying SdCardFont and forget the SD-side unregister.
  void removeFont(int fontId) {
    fontMap.erase(fontId);
    sdCardFonts_.erase(fontId);
    sdCardFontScales_.erase(fontId);
    truncCacheEpoch_++;  // [2026-12-01 方案B] 字体表变更 → 截断缓存整批作废
  }
  void setFontCacheManager(FontCacheManager* m) { fontCacheManager_ = m; }
  // [2026-12-01 方案B·按界面开关] 截断缓存生命周期开关(实现见 GfxRenderer.cpp):
  //   true = 懒分配 12 槽缓存(过 largest>=12KB 堆闸门, 不足则保持关闭);
  //   false = 整块释放, 堆占用归零。宿主界面(SD 文件浏览页)onEnter 开 / onExit 关。
  void setTruncCacheEnabled(bool enabled);
  FontCacheManager* getFontCacheManager() const { return fontCacheManager_; }
  bool isFontCacheScanning() const;
  const std::map<int, EpdFontFamily>& getFontMap() const { return fontMap; }
  void registerSdCardFont(int fontId, SdCardFont* font) {
    sdCardFonts_[fontId] = font;
    truncCacheEpoch_++;  // [2026-12-01 方案B] SD 字体注册变更 → 截断缓存整批作废
  }
  void unregisterSdCardFont(int fontId) { removeFont(fontId); }
  void clearSdCardFonts() {
    sdCardFonts_.clear();
    sdCardFontScales_.clear();
    truncCacheEpoch_++;  // [2026-12-01 方案B] SD 字体注册变更 → 截断缓存整批作废
  }
  // 退出阅读器时调用：释放所有已注册 SD 字体的渲染缓存（最后一页字形位图 + advance
  // 表），使 free/largest 回弹到接近打开前水平。字体对象本身（码点区间表）保持常驻，
  // 下次渲染自动重新预热。XtcReader/PDF 等不使用该套缓存，调用安全无副作用。
  // 【参数】forceReapTombstones —— true(退出路径 onExit)时, 释放缓存后强制收割墓碑(绕过 2s
  //           宽限期, 立即把 deferredFree 的字形/advance 块真正还给堆, 消除退出后 largest 卡在
  //           ~8KB 的浮亏); false(默认, 如 EPUB 前台重建恢复 tryRestorePrevFb 路径)维持原语义,
  //           不强制收割(该路径不在 RenderLock 保护下, 强制释放可能与并发渲染 UAF, 故不启用)。
  void releaseSdCardFontCaches(bool forceReapTombstones = false);
  // [2026-12-01 字形预取·按页生命周期] 任一已注册 SD 字体的 mini 位图区是否在位。
  //   供列表页检测"预取缓存被外部释放"(阅读器退出/空闲卸载清 mini, 而弹栈返回不重跑
  //   onEnter)并重新 prewarm 当前页。无已注册 SD 字体时返回 false。
  bool sdFontRenderCachePresent() const;
  void registerSdCardFontScale(int fontId, uint16_t scale) {
    sdCardFontScales_[fontId] = scale;
    truncCacheEpoch_++;  // [2026-12-01 方案B] 缩放变更可能影响度量 → 截断缓存整批作废
  }
  void clearSdCardFontScales() {
    sdCardFontScales_.clear();
    truncCacheEpoch_++;  // [2026-12-01 方案B] 缩放变更可能影响度量 → 截断缓存整批作废
  }
  uint16_t getSdCardFontScale(int fontId) const {
    auto it = sdCardFontScales_.find(fontId);
    return (it != sdCardFontScales_.end()) ? it->second : 256;
  }
  const std::map<int, SdCardFont*>& getSdCardFonts() const { return sdCardFonts_; }
  bool isSdCardFont(int fontId) const { return sdCardFonts_.count(fontId) > 0; }
  // Register/clear size-matched CJK UI fallbacks (see fallbackFontMap_).
  // setFallbackFont maps a primary UI font id to an SD font id of the same size.
  void setFallbackFont(int primaryFontId, int fallbackFontId) {
    fallbackFontMap_[primaryFontId] = fallbackFontId;
    truncCacheEpoch_++;  // [2026-12-01 方案B] CJK 回退映射变更 → 截断缓存整批作废
  }
  void clearFallbackFonts() {
    fallbackFontMap_.clear();
    truncCacheEpoch_++;  // [2026-12-01 方案B] CJK 回退映射变更 → 截断缓存整批作废
  }
  // [2026-11-11 空闲全卸载] CJK fallback 结构性缺失时的惰性重载钩子。
  //   背景: SD 字体在退出阅读器时被 SdCardFontSystem::unloadForIdle() 全量卸载(区间表/
  //   kern 类表等元数据不再跨会话驻留)。固定中文 UI 文案走 flash 烘焙字体不受影响, 但
  //   动态内容(书名/文件名)需要 SD fallback —— 而退出常是"弹栈回栈里旧界面", 那些界面
  //   的 onEnter 不会重跑, 没有天然的"重载点"。故在 resolveTextFontId 判定 fallback
  //   【结构性缺失】(fallbackFontMap_ 无此 fontId 项或其字体未注册)时回调本钩子一次,
  //   由宿主(main.cpp)执行 sdFontSystem.ensureLoaded() 重载后重试解析。
  //   覆盖性 miss(fallback 在但盖不住生僻字)不触发 —— 重载无济于事, 保持旧行为。
  //   线程约定: 钩子在渲染/测量路径内被调用(持 RenderLock), 与 TextSettingsActivity
  //   applyFamily 的持锁 ensureLoaded 同级串行; 钩子实现须无阻塞副作用之外的开销
  //   (ensureLoaded 已加载时早退, 重复触发零成本)。
  void setCjkFallbackMissHook(void (*hook)()) { cjkFallbackMissHook_ = hook; }
  // 给某个已注册字体挂一个"缺字回退字体"(两字体须都已在 fontMap 中)。
  // 例: 把 CJK 烘焙字体(flashCjk14)接到 14pt 拉丁字体, 让中文串里的 ASCII/数字/标点
  // 也能画出, 而不是变成方块。指针取自 fontMap, 其生命周期贯穿整个运行期(std::map 不重排)。
  void setFontFallback(int fontId, int fallbackFontId) {
    auto it = fontMap.find(fontId);
    auto fit = fontMap.find(fallbackFontId);
    if (it != fontMap.end() && fit != fontMap.end()) it->second.setFallback(&fit->second);
  }
  // Ensure SD card font glyph data is loaded for the given text. Called from layout code
  // (which holds a const GfxRenderer&) before measuring word widths. Safe to call on non-SD fonts (no-op).
  // styleMask: bitmask of styles to prepare (bit 0=regular, 1=bold, 2=italic, 3=bold-italic).
  void ensureSdCardFontReady(int fontId, const char* utf8Text, uint8_t styleMask = 0x0F) const;
  void ensureSdCardFontReady(int fontId, const std::vector<std::string>& words, bool includeHyphen,
                             uint8_t styleMask = 0x0F) const;
  // 预取 UI fallback 字体(SD 卡字体)中本屏全部字形, 避免长中文 UI 屏(如 OtherTransferActivity)
  // 因逐字 onGlyphMiss → 8 槽 overflow ring 刷屏 → 单帧 >5s → TWDT 重启。安全 no-op: 无 fallback
  // 或 fallback 非 SD 字体时不做任何事。
  void prewarmFallbackFont(int primaryFontId, const char* utf8Text, uint8_t styleMask = 0x01) const;

  // Orientation control (affects logical width/height and coordinate transforms)
  void setOrientation(const Orientation o) { orientation = o; }
  Orientation getOrientation() const { return orientation; }

  // Fading fix control
  void setFadingFix(const bool enabled) { fadingFix = enabled; }

  // Screen ops
  int getScreenWidth() const;
  int getScreenHeight() const;
  void tapToLogical(float nx, float ny, int& outX, int& outY) const;
  // [PWR-SAVE] 注册推屏前回调(每次向面板推送帧缓冲前调用), 由 main.cpp 用于断电节能时先上电。
  static void setPanelPushHook(PanelPushHook hook);

  void displayBuffer(HalDisplay::RefreshMode refreshMode = HalDisplay::FAST_REFRESH) const;
  // [e39p1 强制全清 2026-08-05] Activity 切换时由 ActivityManager 调一次：下一次 displayBuffer
  // 强制真·全清(差分基准清白 + LUT_GC 黑闪),根治跨 Activity 残留重影。仅消费一次。
  void forceFullClearNext() const;
  // [2026-10-22 白刷] forceFullClearNext 的"白刷"变体：下一次 displayBuffer 强制全清，白侧波形
  // 面板上过程整屏白闪不黑闪。仅消费一次。不支持白侧波形的面板(armSoftClearNext 未覆写)自动
  // 退化为普通 GC 黑闪，行为不变。[2026-10-22 v2.1 生效] UC8279(e39p1) soft 预约真实走白刷
  // (LUT_SOFT = LUT_GC 5 字节差, 整屏白闪 ~600ms 过渡)。
  void forceSoftClearNext() const;
  // [e39p1 去重影 2026-08-03] 窗口化刷新（局部 GC）：只刷新逻辑坐标矩形
  // (logicalX,logicalY,logicalW,logicalH) 对应的显示区域，用于「选中行移动」等
  // 局部更新——无残影且不整屏白闪。内部经 screenRectToAlignedMemRect 完成
  // 90° 旋转 + 字节对齐后，把帧缓冲矩形透传给 HalDisplay::displayWindow。
  void displayWindow(int logicalX, int logicalY, int logicalW, int logicalH) const;
  // Non-blocking refresh: starts the waveform and returns so CPU work (e.g.
  // grayscale strip rendering) can overlap the panel's refresh time. The
  // framebuffer must stay untouched until waitRefreshComplete(). Falls back to
  // a blocking refresh when fadingFix is enabled or the panel lacks deferral
  // support. See HalDisplay::displayBufferAsync for the baseline contract.
  void displayBufferAsync(HalDisplay::RefreshMode refreshMode = HalDisplay::FAST_REFRESH) const;
  void waitRefreshComplete() const;
  // True when displayBufferAsync() genuinely overlaps: panel defers and
  // fadingFix isn't forcing the blocking path. Callers can skip overlap
  // scaffolding (e.g. whole-plane grayscale buffers) when false.
  bool supportsAsyncRefresh() const;
  // EXPERIMENTAL: Windowed update - display only a rectangular region
  // void displayWindow(int x, int y, int width, int height) const;
  void invertScreen() const;
  void clearScreen(uint8_t color = 0xFF) const;
  void getOrientedViewableTRBL(int* outTop, int* outRight, int* outBottom, int* outLeft) const;

  // Tiled grayscale strip target. While active, drawPixel() and clearScreen()
  // operate on `scratch` (panelWidthBytes * stripRows bytes, holding physical
  // rows [stripY0, stripY0 + stripRows)) instead of the framebuffer; pixels
  // whose physical row falls outside the band are clipped. The clip is applied
  // after the orientation rotate, so it is orientation-agnostic. Used to render
  // grayscale planes band-by-band without a full second buffer.
  void beginStripTarget(uint8_t* scratch, int stripY0, int stripRows) const;
  void endStripTarget() const;

  // Band culling for tiled grayscale. Takes a glyph bounding box in logical
  // screen coords and returns false only when a strip is active AND the box's
  // physical y-extent lies entirely outside the active band, letting callers
  // skip an expensive bitmap decode. Returns true when no strip is active.
  // Corners are rotated to physical, so it is orientation-aware.
  bool glyphIntersectsStrip(int x0, int y0, int x1, int y1) const;

  // Active pixel-write target for raw writers (DirectPixelWriter) that bypass
  // drawPixel for speed. When a strip target is active these return the band
  // scratch plus its physical-row origin and extent; otherwise the full
  // framebuffer ([0, panelHeight)). Writers subtract the origin and clip to the
  // extent, so they honor tiled-grayscale banding without per-pixel method calls.
  uint8_t* getWriteTarget() const { return _stripActive ? _stripBuf : frameBuffer; }
  int getWriteOriginY() const { return _stripActive ? _stripY0 : 0; }
  int getWriteRows() const { return _stripActive ? _stripRows : panelHeight; }

  // Drawing
  void drawPixel(int x, int y, bool state = true) const;
  void drawLine(int x1, int y1, int x2, int y2, bool state = true) const;
  void drawLine(int x1, int y1, int x2, int y2, int lineWidth, bool state) const;
  void drawArc(int maxRadius, int cx, int cy, int xDir, int yDir, int lineWidth, bool state) const;
  void drawRect(int x, int y, int width, int height, bool state = true) const;
  void drawRect(int x, int y, int width, int height, int lineWidth, bool state) const;
  void drawRoundedRect(int x, int y, int width, int height, int lineWidth, int cornerRadius, bool state) const;
  void drawRoundedRect(int x, int y, int width, int height, int lineWidth, int cornerRadius, bool roundTopLeft,
                       bool roundTopRight, bool roundBottomLeft, bool roundBottomRight, bool state) const;
  void maskRoundedRectOutsideCorners(int x, int y, int width, int height, int radius, Color color = Color::White) const;
  void fillRect(int x, int y, int width, int height, bool state = true) const;
  void fillRectDither(int x, int y, int width, int height, Color color) const;
  void fillRoundedRect(int x, int y, int width, int height, int cornerRadius, Color color) const;
  void fillRoundedRect(int x, int y, int width, int height, int cornerRadius, bool roundTopLeft, bool roundTopRight,
                       bool roundBottomLeft, bool roundBottomRight, Color color) const;
  void drawImage(const uint8_t bitmap[], int x, int y, int width, int height) const;
  void drawIcon(const uint8_t bitmap[], int x, int y, int size) const;
  void drawBitmap(const Bitmap& bitmap, int x, int y, int maxWidth, int maxHeight, float cropX = 0,
                  float cropY = 0) const;
  void drawBitmap1Bit(const Bitmap& bitmap, int x, int y, int maxWidth, int maxHeight) const;
  void fillPolygon(const int* xPoints, const int* yPoints, int numPoints, bool state = true) const;

  // Snapshot / restore a screen-coordinate framebuffer region (byte-aligned in
  // panel memory). readFramebufferRegion returns the bytes written to dst, or
  // 0 when the region is empty, offscreen, or exceeds dstCapacity. Pass the
  // same rectangle to writeFramebufferRegion to restore the saved pixels.
  // Enables partial-repaint patterns (e.g. moving a selection highlight)
  // without re-rendering the whole page.
  size_t readFramebufferRegion(int x, int y, int w, int h, uint8_t* dst, size_t dstCapacity) const;
  // [2026-10-23 toast 重叠修复] 查询 read/writeFramebufferRegion 对该逻辑域实际读写的字节数
  //   (screenRectToAlignedMemRect 对齐后 rowBytes*rows; 域空/越界返回 0)。供调用方精确分配
  //   快照缓冲。注意与 copyRegion 家族的 getRegionByteSize 对齐语义不同(后者 x 高侧下取整),
  //   两者字节数可能差 1 字节/行, 不可混用。
  size_t framebufferRegionBytes(int x, int y, int w, int h) const;
  // [2026-10-23 toast 重叠修复] 加 const: 与 readFramebufferRegion 对称, 供 BaseTheme::drawPopup
  //   在 const GfxRenderer& 上用 bg 快照精确还原上一个 popup 的背景区域。const 方法经
  //   frameBuffer 指针写像素与 fillRect 等绘制方法同一惯例, 不改变任何调用方语义。
  void writeFramebufferRegion(int x, int y, int w, int h, const uint8_t* src) const;

  // Text
  // If `text` contains a CJK codepoint that `fontId` cannot render and `fontId`
  // has a registered fallback, returns the fallback id; otherwise returns
  // fontId unchanged. The whole string is routed as a unit so each draw/measure
  // call stays single-font (consistent bit depth, metrics, wrapping). Exposed
  // publicly so layout code can pre-resolve the font a string will actually
  // render with (e.g. to size line boxes for CJK fallback glyphs).
  int resolveTextFontId(int fontId, const char* text, EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;

  // [2026-11-11 空闲全卸载] resolveTextFontId 候选②求值器(抽成独立方法, 供"惰性重载钩子
  //   触发后重试"复用): 在 fallbackFontMap_ 中查 fontId 的 fallback 并做整串覆盖择优。
  //   【入参】fontId — 原始 UI 字体 ID; text/style — 待绘制串与字形风格; primaryMissingCp
  //           — 主字体缺失的第一个 CJK 码点(resolveTextFontId 主扫描产物, 0=全覆盖不适用);
  //           requireFullCoverage — [2026-11-23 UI 跟随激活字体] true 时只接受【整串全覆盖】
  //           才返回 fallback(SD 字体优先于 flash 候选① 的场景用): 盖不住时返回 0 让调用方
  //           落到 flash 兜底, 避免 SD 缺生僻字时 UI 反而出豆腐。false(默认)= 旧行为:
  //           fallback 至少能补第一个缺字即整串接管(动态内容宁缺勿混)。
  //   【返回值】命中的 fallback 字体 ID; 未命中(表空/无 fontId 项/其字体未注册/盖不住且
  //            补不了第一个缺字)返回 0 —— 0 是"未命中"哨兵, 不是合法字体 ID。
  int tryResolveSdFallbackFont(int fontId, const char* text, EpdFontFamily::Style style,
                               uint32_t primaryMissingCp, bool requireFullCoverage = false) const;
  // [2026-11-11 空闲全卸载] 结构性缺失判定: fallbackFontMap_ 是否登记了 fontId 的有效
  //   fallback(条目存在且其字体 ID 已注册进 fontMap)。false = SD 字体被卸载/未加载 →
  //   值得触发 cjkFallbackMissHook_; true 但覆盖失败 = 生僻字 → 不触发(重载无用)。
  bool hasRegisteredSdFallback(int fontId) const {
    const auto it = fallbackFontMap_.find(fontId);
    return it != fallbackFontMap_.end() && fontMap.count(it->second) != 0;
  }

  int getTextWidth(int fontId, const char* text, EpdFontFamily::Style style = EpdFontFamily::REGULAR,
                   BidiUtils::BidiBaseDir baseDir = BidiUtils::BidiBaseDir::AUTO) const;
  void drawCenteredText(int fontId, int y, const char* text, bool black = true,
                        EpdFontFamily::Style style = EpdFontFamily::REGULAR,
                        BidiUtils::BidiBaseDir baseDir = BidiUtils::BidiBaseDir::AUTO) const;
  void drawText(int fontId, int x, int y, const char* text, bool black = true,
                EpdFontFamily::Style style = EpdFontFamily::REGULAR,
                BidiUtils::BidiBaseDir baseDir = BidiUtils::BidiBaseDir::AUTO,
                int letterSpacingPx = 0) const;
  // 【作用】整数倍(N×)最近邻放大绘制一行文本: 取 fontId 字体的 1bpp/2bit 字形位图, 每个墨点画成
  //         scale×scale 实心块(与 LyraTheme 图标 32px→96px 的 3× 最近邻放大同款技术), 边缘锐利
  //         不糊, e-ink 安全。用于"字库没有大字号但需要醒目文字"的场景(如 TXT 建索引弹窗主标题,
  //         设备内置字库 CJK 仅 14px 一档, 见 main.cpp CROSSPOINT_CJK_FLASH_FONT 段)。
  //         与 drawText 同源: 复用 CJK 回退字体解析(resolveTextFontId)/RTL 视觉序重排
  //         (resolveVisualText)/连字(applyLigatures, 阿拉伯文连写)/字距差分推进(kern+12.4 定点)。
  //         与 drawText 的差异(仅放大路径, 普通路径不受影响): 不处理组合附加符号( Hebrew niqqud /
  //         Arabic harakat 等, 各语言弹窗标题均不含)、不支持 SUP/SUB、仅 BW 黑白语义
  //         (2bit 字体的两级灰并入黑, 与 renderCharImpl 的 BW 分支一致)。
  // 【入参】fontId/style/text/black — 同 drawText; x,y — 放大后文本行左上角逻辑坐标(与 drawText
  //         同为"文字顶边"约定, 内部加 ascender); scale — 整数放大倍数, <=1 时直接退化为 drawText。
  // 【返回值】无。
  void drawTextScaledNN(int fontId, int x, int y, const char* text, int scale, bool black = true,
                        EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;
  int getSpaceWidth(int fontId, EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;
  /// Returns the total inter-word advance: fp4::toPixel(spaceAdvance + kern(leftCp,' ') + kern(' ',rightCp)).
  /// Using a single snap avoids the +/-1 px rounding error that arises when space advance and kern are
  /// snapped separately and then added as integers.
  int getSpaceAdvance(int fontId, uint32_t leftCp, uint32_t rightCp, EpdFontFamily::Style style) const;
  /// Returns the kerning adjustment between two adjacent codepoints.
  int getKerning(int fontId, uint32_t leftCp, uint32_t rightCp, EpdFontFamily::Style style) const;
  int getTextAdvanceX(int fontId, const char* text, EpdFontFamily::Style style) const;
  int getFontAscenderSize(int fontId) const;
  /// [2026-11-26] 字形墨迹盒高(ascender - descender; descender 在字体数据里是【负值】,
  ///   故本值 = 基线以上高度 + 基线以下降部高度)。
  ///   drawText 的 y 是文字【顶部】(基线 = y + ascender), 所以"这行字实际占多高/底边在哪"
  ///   必须用本值; 只用 getLineHeight(=advanceY, 行距)会把含拉丁降部(如 "pt" 的 p)或
  ///   被 CJK 回退槽放大(整串路由到 14pt 中文)的行算矮, 画出来就顶出容器下沿
  ///   (真机: 文字设置面板预览框底部小注被框边裁掉)。
  int getFontInkHeight(int fontId) const;
  /// [2026-11-21] 单码点覆盖检测: fontId 对应字体是否提供 cp 的字形。
  ///   仅做内存区间表二分(hasCodepoint), 不触发任何 SD 字体加载/回退/惰性重载钩子。
  ///   fontId 未注册返回 false。供 UI 层净化动态文本(生僻字替换为占位符), 使整串渲染
  ///   恒命中 flash 字体, 避免 SD 字形按需加载搅动低内存设备的堆
  ///   (实机: 超长日文书名第一帧 ~30 个生僻汉字逐个从 SD 加载, free 57KB->4.4KB)。
  bool fontHasCodepoint(int fontId, uint32_t cp, EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;
  int getLineHeight(int fontId) const;
  int getLineHeight(int fontId, float compression) const;
  std::string truncatedText(int fontId, const char* text, int maxWidth,
                            EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;
  /// Word-wrap \p text into at most \p maxLines lines, each no wider than
  /// \p maxWidth pixels. Overflowing words and excess lines are UTF-8-safely
  /// truncated with an ellipsis (U+2026).
  std::vector<std::string> wrappedText(int fontId, const char* text, int maxWidth, int maxLines,
                                       EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;
  // 将不含 ASCII 空格的"超宽词"(典型为整段无空格中文)按 UTF-8 码点逐字断行,
  // 返回若干行, 每行宽度均 <= maxWidth 且不做省略号截断。供 wrappedText 在 CJK 文本溢出时调用。
  std::vector<std::string> breakWordByChar(int fontId, const std::string& word, int maxWidth,
                                          EpdFontFamily::Style style) const;

  // Helper for drawing rotated text (90 degrees clockwise, for side buttons)
  void drawTextRotated90CW(int fontId, int x, int y, const char* text, bool black = true,
                           EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;
  int getTextHeight(int fontId) const;

  // Grayscale functions
  void setRenderMode(const RenderMode mode) { this->renderMode = mode; }
  RenderMode getRenderMode() const { return renderMode; }
  // Grayscale preconditioning settle pass (no-op on X4). The rect overload
  // takes the gray region in LOGICAL screen coordinates and rotates it to the
  // panel; the no-arg overload settles the full frame. Call after the BW base
  // frame is displayed and before the grayscale planes are written.
  void preconditionGrayscale() const;
  void preconditionGrayscale(int x, int y, int w, int h) const;
  // Display the framebuffer as the base frame for a grayscale overlay that
  // follows (X3: OEM differential base waveform; others: plain display with
  // `fallback`).
  void displayGrayscaleBase(HalDisplay::RefreshMode fallback = HalDisplay::HALF_REFRESH) const;
  void copyGrayscaleLsbBuffers() const;
  void copyGrayscaleMsbBuffers() const;
  void displayGrayBuffer() const;

  // Tiled grayscale (X4): stream one band of a plane straight to controller RAM
  // from `scratch` (panelWidthBytes * numRows, physical rows [yStart, yStart+
  // numRows)), bypassing the framebuffer. supportsStripGrayscale() gates use.
  void writeGrayscalePlaneStrip(bool lsbPlane, const uint8_t* scratch, int yStart, int numRows) const;
  bool supportsStripGrayscale() const;
  bool supportsGrayscale() const;  // true if the panel can show grayscale at all
  bool storeBwBuffer();    // Returns true if buffer was stored successfully
  void restoreBwBuffer();  // Restore and free the stored buffer
  void cleanupGrayscaleWithFrameBuffer() const;

  // Font helpers
  const uint8_t* getGlyphBitmap(const EpdFontData* fontData, const EpdGlyph* glyph) const;

  // Lend the 48 KB framebuffer's bytes to a memory-hungry phase (chapter
  // builds) WITHOUT freeing the allocation, so it never moves and repeated
  // loans cannot fragment the heap. Between release and restore NOTHING may
  // draw or display — the panel keeps showing its last refreshed image. The
  // lent bytes are published via buildscratch::claim() for consumers like
  // InflateStream. restore returns the buffer white, so the caller must
  // redraw the full screen; it cannot fail (no allocation involved).
  void releaseFrameBufferForBuild();
  bool restoreFrameBufferAfterBuild();
  bool hasFrameBuffer() const { return frameBuffer != nullptr; }

  // RAII form of the loan above, for blocking build regions with early-return
  // error paths: restores on scope exit (or explicitly via end()). Display the
  // popup/screen the panel should hold BEFORE constructing one. Constructing
  // while the framebuffer is already lent yields an inert loan (nesting-safe).
  class FrameBufferLoan {
   public:
    explicit FrameBufferLoan(GfxRenderer& renderer);
    ~FrameBufferLoan() { end(); }
    void end();
    FrameBufferLoan(const FrameBufferLoan&) = delete;
    FrameBufferLoan& operator=(const FrameBufferLoan&) = delete;

   private:
    GfxRenderer& renderer_;
    bool active_ = false;
  };

  // Low level functions
  uint8_t* getFrameBuffer() const;
  size_t getBufferSize() const;
  uint16_t getDisplayWidth() const { return panelWidth; }
  uint16_t getDisplayHeight() const { return panelHeight; }
  uint16_t getDisplayWidthBytes() const { return panelWidthBytes; }

  // Region cache: take a logical (orientation-aware) rect, hit the framebuffer
  // bytes that the rect can have touched, and pump them in or out of a caller-
  // supplied buffer. Used by HomeActivity to snapshot just the cover tile
  // (~16 KB in Portrait) instead of cloning the entire 48 KB framebuffer.
  //
  // getRegionByteSize: required buffer length for the rect at current orientation.
  // copyRegionToBuffer / copyBufferToRegion: false if `bufSize` is smaller than that.
  size_t getRegionByteSize(int logicalX, int logicalY, int logicalW, int logicalH) const;
  bool copyRegionToBuffer(int logicalX, int logicalY, int logicalW, int logicalH, uint8_t* buf, size_t bufSize) const;
  bool copyBufferToRegion(int logicalX, int logicalY, int logicalW, int logicalH, const uint8_t* buf,
                          size_t bufSize) const;
};
